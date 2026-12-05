/// src/config/config_store.cpp
// ╔════════════════════════════════════════════════════════════════════════════╗
// ║  config_store.cpp — Config loading and path resolution                    ║
// ╚════════════════════════════════════════════════════════════════════════════╝

#include "kairos/config/config_store.hpp"
#include "kairos/platform/environment.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>

#if !defined(_WIN32)
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace kairos::config {

// ═══════════════════════════════════════════════════════════════════════════
// Path values from the configuration
// ═══════════════════════════════════════════════════════════════════════════

namespace {

/// Home directory of the current user, or nullopt when unknown.
std::optional<std::string> home_directory() {
#if defined(_WIN32)
    if (auto profile = platform::get_env("USERPROFILE");
        profile && !profile->empty()) {
        return profile;
    }
    return std::nullopt;
#else
    if (auto home = platform::get_env("HOME"); home && !home->empty()) {
        return home;
    }
    // A service started without HOME still has a passwd entry.
    struct passwd pwd {};
    struct passwd* found = nullptr;
    char buf[4096];
    if (::getpwuid_r(::getuid(), &pwd, buf, sizeof(buf), &found) == 0 &&
        found != nullptr && found->pw_dir != nullptr &&
        found->pw_dir[0] != '\0') {
        return std::string(found->pw_dir);
    }
    return std::nullopt;
#endif
}

constexpr bool is_separator(char c) noexcept {
#if defined(_WIN32)
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

}  // namespace

std::filesystem::path expand_user_path(const std::string& value) {
    if (value.empty() || value[0] != '~') return fs::path(value);

    // Only "~" and "~/..." name the current user's home. "~user/..." and
    // file names that merely start with '~' are left alone.
    if (value.size() > 1 && !is_separator(value[1])) return fs::path(value);

    auto home = home_directory();
    if (!home) return fs::path(value);

    // Skip the separator(s): appending a rooted remainder would replace
    // the home directory instead of extending it.
    std::size_t rest = 1;
    while (rest < value.size() && is_separator(value[rest])) ++rest;

    fs::path result(*home);
    if (rest < value.size()) result /= value.substr(rest);
    return result;
}

std::filesystem::path resolve_yaml_dir(
    const std::filesystem::path& config_file,
    const std::string& dir_value)
{
    fs::path p = expand_user_path(dir_value);
    if (p.is_absolute()) return p;

    // Resolve relative to the config file's parent directory.
    auto config_dir = config_file.parent_path();
    if (config_dir.empty()) config_dir = ".";
    return config_dir / p;
}

// ═══════════════════════════════════════════════════════════════════════════
// Config file path resolution (§6.2, Step 1)
// ═══════════════════════════════════════════════════════════════════════════

std::filesystem::path resolve_config_path(const std::string& cli_override) {
    // 1. CLI flag.
    if (!cli_override.empty()) {
        return fs::path(cli_override);
    }

    // 2. Environment variable.
    if (auto env = platform::get_env("KAIROS_CONFIG_FILE"); env && !env->empty()) {
        return fs::path(*env);
    }

    // 3. Platform default.
#if defined(_WIN32)
    if (auto appdata = platform::get_env("APPDATA"); appdata && !appdata->empty()) {
        auto p = fs::path(*appdata) / "kairos" / "kairos.toml";
        if (fs::exists(p)) return p;
    }
#elif defined(__APPLE__)
    if (auto home = platform::get_env("HOME"); home && !home->empty()) {
        auto p = fs::path(*home) / "Library" / "Application Support" / "kairos" / "kairos.toml";
        if (fs::exists(p)) return p;
    }
#else  // Linux / other POSIX
    // XDG_CONFIG_HOME or ~/.config/kairos/
    if (auto xdg = platform::get_env("XDG_CONFIG_HOME"); xdg && !xdg->empty()) {
        auto p = fs::path(*xdg) / "kairos" / "kairos.toml";
        if (fs::exists(p)) return p;
    }
    if (auto home = platform::get_env("HOME"); home && !home->empty()) {
        auto p = fs::path(*home) / ".config" / "kairos" / "kairos.toml";
        if (fs::exists(p)) return p;
    }
    // System default.
    if (fs::exists("/etc/kairos/kairos.toml")) {
        return "/etc/kairos/kairos.toml";
    }
#endif

    // 4. CWD fallback.
    return fs::current_path() / "kairos.toml";
}

// ═══════════════════════════════════════════════════════════════════════════
// Config loading (§6.2, Steps 2–4)
// ═══════════════════════════════════════════════════════════════════════════

LoadResult load_config(
    const std::filesystem::path& config_path,
    const std::unordered_map<std::string, confy::Value>& cli_overrides)
{
    LoadResult result;

    try {
        // Build confy-cpp LoadOptions.
        confy::LoadOptions opts;
        opts.defaults       = build_kairos_defaults();
        opts.prefix         = "KAIROS";
        opts.load_dotenv_file = true;
        opts.mandatory      = {"kairos.data_dir", "kairos.db_path"};

        // Only set file_path if the config file actually exists.
        // This allows running with just env vars / defaults when there
        // is no config file.
        if (fs::exists(config_path)) {
            opts.file_path = config_path.string();
        }

        // Apply CLI overrides.
        for (const auto& [key, val] : cli_overrides) {
            opts.overrides[key] = val;
        }

        // Step 3: Load via confy-cpp.
        confy::Config cfg = confy::Config::load(opts);

        // Step 4: Semantic validation.
        auto errors = validate_config(cfg);
        if (!errors.empty()) {
            result.errors = std::move(errors);
            return result;
        }

        // Build ConfigState snapshot.
        auto state = std::make_shared<ConfigState>();
        state->config_file_path = config_path;
        state->data_dir = expand_user_path(
            cfg.get<std::string>("kairos.data_dir", "."));
        state->db_path  = expand_user_path(
            cfg.get<std::string>("kairos.db_path", "./kairos.db"));
        state->global   = std::move(cfg);
        state->schema_version = 0;  // Set after migration

        result.state = std::move(state);
    }
    catch (const confy::MissingMandatoryConfig& e) {
        ValidationError err;
        err.key_path    = "mandatory";
        err.message     = e.what();
        err.source_file = config_path.string();
        err.source_line = -1;
        result.errors.push_back(std::move(err));
    }
    catch (const confy::FileNotFoundError& e) {
        ValidationError err;
        err.key_path    = "file";
        err.message     = std::string("Config file not found: ") + e.what();
        err.source_file = config_path.string();
        err.source_line = -1;
        result.errors.push_back(std::move(err));
    }
    catch (const confy::ConfigParseError& e) {
        ValidationError err;
        err.key_path    = "parse";
        err.message     = std::string("Config parse error: ") + e.what();
        err.source_file = config_path.string();
        err.source_line = -1;
        result.errors.push_back(std::move(err));
    }
    catch (const std::exception& e) {
        ValidationError err;
        err.key_path    = "unknown";
        err.message     = std::string("Unexpected error: ") + e.what();
        err.source_file = config_path.string();
        err.source_line = -1;
        result.errors.push_back(std::move(err));
    }

    return result;
}

}  // namespace kairos::config
