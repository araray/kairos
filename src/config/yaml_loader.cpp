/// src/config/yaml_loader.cpp
// ╔════════════════════════════════════════════════════════════════════════════╗
// ║  yaml_loader.cpp — Parse workflow/watch-group YAML files                  ║
// ║                                                                           ║
// ║  Uses yaml-cpp to parse, then maps to engine types. Validates schema,     ║
// ║  generates content-addressable IDs, constructs DAGs, extracts triggers.   ║
// ║                                                                           ║
// ║  Spec reference: §4.5 (workflow), §4.6 (watch groups), §6.7 (init)      ║
// ╚════════════════════════════════════════════════════════════════════════════╝

#include "kairos/config/yaml_loader.hpp"
#include "kairos/core/id_generator.hpp"
#include "kairos/engine/dag.hpp"
#include "kairos/engine/villa_integration.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace kairos::config {

using namespace kairos::engine;
using namespace kairos::watch;
using namespace kairos::core;

// ── Helpers ─────────────────────────────────────────────────────────────

namespace {

/// Read an optional string field, return default if missing.
std::string opt_string(const YAML::Node& node, const std::string& key,
                       const std::string& def = "")
{
    if (node[key] && node[key].IsScalar()) {
        return node[key].as<std::string>();
    }
    return def;
}

/// Read an optional int field.
int opt_int(const YAML::Node& node, const std::string& key, int def = 0) {
    if (node[key] && node[key].IsScalar()) {
        return node[key].as<int>();
    }
    return def;
}

/// Read an optional bool field.
bool opt_bool(const YAML::Node& node, const std::string& key, bool def = false) {
    if (node[key] && node[key].IsScalar()) {
        return node[key].as<bool>();
    }
    return def;
}

/// Read a string vector from a YAML sequence node.
std::vector<std::string> read_string_vec(const YAML::Node& node) {
    std::vector<std::string> result;
    if (node && node.IsSequence()) {
        for (const auto& item : node) {
            if (item.IsScalar()) {
                result.push_back(item.as<std::string>());
            }
        }
    }
    return result;
}

/// §6 Tags: Parse a `tags:` array from a YAML node.
/// Returns empty vector if the key is missing or not a sequence.
/// Tags are sorted and deduplicated.
std::vector<std::string> parse_tags(const YAML::Node& node) {
    std::vector<std::string> tags;
    if (!node["tags"] || !node["tags"].IsSequence()) {
        return tags;
    }
    for (const auto& tag_node : node["tags"]) {
        if (tag_node.IsScalar()) {
            auto tag = tag_node.as<std::string>("");
            if (!tag.empty()) {
                tags.push_back(tag);
            }
        }
    }
    std::sort(tags.begin(), tags.end());
    tags.erase(std::unique(tags.begin(), tags.end()), tags.end());
    return tags;
}


/// §15.4: parse one notification entry.
NotificationDef parse_notification(const YAML::Node& node) {
    NotificationDef n;
    auto type = node["type"] ? node["type"].as<std::string>("command")
                             : "command";
    n.type = (type == "webhook") ? NotificationDef::Type::Webhook
                                 : NotificationDef::Type::Command;
    if (node["url"]) n.url = node["url"].as<std::string>();
    if (node["webhook"]) n.url = node["webhook"].as<std::string>();
    if (node["run"]) n.command = node["run"].as<std::string>();
    if (node["command"]) n.command = node["command"].as<std::string>();
    if (node["template"]) {
        n.message_template = node["template"].as<std::string>();
    }
    if (node["message"]) {
        n.message_template = node["message"].as<std::string>();
    }
    return n;
}

/// §15.4: parse the workflow-level notifications block.
WorkflowNotifications parse_notifications(const YAML::Node& root) {
    WorkflowNotifications out;
    if (!root["notifications"] || !root["notifications"].IsMap()) {
        return out;
    }
    const auto& n = root["notifications"];
    if (n["on_success"] && n["on_success"].IsSequence()) {
        for (const auto& e : n["on_success"]) {
            if (e.IsMap()) out.on_success.push_back(parse_notification(e));
        }
    }
    if (n["on_failure"] && n["on_failure"].IsSequence()) {
        for (const auto& e : n["on_failure"]) {
            if (e.IsMap()) out.on_failure.push_back(parse_notification(e));
        }
    }
    return out;
}

/// Read an env map (string → string) from a YAML mapping node.
std::unordered_map<std::string, std::string> read_env_map(
    const YAML::Node& node)
{
    std::unordered_map<std::string, std::string> result;
    if (node && node.IsMap()) {
        for (const auto& kv : node) {
            result[kv.first.as<std::string>()] = kv.second.as<std::string>();
        }
    }
    return result;
}

/// Parse a duration, strictly.
///
/// Accepted: a bare non-negative integer (seconds), or one or more
/// "<integer><unit>" parts — unit d, h, m, s or ms — optionally separated
/// by spaces: "90", "90s", "15m", "4h", "1d", "2h30m", "1h 30m", "500ms".
///
/// Anything else yields nullopt. Reading the leading digits instead, as
/// std::stoll does, turns "2h30m" into 2 seconds and "abc" into 0 — for
/// an interval trigger, a workflow that fires continuously.
std::optional<std::chrono::milliseconds> parse_duration(const std::string& text) {
    constexpr int64_t kMaxMs = std::numeric_limits<int64_t>::max();
    const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto is_space = [](char c) { return c == ' ' || c == '\t'; };

    std::size_t pos = 0;
    std::size_t end = text.size();
    while (pos < end && is_space(text[pos])) ++pos;
    while (end > pos && is_space(text[end - 1])) --end;
    if (pos == end) return std::nullopt;

    int64_t total_ms = 0;
    int parts = 0;
    while (pos < end) {
        // <integer>
        const std::size_t digits_start = pos;
        int64_t value = 0;
        while (pos < end && is_digit(text[pos])) {
            const int64_t digit = text[pos] - '0';
            if (value > (kMaxMs - digit) / 10) return std::nullopt;
            value = value * 10 + digit;
            ++pos;
        }
        if (pos == digits_start) return std::nullopt;
        while (pos < end && is_space(text[pos])) ++pos;

        // <unit>
        int64_t unit_ms = 0;
        if (pos == end) {
            // No unit means seconds, but only for a value that is a single
            // integer: "90" is 90 seconds, "1h 30" is a mistake.
            if (parts != 0) return std::nullopt;
            unit_ms = 1000;
        } else if (text.compare(pos, 2, "ms") == 0) {
            unit_ms = 1;
            pos += 2;
        } else {
            switch (text[pos]) {
                case 's': unit_ms = 1000; break;
                case 'm': unit_ms = 60 * 1000; break;
                case 'h': unit_ms = 3600 * 1000; break;
                case 'd': unit_ms = 86400LL * 1000; break;
                default: return std::nullopt;
            }
            ++pos;
        }

        if (value > kMaxMs / unit_ms) return std::nullopt;
        const int64_t part_ms = value * unit_ms;
        if (total_ms > kMaxMs - part_ms) return std::nullopt;
        total_ms += part_ms;
        ++parts;

        while (pos < end && is_space(text[pos])) ++pos;
    }

    return std::chrono::milliseconds{total_ms};
}

/// Parse a duration string like "300", "5m", "1h", "30s" into seconds,
/// leniently: a value that is not a duration is read as its leading
/// integer (seconds), or 0. Use parse_duration() where a bad value must
/// be reported.
std::chrono::seconds parse_duration_seconds(const std::string& s) {
    if (s.empty()) return std::chrono::seconds{0};

    // A well-formed duration means the same thing everywhere. Sub-second
    // values round up: this result has one-second resolution.
    if (auto strict = parse_duration(s)) {
        return std::chrono::ceil<std::chrono::seconds>(*strict);
    }

    // Not a duration: the long-standing lenient reading.
    try {
        return std::chrono::seconds{std::stoll(s)};
    } catch (...) {
        return std::chrono::seconds{0};
    }
}

/// Parse a timeout that might be int or string.
std::optional<std::chrono::seconds> parse_timeout(
    const YAML::Node& node, const std::string& key)
{
    if (!node[key]) return std::nullopt;
    if (node[key].IsScalar()) {
        auto s = node[key].as<std::string>();
        // A well-formed duration first: "5m" is 300 seconds. std::stoll
        // below would stop at the unit and return 5.
        if (auto strict = parse_duration(s)) {
            return std::chrono::ceil<std::chrono::seconds>(*strict);
        }
        // Not a duration: keep the long-standing lenient reading (the
        // leading integer, as seconds) so existing files load as before.
        try {
            auto val = std::stoll(s);
            return std::chrono::seconds{val};
        } catch (...) {}
    }
    return std::nullopt;
}

/// Generate the canonical string for a step's content-hash input.
/// Combines command + working_dir + env to produce a deterministic ID.
std::string step_hash_input(const StepDef& step, const std::string& job_id) {
    std::string buf;
    buf += job_id;
    buf += '\0';
    buf += step.step_name;
    buf += '\0';
    buf += step.command;
    buf += '\0';
    buf += step.working_dir.string();
    if (step.retry && step.retry->enabled()) {
        buf += '\0';
        buf += "retry:" + std::to_string(step.retry->max_attempts);
    }
    return buf;
}

/// Generate the canonical string for a job's content-hash input.
std::string job_hash_input(const JobDef& job, const std::string& workflow_id) {
    std::string buf;
    buf += workflow_id;
    buf += '\0';
    buf += job.job_name;
    // Include step commands so different steps produce different job IDs.
    for (const auto& step : job.steps) {
        buf += '\0';
        buf += step.command;
    }
    // §11: env files affect execution → different IDs when they change.
    for (const auto& f : job.env_files) {
        buf += '\0';
        buf += "env_file:";
        buf += f;
    }
    return buf;
}

/// Generate the canonical string for a workflow's content-hash input.
std::string workflow_hash_input(const std::string& name,
                                 const std::vector<std::string>& job_names)
{
    std::string buf;
    buf += name;
    for (const auto& jn : job_names) {
        buf += '\0';
        buf += jn;
    }
    return buf;
}


// ── §15.3 templates & composition ────────────────────────────────

/// Replace {{ params.<name> }} / ${{ params.<name> }} tokens in text
/// using the values map. Unknown params throw with the token name.
std::string expand_params(const std::string& text,
                          const YAML::Node& with,
                          const std::string& file,
                          const std::string& path,
                          std::vector<YamlError>& errors) {
    std::string out;
    static const std::regex re(
        R"regex(\$\{\{\s*params\.([A-Za-z_][A-Za-z0-9_]*)\s*\}\})regex");
    auto begin = std::sregex_iterator(text.begin(), text.end(), re);
    auto end = std::sregex_iterator();
    size_t last = 0;
    bool ok = true;
    for (auto it = begin; it != end; ++it) {
        const auto& m = *it;
        out.append(text, last,
                   static_cast<size_t>(m.position()) - last);
        const std::string key = m[1].str();
        if (with && with[key]) {
            out += with[key].as<std::string>();
        } else {
            errors.push_back({file, path,
                "missing value for template param '" + key + "'"});
            ok = false;
        }
        last = static_cast<size_t>(m.position() + m.length());
    }
    out.append(text, last, text.size() - last);
    return ok ? out : text;
}

/// Load a template file and expand it with the given `with` values.
/// Returns an empty optional on error (errors vector populated).
std::optional<YAML::Node> expand_template(
    const fs::path& templates_dir,
    const std::string& template_name,
    const YAML::Node& with,
    const std::string& file,
    const std::string& path,
    std::vector<YamlError>& errors) {
    for (const auto& suffix : {".yaml", ".yml"}) {
        auto candidate = templates_dir / (template_name + suffix);
        std::error_code ec;
        if (!fs::is_regular_file(candidate, ec) || ec) continue;

        YAML::Node tpl;
        try {
            tpl = YAML::LoadFile(candidate.string());
        } catch (const YAML::Exception& e) {
            errors.push_back({candidate.string(), "",
                "Template parse error: " + std::string(e.what())});
            return std::nullopt;
        }

        // Sanity: the template must not itself use `uses` (no nesting
        // in v1 — keeps expansion single-level and predictable).
        if (tpl["uses"]) {
            errors.push_back({candidate.string(), "",
                "Templates cannot use other templates (v1)"});
            return std::nullopt;
        }

        // Expand params in every scalar command/env value.
        for (const auto& job : tpl["jobs"]) {
            const auto job_key = job.first.as<std::string>();
            if (job.second["steps"] && job.second["steps"].IsSequence()) {
                for (auto step : job.second["steps"]) {
                    for (const char* key : {"run", "command"}) {
                        if (step[key] && step[key].IsScalar()) {
                            step[key] = expand_params(
                                step[key].as<std::string>(), with,
                                file,
                                path + ".jobs." + job_key, errors);
                        }
                    }
                    if (step["env"] && step["env"].IsMap()) {
                        for (auto ev : step["env"]) {
                            if (ev.second.IsScalar()) {
                                ev.second = expand_params(
                                    ev.second.as<std::string>(),
                                    with, file,
                                    path + ".jobs." + job_key + ".env",
                                    errors);
                            }
                        }
                    }
                }
            }
        }
        return tpl;
    }
    errors.push_back({file, path,
        "template not found: " + template_name});
    return std::nullopt;
}

}  // anonymous namespace

