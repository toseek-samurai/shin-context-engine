#include "shin/observer/local_client_setup.h"
#include "shin/observer/local_package.h"
#include "shin/observer/observer.h"
#include "client_config.h"
#include <set>
#ifdef _WIN32
#include <array>
#include <windows.h>
#endif

namespace shin::observer {
namespace {
fs::path location(const char* variable, const fs::path& fallback, char** environment) {
    fs::path path;
#ifdef _WIN32
    if (!environment) {
        // The desktop entry point has no CRT environment array. Read only the
        // requested override from the process's native environment.
        const std::wstring name(variable, variable + std::char_traits<char>::length(variable));
        std::array<wchar_t, 32768> value{};
        const auto size = GetEnvironmentVariableW(name.c_str(), value.data(), static_cast<DWORD>(value.size()));
        if (size >= value.size())
            throw Error("client-config-path", "A client configuration environment override exceeds the Windows path limit.");
        if (size) path = fs::path(std::wstring(value.data(), size));
    } else
#endif
    {
        const std::string key = std::string(variable) + "=";
        for (auto** entry = environment; entry && *entry; ++entry) {
            if (!std::string_view(*entry).starts_with(key)) continue;
            path = fs::path(*entry + key.size());
            break;
        }
    }
    if (path.empty()) return fallback;
    if (!path.is_absolute()) throw Error("client-config-path", "A client configuration environment override must be an absolute path.");
    return path.lexically_normal();
}
bool present(const fs::path& path) { return fs::symlink_status(path).type() != fs::file_type::not_found; }
Json arguments(const Json& server, const std::string& client) {
    if (!server.is_object()) return Json::array();
    if (client != "opencode") return server.value("args", Json::array());
    auto result = server.value("command", Json::array());
    if (!result.is_array() || result.empty()) return Json::array();
    result.erase(result.begin()); return result;
}
void create_parents(const fs::path& path) {
    if (present(path)) { directory_identity(path); return; }
    create_parents(path.parent_path()); ensure_private_directory(path);
}
std::string merged(const std::string& source, const Json& server, const std::string& client) {
    try {
        if (client == "codex") return client_config::merge_toml(source, server);
        if (client == "hermes") return client_config::merge_yaml(source, server);
        return client_config::merge_json(source, server, client);
    } catch (const Error&) { throw; }
    catch (...) { throw Error("client-config-invalid", "Client settings could not be parsed or safely updated. The original file was preserved."); }
}
void remember_homebrew_client(const fs::path& home, const std::string& client, const fs::path& config) {
    if (!homebrew_managed() || !present(home / "registry")) return;
    const auto directory = home / "mcp-configurations";
    ensure_private_directory(directory);
    StateStore store(directory, true);
    store.recover_pending();
    auto saved = store.load().value_or(Json::object());
    if (!saved.is_object() || (!saved.contains(config.string()) && saved.size() >= 69))
        throw Error("client-config-limit", "The list of known MCP settings cannot accept another file.");
    if (saved.value(config.string(), "") != client) {
        saved[config.string()] = client;
        store.save(saved);
    }
}
}
std::vector<fs::path> local_client_live_roots(const fs::path& executable, const fs::path& home,
                                            const std::string& client, const fs::path& config) {
    const auto refuse = [] { throw Error("client-access-unavailable", "The selected agent's MCP access changed or cannot be verified. Review its connection settings."); };
    directory_identity(config.parent_path());
    const auto server = client_config::read_server(read_user_config(config, kMaximumStateBytes), client);
    if (!server.is_object()) refuse();
    std::string command;
    if (client == "opencode") {
        if (server.value("type", "") != "local" || !server.contains("command") || !server.at("command").is_array() ||
            server.at("command").empty() || !server.at("command").front().is_string()) refuse();
        command = server.at("command").front().get<std::string>();
    } else {
        if (!server.contains("command") || !server.at("command").is_string() || server.contains("url")) refuse();
        command = server.at("command").get<std::string>();
        for (const auto* key : {"type", "transport"}) if (server.contains(key) && server.at(key) != "stdio") refuse();
    }
    std::error_code error;
    if (!fs::path(command).is_absolute() || fs::weakly_canonical(command, error) != executable || error) refuse();
    const auto args = arguments(server, client);
    if (!args.is_array() || args.size() > kMcpClientArgumentLimit) refuse();
    std::set<std::string> seen;
    std::set<fs::path> unique;
    std::vector<fs::path> roots;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (i + 1 >= args.size() || !args[i].is_string() || !args[i+1].is_string()) refuse();
        const auto flag = args[i].get<std::string>(), value = args[i+1].get<std::string>();
        if (flag == "--root") {
            const fs::path path(value);
            if (!path.is_absolute() || path.lexically_normal() != path || !unique.insert(path).second) refuse();
            roots.push_back(path);
        } else {
            if (!seen.insert(flag).second) refuse();
            if (flag == "--home") { if (fs::path(value).lexically_normal() != home) refuse(); }
            else if (flag == "--client-config") { if (fs::path(value) != config) refuse(); }
            else if (flag == "--client-format") { if (value != client) refuse(); }
            else refuse();
        }
    }
    if (roots.empty() || roots.size() > kMcpCatalogRootLimit || !seen.contains("--home") ||
        !seen.contains("--client-config") || !seen.contains("--client-format")) refuse();
    if (server.contains("enabled")) {
        if (!server.at("enabled").is_boolean()) refuse();
        if (!server.at("enabled").get<bool>()) return {};
    }
    return roots;
}
Json local_client_connections(const fs::path& executable, const fs::path& root,
                              const fs::path& home, Json targets) {
    for (auto& target : targets.at("targets")) {
        target["access_state"] = "not-configured";
        if (target.value("config", "").empty()) continue;
        const auto client = target.at("client").get<std::string>();
        if (client == "codex" || client == "claude") {
            auto skill_location = target.value("skill_home", target.at("config").get<std::string>());
            try { target["skill"] = local_agent_skill(executable, client, fs::path(skill_location)); }
            catch (const Error& error) { target["skill"] = {{"state", "unavailable"}, {"error", error_json(error)}}; }
            catch (...) { target["skill"] = {{"state", "unavailable"}}; }
        }
        try {
            const auto plan = local_client_connect(executable, root, home, target.at("client"),
                                                   fs::path(target.at("config").get<std::string>()), "");
            for (const auto* key : {"access_state", "access_configured", "live_catalog", "restart_required"}) target[key] = plan.at(key);
        } catch (const Error& error) {
            target["access_state"] = "review-required"; target["access_error"] = error.code;
        } catch (...) { target["access_state"] = "review-required"; target["access_error"] = "client-config-invalid"; }
    }
    return targets;
}
fs::path local_skill_location(const std::string& client, const fs::path& user_home, char** environment) {
    if (client == "codex") return location("CODEX_HOME", user_home / ".codex", environment) / "config.toml";
    if (client == "claude") return location("CLAUDE_CONFIG_DIR", user_home / ".claude", environment);
    throw Error("invalid-arguments", "This agent has no bundled instructions.");
}
Json local_client_targets(const fs::path& user_home, char** environment) {
    Json targets = Json::array();
    std::set<fs::path> seen;
    auto add = [&](const std::string& client, const std::string& label, const fs::path& path) {
        if (!seen.insert(path).second) return;
        targets.push_back({{"client", client}, {"label", label}, {"config", path.string()},
            {"detected", present(path.parent_path())}, {"config_exists", present(path)}});
    };
    auto unavailable = [&](const std::string& client, const std::string& label) {
        targets.push_back({{"client", client}, {"label", label}, {"config", ""}, {"detected", true},
            {"config_exists", false}, {"choose_config_required", true}});
    };
    try { add("codex", "Codex", local_skill_location("codex", user_home, environment)); }
    catch (const std::exception&) { unavailable("codex", "Codex"); }
    try {
        const auto custom = location("CLAUDE_CONFIG_DIR", {}, environment);
        const auto config = (custom.empty() ? user_home : custom) / ".claude.json";
        const auto skill_home = local_skill_location("claude", user_home, environment);
        if (!seen.contains(config)) {
            add("claude", "Claude Code", config);
            targets.back()["detected"] = present(config) || present(skill_home);
            targets.back()["skill_home"] = skill_home.string();
        }
    } catch (const std::exception&) { unavailable("claude", "Claude Code"); }
    try {
    const auto opencode = location("XDG_CONFIG_HOME", user_home / ".config", environment) / "opencode";
    const auto opencode_file = present(opencode / "opencode.jsonc") ? opencode / "opencode.jsonc" : opencode / "opencode.json";
    add("opencode", "OpenCode", location("OPENCODE_CONFIG", opencode_file, environment));
    } catch (const std::exception&) { unavailable("opencode", "OpenCode"); }
    try { add("command-code", "Command Code", user_home / ".commandcode/mcp.json"); }
    catch (const std::exception&) { unavailable("command-code", "Command Code"); }
    const auto hermes = user_home / ".hermes";
    try { add("hermes", "Hermes", location("HERMES_HOME", hermes, environment) / "config.yaml"); }
    catch (const std::exception&) { unavailable("hermes", "Hermes"); }
    const auto profiles = hermes / "profiles";
    if (fs::is_directory(profiles) && !fs::is_symlink(profiles)) {
        std::vector<fs::path> configs;
        for (const auto& entry : fs::directory_iterator(profiles)) {
            if (configs.size() >= 64) throw Error("client-config-limit", "Too many Hermes profiles; select a configuration file explicitly.");
            if (!entry.is_symlink() && entry.is_directory() && fs::is_regular_file(entry.path() / "config.yaml"))
                configs.push_back(entry.path() / "config.yaml");
        }
        std::sort(configs.begin(), configs.end());
        for (const auto& path : configs) add("hermes", "Hermes — " + path.parent_path().filename().string(), path);
    }
    return {{"ok", true}, {"schema_version", "shin.client-targets.v1"}, {"targets", targets}, {"client_modified", false}};
}
Json local_client_transfer_targets(const fs::path& user_home, const fs::path& home, char** environment) {
    auto result = local_client_targets(user_home, environment).at("targets");
    const auto directory = home / "mcp-configurations";
    if (!present(directory)) return result;
    const auto saved = StateStore(directory, false).load();
    if (!saved || !saved->is_object() || saved->size() > 69)
        throw Error("client-config-invalid", "Could not read the list of known MCP settings files.");
    for (const auto& [config, client] : saved->items()) {
        const fs::path path(config);
        if (!path.is_absolute() || path.lexically_normal() != path || !client.is_string())
            throw Error("client-config-invalid", "A recorded MCP settings file is invalid.");
        if (std::none_of(result.begin(), result.end(), [&](const auto& row) { return row.at("config") == config; }))
            result.push_back({{"client", client}, {"config", config}, {"config_exists", present(path)}});
    }
    return result;
}
Json local_client_connect(const fs::path& executable, const fs::path& root,
                          const fs::path& home, const std::string& client,
                          const fs::path& config, const std::string& revision) {
    if (client != "codex" && client != "claude" && client != "opencode" && client != "command-code" && client != "hermes")
        throw Error("invalid-arguments", "Choose codex, claude, opencode, command-code or hermes.");
    if (!config.is_absolute() || config.filename().empty() || config.lexically_normal() != config)
        throw Error("client-config-path", "Choose an absolute, normalized configuration file path.");
    auto setup = local_client_setup(executable, root, home, "generic");
    for (const auto& arg : Json::array({"--client-config", config.string(), "--client-format", client})) setup["server"]["args"].push_back(arg);
    const bool exists = present(config);
    const auto original = exists ? read_user_config(config, kMaximumStateBytes) : std::string();
    if (client == "claude") setup["server"]["type"] = "stdio";
    const auto content = merged(original, setup.at("server"), client);
    if (client == "claude") {
        const auto project_mcp = fs::path(setup.at("root").get<std::string>()) / ".mcp.json";
        client_config::check_claude_project_override(original, setup.at("root").get<std::string>());
        if (present(project_mcp) && !client_config::read_server(read_text(project_mcp, kMaximumStateBytes, false), client).is_null())
            throw Error("client-config-conflict", "This project's .mcp.json already defines shin in Claude Code. Its higher-priority settings were preserved.");
    }
    const auto before = client_config::read_server(original, client);
    const auto before_args = arguments(before, client);
    bool root_present = false, live_catalog = false;
    for (std::size_t i = 0; i + 1 < before_args.size(); i += 2) {
        if (before_args[i] == "--root" && before_args[i+1] == setup.at("root")) root_present = true;
        if (before_args[i] == "--client-config" && before_args[i+1] == config.string()) live_catalog = true;
    }
    const bool configured = root_present && before.value("enabled", true);
    if (content.size() > kMaximumStateBytes) throw Error("client-config-limit", "Updated settings exceed the supported file size; no settings were changed.");
    const auto hash = digest(Json::array({client, config.string(), setup.at("server"), exists, original, content}).dump());
    Json result{{"ok", true}, {"schema_version", "shin.client-connect.v1"}, {"client", client},
        {"config", config.string()}, {"root", setup.at("root")}, {"revision", hash},
        {"changed", content != original}, {"client_modified", false}, {"restart_required", !live_catalog},
        {"live_catalog", live_catalog}, {"access_configured", configured},
        {"access_state", configured ? (live_catalog ? "configured" : "reconnect-required") : "not-configured"},
        {"status", content == original ? "already-configured" : "ready-to-connect"}};
    if (revision.empty()) return result;
    if (revision != hash) throw Error("client-config-changed", "Settings changed after review. Refresh the agent list and try again; no settings were overwritten.");
    remember_homebrew_client(home, client, config);
    if (content == original) return result;
    create_parents(config.parent_path());
    const auto identity = directory_identity(config.parent_path());
    const auto backup_dir = config.parent_path() / ".shin-backups";
    if (!present(backup_dir)) ensure_private_directory(backup_dir);
    const auto lock_dir = backup_dir / digest(config.filename().string()).substr(0, 24);
    if (!present(lock_dir)) ensure_private_directory(lock_dir);
    StateStore lock(lock_dir, true);
    if (present(config) != exists || (exists && read_user_config(config, kMaximumStateBytes) != original))
        throw Error("client-config-changed", "Settings changed during connection. Retry without discarding the other changes.");
    if (exists) {
        const auto backup = lock_dir / (digest(original) + ".backup");
        write_private_archive(backup, original);
        replace_user_config(config, original, content, identity);
        result["backup"] = backup.string();
    } else if (!write_user_archive(config, content))
        throw Error("client-config-changed", "Settings appeared during connection. Review them and try again.");
    result["client_modified"] = true;
    result["status"] = "configured";
    result["access_configured"] = true;
    result["access_state"] = live_catalog ? "configured" : "reconnect-required";
    return result;
}