// ── Parse a single step from YAML ───────────────────────────────────────

namespace {

StepDef parse_step(const YAML::Node& node, const std::string& job_id,
                   int step_index,
                   std::vector<YamlError>& errors,
                   const std::string& file)
{
    StepDef step;

    std::string path = "jobs." + job_id + ".steps[" +
                       std::to_string(step_index) + "]";

    // Name is required per spec — but fall back to "step_N".
    step.step_name = opt_string(node, "name",
                                "step_" + std::to_string(step_index));

    // Command: "run" key (also accept "command" as alias).
    if (node["run"] && node["run"].IsScalar()) {
        step.command = node["run"].as<std::string>();
    } else if (node["command"] && node["command"].IsScalar()) {
        step.command = node["command"].as<std::string>();
    } else {
        errors.push_back({file, path + ".run",
                          "Step must have a 'run' or 'command' field with a command string"});
    }

    // Working directory.
    step.working_dir = opt_string(node, "working_dir", "");

    // Environment variables.
    step.env = read_env_map(node["env"]);

    // Timeout.
    step.timeout = parse_timeout(node, "timeout_seconds");

    // Shell mode (default true per spec §14.4).
    step.use_shell = opt_bool(node, "use_shell", true);

    // §15.2 retry policy.
    if (node["retry"] && node["retry"].IsMap()) {
        const auto& r = node["retry"];
        RetryPolicy policy;
        policy.max_attempts = r["max_attempts"]
            ? r["max_attempts"].as<int>(1) : 1;
        if (r["delay"]) {
            auto d = parse_timeout(r, "delay");
            if (d) policy.delay = std::chrono::milliseconds(*d);
        }
        if (r["backoff"] && r["backoff"].IsScalar()) {
            auto b = r["backoff"].as<std::string>("fixed");
            if (b == "linear") policy.backoff =
                RetryPolicy::Backoff::Linear;
            else if (b == "exponential") policy.backoff =
                RetryPolicy::Backoff::Exponential;
        }
        if (r["retry_on"] && r["retry_on"].IsSequence()) {
            for (const auto& code : r["retry_on"]) {
                if (code.IsScalar())
                    policy.retry_on.push_back(code.as<int>(-1));
            }
        }
        if (policy.max_attempts >= 1) step.retry = policy;
    }

    // Generate content-addressable ID.
    step.step_id = generate_content_id(
        EntityType::kStep, step_hash_input(step, job_id));

    return step;
}

// ── Parse a single job from YAML ────────────────────────────────────────

JobDef parse_job(const std::string& job_key, const YAML::Node& node,
                 const std::string& workflow_id,
                 std::vector<YamlError>& errors,
                 const std::string& file)
{
    JobDef job;

    std::string path = "jobs." + job_key;

    // Name: use explicit 'name' or fall back to the key.
    job.job_name = opt_string(node, "name", job_key);

    // Needs (dependencies).
    job.needs = read_string_vec(node["needs"]);

    // Condition (KEL expression).
    if (node["condition"] && node["condition"].IsScalar()) {
        job.condition_expr = node["condition"].as<std::string>();
    }

    // continue_on_error.
    job.continue_on_error = opt_bool(node, "continue_on_error", false);

    // §6 Tags.
    job.tags = parse_tags(node);

    // Job-level env.
    job.env = read_env_map(node["env"]);

    // §11 env_file: one path or a list, loaded at execution time.
    // Later files override earlier; inline `env` overrides all.
    if (node["env_file"]) {
        if (node["env_file"].IsSequence()) {
            for (const auto& f : node["env_file"]) {
                if (f.IsScalar())
                    job.env_files.push_back(f.as<std::string>());
            }
        } else if (node["env_file"].IsScalar()) {
            job.env_files.push_back(
                node["env_file"].as<std::string>());
        } else {
            errors.push_back({file, path + ".env_file",
                              "env_file must be a path or list of paths"});
        }
    }

    // Working directory.
    job.working_dir = opt_string(node, "working_dir", "");

    // Steps — required.
    if (!node["steps"] || !node["steps"].IsSequence()) {
        errors.push_back({file, path + ".steps",
                          "Job must have a 'steps' sequence"});
    } else {
        int idx = 0;
        for (const auto& step_node : node["steps"]) {
            job.steps.push_back(
                parse_step(step_node, job_key, idx, errors, file));
            ++idx;
        }
        if (job.steps.empty()) {
            errors.push_back({file, path + ".steps",
                              "Job must have at least one step"});
        }
    }

    // Generate content-addressable ID.
    job.job_id = generate_content_id(
        EntityType::kJob, job_hash_input(job, workflow_id));

    return job;
}

// ── Parse triggers from YAML ────────────────────────────────────────────

std::vector<TimerEntry> parse_triggers(
    const YAML::Node& triggers_node,
    const std::string& target_id,
    const std::string& target_name,
    TriggerEvent::TargetKind target_kind,
    std::vector<YamlError>& errors,
    const std::string& file)
{
    std::vector<TimerEntry> entries;

    if (!triggers_node || !triggers_node.IsSequence()) {
        return entries;  // No triggers — valid (manual-only workflows).
    }

    int idx = 0;
    for (const auto& trig : triggers_node) {
        std::string path = "triggers[" + std::to_string(idx) + "]";
        ++idx;

        TimerEntry entry;
        entry.target_id = target_id;
        entry.target_name = target_name;
        entry.target_kind = target_kind;
        entry.enabled = opt_bool(trig, "enabled", true);

        // Misfire policy.
        entry.misfire_policy = parse_misfire_policy(
            opt_string(trig, "misfire_policy", "coalesce"));

        // Max instances.
        entry.max_instances = opt_int(trig, "max_instances", 1);

        // Determine trigger type.
        std::string type = opt_string(trig, "type", "");

        if (type == "cron" || trig["cron"]) {
            std::string expr;
            if (trig["cron"] && trig["cron"].IsScalar()) {
                expr = trig["cron"].as<std::string>();
            } else if (trig["spec"] && trig["spec"].IsScalar()) {
                expr = trig["spec"].as<std::string>();
            } else {
                errors.push_back({file, path,
                    "Cron trigger must have 'cron' or 'spec' expression"});
                continue;
            }

            CronTrigger ct;
            ct.expression = expr;
            entry.spec = ct;

            // Generate trigger ID from expression + target.
            entry.trigger_id = generate_content_id(
                EntityType::kTrigger,
                std::vector<std::string_view>{"cron", expr, target_id});

        } else if (type == "interval" || trig["interval"]) {
            std::string interval_str;
            if (trig["interval"] && trig["interval"].IsScalar()) {
                interval_str = trig["interval"].as<std::string>();
            } else {
                errors.push_back({file, path,
                    "Interval trigger must have 'interval' duration"});
                continue;
            }

            // Strict: a value that is not a duration, or is zero, must not
            // become a trigger. Read leniently, "2h30m" fired every 2
            // seconds and a typo every 0 seconds.
            auto interval = parse_duration(interval_str);
            if (!interval || interval->count() <= 0) {
                errors.push_back({file, path,
                    "Invalid interval '" + interval_str +
                    "' (expected a duration greater than zero, such as "
                    "30s, 15m, 4h, 1d, 2h30m or 500ms)"});
                continue;
            }
            IntervalTrigger it;
            it.interval = *interval;
            it.align_to_start = opt_bool(trig, "align_to_start", false);
            entry.spec = it;

            entry.trigger_id = generate_content_id(
                EntityType::kTrigger,
                std::vector<std::string_view>{
                    "interval", interval_str, target_id});

        } else if (type == "date" || trig["date"]) {
            // Date triggers are parsed but not commonly used.
            // Accept ISO 8601 string.
            std::string date_str;
            // `at` is the spelling in the design spec (§10.3.3) and in
            // Authoring.md; `date` and `fire_at` are accepted as well.
            if (trig["date"] && trig["date"].IsScalar()) {
                date_str = trig["date"].as<std::string>();
            } else if (trig["at"] && trig["at"].IsScalar()) {
                date_str = trig["at"].as<std::string>();
            } else if (trig["fire_at"] && trig["fire_at"].IsScalar()) {
                date_str = trig["fire_at"].as<std::string>();
            } else {
                errors.push_back({file, path,
                    "Date trigger must have an ISO 8601 time in 'at' "
                    "(or 'date' / 'fire_at')"});
                continue;
            }

            // Parse ISO 8601 → time_t → system_clock::time_point.
            // Simplified parser: expects "YYYY-MM-DDTHH:MM:SS" or similar.
            std::tm tm_val{};
            std::istringstream iss(date_str);
            iss >> std::get_time(&tm_val, "%Y-%m-%dT%H:%M:%S");
            if (iss.fail()) {
                errors.push_back({file, path,
                    "Cannot parse date '" + date_str +
                    "' (expected ISO 8601: YYYY-MM-DDTHH:MM:SS)"});
                continue;
            }
            // Optional RFC 3339 tail: fractional seconds, then "Z" or
            // "+HH:MM"/"-HH:MM". With an explicit zone the instant is
            // absolute (timegm); without one the legacy behavior is kept
            // (interpreted in the daemon's local time via mktime).
            std::string tail;
            std::getline(iss, tail);
            int64_t frac_ms = 0;
            size_t pos = 0;
            if (pos < tail.size() && tail[pos] == '.') {
                ++pos;
                int digits = 0;
                while (pos < tail.size() && std::isdigit(
                           static_cast<unsigned char>(tail[pos]))) {
                    if (digits < 3) frac_ms = frac_ms * 10 + (tail[pos] - '0');
                    ++digits; ++pos;
                }
                for (int d = digits; d < 3; ++d) frac_ms *= 10;
            }
            bool has_zone = false;
            int64_t offset_s = 0;
            bool zone_ok = true;
            if (pos < tail.size()) {
                if ((tail[pos] == 'Z' || tail[pos] == 'z') &&
                    pos + 1 == tail.size()) {
                    has_zone = true;
                } else if ((tail[pos] == '+' || tail[pos] == '-') &&
                           tail.size() - pos == 6 && tail[pos + 3] == ':') {
                    try {
                        int hh = std::stoi(tail.substr(pos + 1, 2));
                        int mm = std::stoi(tail.substr(pos + 4, 2));
                        offset_s = (hh * 3600 + mm * 60) *
                                   (tail[pos] == '-' ? -1 : 1);
                        has_zone = true;
                    } catch (...) { zone_ok = false; }
                } else {
                    zone_ok = false;
                }
            }
            if (!zone_ok) {
                errors.push_back({file, path,
                    "Cannot parse date '" + date_str +
                    "' (expected ISO 8601: YYYY-MM-DDTHH:MM:SS[.fff][Z|+HH:MM])"});
                continue;
            }
            std::time_t tt;
            if (has_zone) {
#ifdef _WIN32
                tt = _mkgmtime(&tm_val);
#else
                tt = timegm(&tm_val);
#endif
                tt -= offset_s;
            } else {
                tt = std::mktime(&tm_val);
            }

            DateTrigger dt;
            dt.fire_at = std::chrono::system_clock::from_time_t(tt) +
                         std::chrono::milliseconds(frac_ms);
            entry.spec = dt;

            entry.trigger_id = generate_content_id(
                EntityType::kTrigger,
                std::vector<std::string_view>{"date", date_str, target_id});

        } else if (type == "manual") {
            // Manual triggers don't create TimerEntry entries.
            // They're implicit (every workflow supports manual runs).
            continue;

        } else if (type == "watch_group") {
            // Watch-group triggers are handled by the watch engine,
            // not the scheduler. Skip here.
            continue;

        } else {
            errors.push_back({file, path,
                "Unknown trigger type '" + type + "'"});
            continue;
        }

        entries.push_back(std::move(entry));
    }

    return entries;
}

}  // anonymous namespace