Json local_client_connect_batch(const fs::path& executable, const fs::path& root,
                                const fs::path& home, const Json& targets, bool apply) {
    if (!targets.is_array() || targets.empty() || targets.size() > 5 + 64)
        throw Error("invalid-arguments", "Choose between one and 69 agent settings files.");
    std::set<fs::path> paths;
    for (const auto& target : targets) {
        if (!target.is_object() || !target.contains("client") || !target.at("client").is_string() ||
            !target.contains("config") || !target.at("config").is_string() ||
            (target.contains("revision") && !target.at("revision").is_string()))
            throw Error("invalid-arguments", "Each selected settings file must name an agent and a configuration path.");
        const fs::path config(target.value("config", ""));
        const auto revision = target.value("revision", "");
        if (!config.is_absolute() || config.filename().empty() || config.lexically_normal() != config)
            throw Error("client-config-path", "Choose an absolute, normalized configuration file path.");
        if (!paths.insert(config).second)
            throw Error("client-config-duplicate", "Choose a different settings file for each target.");
        if (apply && (revision.size() != 64 || revision.find_first_not_of("0123456789abcdef") != std::string::npos))
            throw Error("client-config-review-required", "Review each selected settings file before connecting it.");
    }

    Json result{{"ok", true}, {"schema_version", "shin.client-connect-batch.v1"},
                {"restart_required", false}, {"results", Json::array()}};
    for (const auto& target : targets) {
        Json row;
        try {
            const auto connection = local_client_connect(executable, root, home, target.at("client"),
                fs::path(target.at("config").get<std::string>()), apply ? target.value("revision", "") : std::string{});
            row = {{"ok", true}, {"revision", connection.at("revision")}, {"changed", connection.at("changed")},
                   {"access_state", connection.at("access_state")},
                   {"client_modified", connection.at("client_modified")}, {"restart_required", connection.at("restart_required")}};
            if (connection.value("restart_required", false)) result["restart_required"] = true;
        } catch (const Error& error) {
            row = {{"ok", false}, {"error", error_json(error)}, {"access_state", "review-required"}};
        } catch (const std::exception&) {
            row = {{"ok", false}, {"error", error_json(Error("client-config-invalid", "Agent settings could not be confirmed."))},
                   {"access_state", "review-required"}};
        }
        const bool ok = row.at("ok").get<bool>();
        result["results"].push_back(std::move(row));
        if (!ok) {
            result["ok"] = false;
            break;
        }
    }
    return result;
}
}