// ── Parse a single workflow from a YAML root node ───────────────────────

namespace {

YamlLoadResult parse_workflow_node(
    const YAML::Node& root,
    const std::string& file)
{
    YamlLoadResult result;

    // ── Required fields ─────────────────────────────────────────
    std::string wf_name = opt_string(root, "name", "");
    if (wf_name.empty()) {
        result.errors.push_back({file, "name",
            "Workflow must have a 'name' field"});
        return result;
    }

    // ── Standalone job detection ──────────────────────────────────
    // A standalone job is a YAML file with top-level 'steps' (and
    // optionally 'standalone: true'). It produces a JobDef in
    // result.standalone_jobs — NOT a workflow.
    //
    // This lets users write compact job definitions:
    //   name: loterias
    //   standalone: true
    //   triggers:
    //     - type: cron
    //       spec: "55 23 * * *"
    //   steps:
    //     - name: update
    //       command: ./auto-update.job.sh
    //
    // The job appears in `kairos jobs list` and can be run with
    // `kairos jobs run loterias`.

    bool is_standalone = opt_bool(root, "standalone", false);

    // Also auto-detect: has 'steps' at top level but no 'jobs'.
    if (!is_standalone && root["steps"] && root["steps"].IsSequence()
        && (!root["jobs"] || !root["jobs"].IsMap())) {
        is_standalone = true;
    }

    if (is_standalone) {
        if (!root["steps"] || !root["steps"].IsSequence()) {
            result.errors.push_back({file, "steps",
                "Standalone job must have a 'steps' sequence"});
            return result;
        }

        // Use a synthetic workflow ID for job hashing (standalone jobs
        // use "__standalone__" as the parent workflow context).
        const std::string standalone_wf_id = "__standalone__";

        // Build the JobDef by reusing parse_job with a synthetic node.
        // Construct a YAML node that looks like a job definition.
        YAML::Node job_node;
        job_node["name"] = wf_name;
        job_node["steps"] = root["steps"];

        if (root["condition"] && root["condition"].IsScalar()) {
            job_node["condition"] = root["condition"];
        }
        if (root["env"] && root["env"].IsMap()) {
            job_node["env"] = root["env"];
        }
        if (root["working_dir"] && root["working_dir"].IsScalar()) {
            job_node["working_dir"] = root["working_dir"];
        }
        if (root["continue_on_error"]) {
            job_node["continue_on_error"] = root["continue_on_error"];
        }
        // §6 Tags: forward tags to the synthetic job node.
        if (root["tags"] && root["tags"].IsSequence()) {
            job_node["tags"] = root["tags"];
        }

        auto job = parse_job(wf_name, job_node, standalone_wf_id,
                             result.errors, file);

        // Parse triggers targeting this standalone job.
        auto triggers = parse_triggers(
            root["triggers"], job.job_id, job.job_name,
            TriggerEvent::TargetKind::StandaloneJob,
            result.errors, file);

        result.triggers = std::move(triggers);
        result.standalone_jobs.push_back(std::move(job));
        return result;
    }

    // §15.3: template composition — `uses: <template>` + `with:`.
    if (root["uses"] && root["uses"].IsScalar()) {
        auto templates_dir = fs::path(file).parent_path() / "templates";
        auto expanded = expand_template(
            templates_dir, root["uses"].as<std::string>(),
            root["with"], file, "uses", result.errors);
        if (expanded && result.errors.empty()) {
            // The template becomes the workflow body; the composer's
            // name (and tags/notifications/triggers if given) win.
            auto name = root["name"]
                ? root["name"].as<std::string>() : std::string();
            auto tags = parse_tags(root);
            (*expanded)["name"] = name.empty()
                ? root["uses"].as<std::string>() : name;
            if (!tags.empty()) {
                YAML::Node tags_node;
                for (const auto& t : tags) tags_node.push_back(t);
                (*expanded)["tags"] = tags_node;
            }
            // Recurse: parse the expanded node as a normal workflow.
            return parse_workflow_node(*expanded, file);
        }
        return result;  // errors populated.
    }

    // ── Jobs (multi-job workflow) ───────────────────────────────
    if (!root["jobs"] || !root["jobs"].IsMap()) {
        result.errors.push_back({file, "jobs",
            "Workflow must have a 'jobs' mapping "
            "(or use top-level 'steps' for a standalone job)"});
        return result;
    }

    // Collect job names for the workflow hash.
    std::vector<std::string> job_names;
    for (const auto& kv : root["jobs"]) {
        job_names.push_back(kv.first.as<std::string>());
    }

    // Generate workflow ID early (needed for job hashing).
    std::string wf_id;
    if (root["id"] && root["id"].IsScalar()) {
        // If an explicit ID is provided, use it directly.
        wf_id = root["id"].as<std::string>();
    } else {
        wf_id = generate_content_id(
            EntityType::kWorkflow,
            workflow_hash_input(wf_name, job_names));
    }

    // Parse jobs.
    std::vector<JobDef> jobs;
    // Map from YAML key → job_id (for needs resolution).
    std::unordered_map<std::string, std::string> key_to_id;

    for (const auto& kv : root["jobs"]) {
        std::string key = kv.first.as<std::string>();
        auto job = parse_job(key, kv.second, wf_id,
                             result.errors, file);
        key_to_id[key] = job.job_id;
        jobs.push_back(std::move(job));
    }

    // Resolve `needs` references: YAML uses job keys (e.g., "build"),
    // which must be mapped to content-addressable IDs.
    // If a needs entry matches a YAML key, replace with the ID.
    for (auto& job : jobs) {
        for (auto& need : job.needs) {
            auto it = key_to_id.find(need);
            if (it != key_to_id.end()) {
                need = it->second;
            } else {
                // Check if it's already a valid ID (starts with "job-").
                if (need.substr(0, 4) != "job-") {
                    result.errors.push_back({file,
                        "jobs." + job.job_name + ".needs",
                        "Unknown dependency '" + need +
                        "' — not a known job key in this workflow"});
                }
            }
        }
    }

    // ── Build DAG ───────────────────────────────────────────────
    std::vector<DagNode> dag_nodes;
    dag_nodes.reserve(jobs.size());
    for (const auto& job : jobs) {
        DagNode dn;
        dn.job_id = job.job_id;
        dn.job_name = job.job_name;
        dn.needs = job.needs;
        dn.condition_expr = job.condition_expr;
        dn.continue_on_error = job.continue_on_error;
        dag_nodes.push_back(std::move(dn));
    }

    try {
        auto dag = WorkflowDag::build(dag_nodes);

        // Check for cycles (spec §6.7 step 5).
        auto cycle = dag.find_cycle();
        if (cycle) {
            std::string cycle_str;
            for (const auto& cid : *cycle) {
                if (!cycle_str.empty()) cycle_str += " → ";
                cycle_str += cid;
            }
            result.errors.push_back({file, "jobs",
                "Cycle detected in job dependencies: " + cycle_str});
            return result;
        }

        // ── Build workflow def ──────────────────────────────────
        WorkflowDef wf{
            wf_id,
            wf_name,
            std::move(jobs),
            std::move(dag),
            parse_tags(root)  // §6 Workflow-level tags
        };

        // §15.4 notification hooks (not part of the content hash).
        wf.notifications = parse_notifications(root);

        // §15.11 per-workflow retention override.
        if (root["retention"] && root["retention"].IsMap()) {
            const auto& r = root["retention"];
            if (r["max_runs"]) {
                wf.retention.max_runs = r["max_runs"].as<int>(0);
            }
            if (r["max_age"]) {
                wf.retention.max_age_days =
                    r["max_age"].as<std::string>("0") == "7d"
                        ? 7  // tolerate the roadmap's "7d" spelling
                        : r["max_age"].as<int>(0);
                // Also accept plain "N" days via the int cast above;
                // duration strings like "7d":
                if (r["max_age"].IsScalar()) {
                    auto v = r["max_age"].as<std::string>("0");
                    if (v.size() > 1 && v.back() == 'd') {
                        wf.retention.max_age_days =
                            std::stoi(v.substr(0, v.size() - 1));
                    }
                }
            }
            if (r["keep_failures"]) {
                wf.retention.keep_failures =
                    r["keep_failures"].as<bool>(true);
            }
        }

        // ── Extract triggers ────────────────────────────────────
        auto triggers = parse_triggers(
            root["triggers"], wf.workflow_id, wf.workflow_name,
            TriggerEvent::TargetKind::Workflow,
            result.errors, file);

        result.triggers = std::move(triggers);
        result.workflows.push_back(std::move(wf));

    } catch (const std::exception& e) {
        result.errors.push_back({file, "jobs",
            std::string("DAG construction failed: ") + e.what()});
        return result;
    }

    return result;
}

}  // anonymous namespace

// ── Public API: load_workflow_file ───────────────────────────────────────

YamlLoadResult load_workflow_file(const fs::path& path) {
    YamlLoadResult result;

    if (!fs::exists(path)) {
        result.errors.push_back({path.string(), "",
            "File not found: " + path.string()});
        return result;
    }

    try {
        // Read the exact bytes once: they are both parsed and hashed so the
        // Villa registry digest matches what was actually loaded.
        std::string bytes;
        {
            std::ifstream in(path, std::ios::binary);
            if (!in) {
                result.errors.push_back({path.string(), "",
                    "Cannot read file: " + path.string()});
                return result;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            bytes = ss.str();
        }
        YAML::Node root = YAML::Load(bytes);
        auto r = parse_workflow_node(root, path.string());
        auto source_hash = engine::villa::sha256_hex(bytes);

        // Merge into result.
        result.workflows = std::move(r.workflows);
        result.standalone_jobs = std::move(r.standalone_jobs);
        result.triggers = std::move(r.triggers);
        result.errors = std::move(r.errors);

        // Record provenance for the /yaml API endpoints (Roadmap §3.8.1).
        for (auto& wf : result.workflows) {
            wf.source_path = path.string();
            wf.source_sha256 = source_hash;
        }

    } catch (const YAML::Exception& e) {
        result.errors.push_back({path.string(), "",
            "YAML parse error: " + std::string(e.what())});
    }

    return result;
}

// ── Public API: load_workflow_string ─────────────────────────────────────

YamlLoadResult load_workflow_string(const std::string& yaml_content,
                                     const std::string& source_name) {
    YamlLoadResult result;

    try {
        YAML::Node root = YAML::Load(yaml_content);
        return parse_workflow_node(root, source_name);

    } catch (const YAML::Exception& e) {
        result.errors.push_back({source_name, "",
            "YAML parse error: " + std::string(e.what())});
    }

    return result;
}

// ── Public API: load_workflows_dir ──────────────────────────────────────

YamlLoadResult load_workflows_dir(const fs::path& dir) {
    YamlLoadResult result;

    if (!fs::exists(dir) || !fs::is_directory(dir)) {
        result.errors.push_back({dir.string(), "",
            "Workflow directory not found: " + dir.string()});
        return result;
    }

    // Collect YAML files, sorted for determinism.
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto ext = entry.path().extension().string();
        if (ext == ".yaml" || ext == ".yml") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    // Duplicate ID tracking.
    std::unordered_map<std::string, std::string> seen_ids;  // id → file

    for (const auto& f : files) {
        auto r = load_workflow_file(f);

        // Check for duplicate IDs.
        for (const auto& wf : r.workflows) {
            auto it = seen_ids.find(wf.workflow_id);
            if (it != seen_ids.end()) {
                result.errors.push_back({f.string(), "id",
                    "Duplicate workflow ID '" + wf.workflow_id +
                    "' (also in " + it->second + ")"});
            } else {
                seen_ids[wf.workflow_id] = f.string();
                result.workflows.push_back(wf);
            }
        }

        // Merge triggers, standalone jobs, and errors.
        result.triggers.insert(result.triggers.end(),
            r.triggers.begin(), r.triggers.end());
        result.standalone_jobs.insert(result.standalone_jobs.end(),
            std::make_move_iterator(r.standalone_jobs.begin()),
            std::make_move_iterator(r.standalone_jobs.end()));
        result.errors.insert(result.errors.end(),
            r.errors.begin(), r.errors.end());
    }

    return result;
}

// ── Parse watch group definitions ───────────────────────────────────────

namespace {

WatchGroupDef parse_watch_group_node(
    const YAML::Node& node,
    std::vector<YamlError>& errors,
    const std::string& file)
{
    WatchGroupDef group;

    // Name is required.
    group.group_name = opt_string(node, "name", "");
    if (group.group_name.empty()) {
        errors.push_back({file, "watch_groups[].name",
            "Watch group must have a 'name' field"});
    }

    // Enabled.
    group.enabled = opt_bool(node, "enabled", true);

    // Watch items (paths/globs).
    group.watch_items = read_string_vec(node["watch_items"]);
    // Also accept "paths" as an alias (Kairos migration format).
    if (group.watch_items.empty()) {
        group.watch_items = read_string_vec(node["paths"]);
    }
    if (group.watch_items.empty()) {
        errors.push_back({file,
            "watch_groups." + group.group_name + ".watch_items",
            "Watch group must have at least one watch_item or path"});
    }

    // Mode.
    group.mode = parse_watch_mode(
        opt_string(node, "mode", "hybrid"));

    // Scanning parameters.
    group.max_depth = opt_int(node, "max_depth", 10);

    // Sample rate: accept int (seconds) or string duration.
    if (node["sample_rate"] && node["sample_rate"].IsScalar()) {
        auto sr_str = node["sample_rate"].as<std::string>();
        auto dur = parse_duration_seconds(sr_str);
        group.sample_rate = dur.count() > 0 ? dur
            : std::chrono::seconds{300};
    } else if (node["sample_interval"] && node["sample_interval"].IsScalar()) {
        auto si_str = node["sample_interval"].as<std::string>();
        group.sample_rate = parse_duration_seconds(si_str);
    } else if (node["sample_interval_s"] && node["sample_interval_s"].IsScalar()) {
        int s = node["sample_interval_s"].as<int>();
        group.sample_rate = std::chrono::seconds{s > 0 ? s : 300};
    } else if (node["sample_rate_s"] && node["sample_rate_s"].IsScalar()) {
        int s = node["sample_rate_s"].as<int>();
        group.sample_rate = std::chrono::seconds{s > 0 ? s : 300};
    }

    // Max files.
    group.max_files = opt_int(node, "max_files", 100000);

    // Hash policy.
    group.hash_policy = parse_hash_policy(
        opt_string(node, "hash_policy", "size+mtime"));
    // Also accept compute_hashes: false → MtimeOnly.
    if (node["compute_hashes"] && node["compute_hashes"].IsScalar()) {
        if (!node["compute_hashes"].as<bool>()) {
            group.hash_policy = HashPolicy::MtimeOnly;
        }
    }

    // Pattern.
    if (node["pattern"] && node["pattern"].IsScalar()) {
        group.pattern = node["pattern"].as<std::string>();
    }

    // Exclude globs.
    group.exclude_globs = read_string_vec(node["exclude_globs"]);
    // Also accept "excludes" and "exclude_patterns" as aliases.
    if (group.exclude_globs.empty()) {
        group.exclude_globs = read_string_vec(node["excludes"]);
    }
    if (group.exclude_globs.empty()) {
        group.exclude_globs = read_string_vec(node["exclude_patterns"]);
    }

    // Symlink policy.
    auto sym_str = opt_string(node, "symlink_policy", "follow");
    if (sym_str == "follow" || sym_str == "true") {
        group.symlink_policy = SymlinkPolicy::Follow;
    } else {
        group.symlink_policy = SymlinkPolicy::NoFollow;
    }
    // Also accept "follow_symlinks" boolean.
    if (node["follow_symlinks"] && node["follow_symlinks"].IsScalar()) {
        group.symlink_policy = node["follow_symlinks"].as<bool>()
            ? SymlinkPolicy::Follow : SymlinkPolicy::NoFollow;
    }

    // Rules.
    if (node["rules"] && node["rules"].IsSequence()) {
        for (const auto& rule_node : node["rules"]) {
            WatchRuleDef rule;
            rule.rule_name = opt_string(rule_node, "name", "");
            if (rule.rule_name.empty()) {
                errors.push_back({file,
                    "watch_groups." + group.group_name + ".rules[].name",
                    "Watch rule must have a 'name' field"});
                continue;
            }

            rule.condition = opt_string(rule_node, "condition", "true");
            rule.severity = opt_string(rule_node, "severity", "info");
            rule.description = opt_string(rule_node, "description", "");

            // Event types filter.
            rule.event_types = read_string_vec(rule_node["event_types"]);
            // Also accept "events" as alias.
            if (rule.event_types.empty()) {
                rule.event_types = read_string_vec(rule_node["events"]);
            }

            // Trigger target — three spellings:
            //   trigger: {workflow: name} / {job: name}   (legacy map)
            //   target: name                              (legacy shorthand)
            //   action: {type: run_workflow|run_job,      (§10.2 explicit
            //           target: name, cooldown: 30s}       action block)
            if (rule_node["trigger"] && rule_node["trigger"].IsMap()) {
                auto& trig = rule_node["trigger"];
                if (trig["workflow"]) {
                    rule.trigger_target = trig["workflow"].as<std::string>();
                    rule.trigger_is_workflow = true;
                } else if (trig["job"]) {
                    rule.trigger_target = trig["job"].as<std::string>();
                    rule.trigger_is_workflow = false;
                }
            } else if (rule_node["target"] && rule_node["target"].IsScalar()) {
                // Shorthand: "target: workflow_name".
                rule.trigger_target = rule_node["target"].as<std::string>();
                rule.trigger_is_workflow = true;
            }

            if (rule_node["action"] && rule_node["action"].IsMap()) {
                const auto& act = rule_node["action"];
                auto type = act["type"]
                    ? act["type"].as<std::string>("run_workflow")
                    : "run_workflow";
                if (act["target"] && act["target"].IsScalar()) {
                    rule.trigger_target =
                        act["target"].as<std::string>();
                }
                rule.trigger_is_workflow = (type != "run_job");
                if (act["cooldown"]) {
                    auto cd = parse_timeout(act, "cooldown");
                    if (cd) rule.cooldown = *cd;
                }
            } else if (rule_node["cooldown"] &&
                       rule_node["cooldown"].IsScalar()) {
                // Cooldown also accepted at rule level without action.
                auto cd = parse_timeout(rule_node, "cooldown");
                if (cd) rule.cooldown = *cd;
            }

            group.rules.push_back(std::move(rule));
        }
    }

    // §6 Tags.
    group.tags = parse_tags(node);

    // Generate content-addressable ID.
    std::string hash_input = group.group_name;
    for (const auto& item : group.watch_items) {
        hash_input += '\0';
        hash_input += item;
    }
    group.group_id = generate_content_id(
        EntityType::kWatchGroup, hash_input);

    return group;
}

}  // anonymous namespace

// ── Public API: load_watch_groups_file ───────────────────────────────────

YamlLoadResult load_watch_groups_file(const fs::path& path) {
    YamlLoadResult result;

    if (!fs::exists(path)) {
        result.errors.push_back({path.string(), "",
            "File not found: " + path.string()});
        return result;
    }

    try {
        YAML::Node root = YAML::LoadFile(path.string());

        // Expect top-level "watch_groups" array.
        YAML::Node groups_node;
        if (root["watch_groups"] && root["watch_groups"].IsSequence()) {
            groups_node = root["watch_groups"];
        } else if (root.IsSequence()) {
            // Allow bare array at top level.
            groups_node = root;
        } else {
            result.errors.push_back({path.string(), "",
                "Expected 'watch_groups' sequence at top level"});
            return result;
        }

        for (const auto& node : groups_node) {
            auto group = parse_watch_group_node(
                node, result.errors, path.string());
            // Record provenance for the /yaml API endpoint (§3.8.1).
            group.source_path = path.string();
            result.watch_groups.push_back(std::move(group));
        }

    } catch (const YAML::Exception& e) {
        result.errors.push_back({path.string(), "",
            "YAML parse error: " + std::string(e.what())});
    }

    return result;
}

// ── Public API: load_watch_groups_string ─────────────────────────────────

YamlLoadResult load_watch_groups_string(const std::string& yaml_content,
                                         const std::string& source_name) {
    YamlLoadResult result;

    try {
        YAML::Node root = YAML::Load(yaml_content);

        YAML::Node groups_node;
        if (root["watch_groups"] && root["watch_groups"].IsSequence()) {
            groups_node = root["watch_groups"];
        } else if (root.IsSequence()) {
            groups_node = root;
        } else {
            result.errors.push_back({source_name, "",
                "Expected 'watch_groups' sequence"});
            return result;
        }

        for (const auto& node : groups_node) {
            auto group = parse_watch_group_node(
                node, result.errors, source_name);
            result.watch_groups.push_back(std::move(group));
        }

    } catch (const YAML::Exception& e) {
        result.errors.push_back({source_name, "",
            "YAML parse error: " + std::string(e.what())});
    }

    return result;
}

// ── Public API: load_watch_groups_dir ────────────────────────────────────

YamlLoadResult load_watch_groups_dir(const fs::path& dir) {
    YamlLoadResult result;

    if (!fs::exists(dir) || !fs::is_directory(dir)) {
        result.errors.push_back({dir.string(), "",
            "Watch groups directory not found: " + dir.string()});
        return result;
    }

    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto ext = entry.path().extension().string();
        if (ext == ".yaml" || ext == ".yml") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    for (const auto& f : files) {
        auto r = load_watch_groups_file(f);
        result.watch_groups.insert(result.watch_groups.end(),
            r.watch_groups.begin(), r.watch_groups.end());
        result.errors.insert(result.errors.end(),
            r.errors.begin(), r.errors.end());
    }

    return result;
}

// ── Public API: load_all ────────────────────────────────────────────────

YamlLoadResult load_all(const fs::path& workflows_dir,
                          const fs::path& watch_groups_path) {
    YamlLoadResult result;

    // Load workflows.
    if (fs::exists(workflows_dir) && fs::is_directory(workflows_dir)) {
        auto wr = load_workflows_dir(workflows_dir);
        result.workflows = std::move(wr.workflows);
        result.standalone_jobs = std::move(wr.standalone_jobs);
        result.triggers = std::move(wr.triggers);
        result.errors = std::move(wr.errors);
    }

    // Load watch groups: path can be a file or directory.
    if (fs::exists(watch_groups_path)) {
        YamlLoadResult wgr;
        if (fs::is_directory(watch_groups_path)) {
            wgr = load_watch_groups_dir(watch_groups_path);
        } else {
            wgr = load_watch_groups_file(watch_groups_path);
        }
        result.watch_groups = std::move(wgr.watch_groups);
        result.errors.insert(result.errors.end(),
            wgr.errors.begin(), wgr.errors.end());
    }

    return result;
}

}  // namespace kairos::config
