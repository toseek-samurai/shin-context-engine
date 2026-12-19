#import <Foundation/Foundation.h>
#include "shin/observer/local_client_setup.h"
#include "shin/observer/local_installation.h"
#include "shin/observer/local_mcp_bridge.h"
#include "shin/observer/local_package.h"
#include "shin/observer/local_registry.h"
#include "shin/observer/local_service.h"
#include "shin/observer/local_service_platform.h"
#include "shin/observer/local_updates.h"
#include "../ui/update_window_macos.h"
#include "client_config.h"
#include <cstdio>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <set>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>

#include "local_update_transport_macos.inc"

namespace shin::observer {
namespace {
#include "local_release_kit_macos.inc"
#include "local_update_viewer_macos.inc"

constexpr auto formula = "toseek-samurai/tap/shin-context-engine";
constexpr auto brew_label = "sh.brew.shin-context-engine";
constexpr auto legacy_brew_label = "homebrew.mxcl.shin-context-engine";
constexpr auto schema = "shin.homebrew-transition.v1";
bool present(const fs::path& path) { return fs::exists(fs::symlink_status(path)); }

struct Transfer {
    fs::path user, home, prefix, bin, kit;
    std::string language = "en";
    int parent = 0;
    bool remove_package = false;
};
Transfer options(int argc, char** argv, const fs::path& user) {
    Transfer result{user, user / ".shin-ce", user / ".local/opt/shin-local", user / ".local/bin", {}};
    std::set<std::string> seen;
    for (int i = 2; i < argc; ++i) {
        const std::string key = argv[i];
        require(seen.insert(key).second, "invalid-arguments", "Duplicate migration option.");
        if (key == "--remove-homebrew-package") { result.remove_package = true; continue; }
        require(i + 1 < argc, "invalid-arguments", "A migration option is missing its value.");
        const std::string value = argv[++i];
        if (key == "--home") result.home = fs::absolute(value).lexically_normal();
        else if (key == "--prefix") result.prefix = fs::absolute(value).lexically_normal();
        else if (key == "--bin-dir") result.bin = fs::absolute(value).lexically_normal();
        else if (key == "--kit") result.kit = fs::canonical(value);
        else if (key == "--ui-language" && (value == "ru" || value == "en")) result.language = value;
        else if (key == "--wait-pid" && value == std::to_string(::getppid()) && ::getppid() > 1) result.parent = ::getppid();
        else throw Error("invalid-arguments", "Invalid Homebrew migration option.");
    }
    int arm64 = 0;
    std::size_t length = sizeof(arm64);
    require(homebrew_managed() && ::geteuid() != 0 && ::sysctlbyname("hw.optional.arm64", &arm64, &length, nullptr, 0) == 0 &&
        arm64 == 1, "homebrew-transition-unsupported", "Native Monitor updates are available on Apple Silicon.");
    for (const auto& path : {result.home, result.prefix, result.bin}) {
        const auto relative = path.lexically_relative(user);
        require(!relative.empty() && relative != "." && *relative.begin() != "..",
            "installation-path-conflict", "Use migration paths inside your user directory.");
    }
    return result;
}

bool running(const fs::path& home) {
    return present(home / "service") && StateStore(home / "service", false).writer_present();
}
void wait_stopped(const fs::path& home) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(55);
    while (running(home)) {
        require(std::chrono::steady_clock::now() < end, "installation-service-busy", "The previous service is still stopping.");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
}
std::string registry_identity(const fs::path& home) {
    const auto path = home / "registry/state.json";
    return present(path) ? digest(read_text(path, kMaximumStateBytes, true)) : "";
}

class Brew {
    fs::path program;
    NSDictionary* environment = nil;
public:
    const fs::path opt{SHIN_OBSERVER_HOMEBREW_PREFIX};
    const fs::path keg = fs::canonical(opt);
    const fs::path cli = keg / "bin/shin-ce";
    const std::string image = service_executable_identity(cli);
    const Json runtime = local_mcp_runtime_binding(cli);
    explicit Brew(const fs::path& user) {
        require(fs::canonical(current_executable_path()) == cli && !runtime.is_null(),
            "homebrew-transition-source-changed", "Start the migration from the currently selected Homebrew package.");
        program = fs::canonical(opt.parent_path().parent_path() / "bin/brew");
        struct stat info{};
        require(::lstat(program.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            (info.st_uid == ::geteuid() || info.st_uid == 0) && !(info.st_mode & 06022),
            "homebrew-transition-source-changed", "The owning Homebrew command could not be verified.");
        NSMutableDictionary* values = [@{@"PATH":@"/usr/bin:/bin", @"HOME":ns(user.string()), @"LC_ALL":@"C",
            @"HOMEBREW_NO_AUTO_UPDATE":@"1", @"HOMEBREW_NO_AUTOREMOVE":@"1", @"HOMEBREW_NO_ANALYTICS":@"1"} mutableCopy];
        for (NSString* key in @[@"XDG_CONFIG_HOME", @"HOMEBREW_CACHE", @"HOMEBREW_LOGS", @"HOMEBREW_TEMP"]) {
            NSString* value = NSProcessInfo.processInfo.environment[key];
            if (value.length) values[key] = value;
        }
        environment = [values copy];
    }
    std::string call(const std::vector<std::string>& command) const {
        std::string result;
        try { run(program, command, 80, &result, {}, environment, true); }
        catch (const Error&) { throw Error("homebrew-transition-command-failed", "Homebrew could not complete the Shin package operation."); }
        return result;
    }
    void require_current() const {
        require(fs::canonical(opt) == keg && service_executable_identity(cli) == image,
            "homebrew-transition-source-changed", "Homebrew selected a different Shin package. Review the migration again.");
    }
    Json service(const fs::path& home) const {
        const auto values = parse_json(call({"services", "info", "--json", formula}));
        require(values.is_array() && values.size() == 1, "homebrew-transition-service", "Could not identify the Homebrew service.");
        const auto& value = values.at(0);
        const auto peer = running(home) ? std::optional(verified_local_service_peer(home)) : std::nullopt;
        require(!peer || peer->executable == cli, "installation-service-conflict", "Another service owns the selected data directory.");
        const bool registered = value.value("registered", false);
        const bool loaded = value.value("loaded", value.value("running", false));
        if (registered || loaded) {
            const auto name = value.at("service_name").get<std::string>();
            require((name == brew_label || name == legacy_brew_label) && value.at("user") != "root",
                "homebrew-transition-service", "The Homebrew service belongs to another launch configuration.");
            const auto file = fs::canonical(fs::path(value.at("file").get<std::string>()));
            const auto bytes = read_text(file, 65536, false);
            NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
            id plist = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nullptr error:nullptr];
            require([plist isKindOfClass:NSDictionary.class] && [plist[@"Label"] isEqualToString:ns(name)] &&
                [plist[@"ProgramArguments"] isEqual:@[ns((opt / "bin/shin-ce").string()), @"serve", @"--registered", @"--home", ns(home.string())]],
                "homebrew-transition-service", "Homebrew is configured to start Shin from a different package or data directory.");
            const auto pid = value.find("pid");
            require(!peer || (pid != value.end() && pid->is_number_integer() && *pid == peer->pid),
                "homebrew-transition-service", "The verified service is not the process reported by Homebrew.");
        }
        return {{"registered", registered}, {"loaded", loaded}, {"running", peer.has_value()}};
    }
};

Json plan_clients(const Transfer& request, const Brew& brew, const fs::path& stage, char** environment) {
    const auto targets = local_client_transfer_targets(request.user, request.home, environment);
    Json planned = Json::array();
    for (const auto& target : targets) {
        const fs::path config(target.value("config", ""));
        if (config.empty() || !target.value("config_exists", false)) continue;
        const auto client = target.at("client").get<std::string>();
        const auto source = read_user_config(config, kMaximumStateBytes);
        auto server = client_config::read_server(source, client);
        if (!server.is_object() || !server.contains("command")) continue;
        auto command = server.at("command");
        Json arguments = server.value("args", Json::array());
        if (client == "opencode") {
            if (!command.is_array() || command.empty()) continue;
            arguments = command;
            command = arguments.front();
            arguments.erase(arguments.begin());
        }
        if (!command.is_string()) continue;
        const auto path = fs::path(command.get<std::string>());
        std::error_code error;
        if (!path.is_absolute() || fs::canonical(path, error) != brew.keg / "bin/shin-mcp" || error) continue;
        require(arguments.is_array() && arguments.size() <= kMcpClientArgumentLimit && arguments.size() % 2 == 0 && !server.contains("url"),
            "client-config-conflict", "A Homebrew Shin connection needs review before it can be relocated.");
        bool same_home = false;
        std::size_t roots = 0;
        for (std::size_t i = 0; i < arguments.size(); i += 2) {
            if (arguments[i] == "--root") ++roots;
            if (arguments[i] != "--home") continue;
            require(!same_home && arguments[i+1] == request.home.string(), "client-config-conflict",
                "A Homebrew Shin connection refers to a different data directory.");
            same_home = true;
        }
        require(roots <= kMcpCatalogRootLimit, "client-config-limit",
            "Review the project list before relocating this Homebrew Shin connection.");
        require(same_home, "client-config-conflict", "A Homebrew Shin connection has no verified data directory.");
        const auto updated = client_config::rebind_command(source, client, request.prefix / "bin/shin-mcp");
        const auto index = std::to_string(planned.size());
        require(write_private_archive(stage / ("client-" + index + ".before"), source) &&
                write_private_archive(stage / ("client-" + index + ".after"), updated),
            "client-config-changed", "Could not stage the MCP command update.");
        planned.push_back({{"path", config.string()}, {"parent", directory_identity(config.parent_path())}, {"client", client},
            {"brew_command", path.string()}, {"native_command", (request.prefix / "bin/shin-mcp").string()},
            {"before", digest(source)}, {"after", digest(updated)}});
    }
    return planned;
}

void switch_clients(const Json& clients, const fs::path& stage, bool rollback) {
    for (std::size_t i = 0; i < clients.size(); ++i) {
        const auto& row = clients.at(i);
        const fs::path path(row.at("path").get<std::string>());
        const auto current = read_user_config(path, kMaximumStateBytes);
        const auto before = rollback ? "after" : "before";
        const auto after = rollback ? "before" : "after";
        const auto observed = digest(current);
        if (row.at(after) == observed) continue;
        if (rollback && row.at(before) != observed) {
            // Keep concurrent edits to other settings. Only undo a command
            // that still selects the exact native executable we installed.
            const auto client = row.at("client").get<std::string>();
            const auto server = client_config::read_server(current, client);
            const auto value = server.is_object() ? server.value("command", Json()) : Json();
            const auto command = client == "opencode" && value.is_array() && !value.empty() ? value.at(0) : value;
            if (command == row.at("native_command")) {
                const auto restored = client_config::rebind_command(current, client, fs::path(row.at("brew_command").get<std::string>()));
                replace_user_config(path, current, restored, row.at("parent").get<std::string>());
            }
            continue;
        }
        require(row.at(before) == observed, "client-config-changed", "Agent settings changed during the migration. Review the saved outcome.");
        const auto replacement = read_text(stage / ("client-" + std::to_string(i) + "." + after), kMaximumStateBytes, true);
        require(row.at(after) == digest(replacement), "client-config-changed", "The staged agent settings changed.");
        replace_user_config(path, current, replacement, row.at("parent").get<std::string>());
    }
}

Json native(const fs::path& cli, const std::vector<std::string>& args, int timeout) {
    auto result = run(cli, args, timeout);
    if (!result.value("ok", false)) {
        const auto error = result.value("error", Json::object());
        throw Error(error.value("code", "homebrew-transition-native-failed"),
            error.value("message", "The native installer could not complete the migration."));
    }
    return result;
}
fs::path verified_stage(const Transfer& request, const Json& state) {
    const fs::path stage(state.at("stage").get<std::string>());
    require(stage.parent_path() == request.home / "homebrew-transition" && stage.filename().string().starts_with("staging.") &&
        state.at("stage_identity") == directory_identity(stage, true), "homebrew-transition-stage-changed",
        "The saved migration files changed. Review the installation before retrying.");
    return stage;
}
void cleanup_stage(const Transfer& request, const Json& state) {
    try { if (state.contains("stage")) fs::remove_all(verified_stage(request, state)); }
    catch (const std::exception&) { /* Cleanup cannot change a confirmed migration outcome. */ }
}
void restore_brew(const Transfer& request, const Brew& brew, Json& state, StateStore& journal) {
    brew.require_current();
    if (state.value("config_switch_started", false))
        switch_clients(state.at("clients"), verified_stage(request, state), true);
    if (present(request.home / "installation")) {
        if (present(request.prefix / ".shin-installation.json")) {
            const auto cli = request.prefix / "bin/shin-ce";
            const auto current = run(cli, {"installation", "--prefix", request.prefix.string()}, 30);
            if (current.value("ok", false) && current.value("phase", "") == "installed")
                (void)native(cli, {"uninstall", "--prefix", request.prefix.string()}, 90);
        }
        const auto lock = lock_local_service_control(request.home);
        wait_stopped(request.home);
        release_homebrew_installation(request.prefix, request.home);
    }
    const auto& previous = state.at("previous_service");
    if (running(request.home)) {
        require(verified_local_service_peer(request.home).executable == brew.cli, "installation-service-conflict",
            "A different service is using the migration data directory.");
    } else {
        if (previous.at("registered") == true) (void)brew.call({"services", "start", formula});
        else if (previous.at("loaded") == true) (void)brew.call({"services", "run", formula});
        else if (previous.at("running") == true)
            (void)native(brew.cli, {"service-start", "--home", request.home.string()}, 150);
    }
    state["phase"] = "restored";
    journal.save(state);
    cleanup_stage(request, state);
}
}

Json run_homebrew_transition(int argc, char** argv, const fs::path& user, char** environment) {
 @autoreleasepool {
    const auto request = options(argc, argv, user);
    const Brew brew(user);
    if (!present(request.home)) ensure_private_directory(request.home);
    const auto home_identity = directory_identity(request.home, true);
    const auto directory = request.home / "homebrew-transition";
    ensure_private_directory(directory);
    StateStore journal(directory, true);
    journal.recover_pending();
    auto state = journal.load().value_or(Json::object());
    const auto phase = state.value("phase", "");
    const bool resume = phase == "transferring" || phase == "rolling-back" || phase == "recovery-required";
    if (resume || phase == "complete") {
        require(state.value("schema_version", "") == schema && state.at("source") == brew.keg.string() &&
            state.at("source_runtime") == brew.runtime &&
            state.at("home_identity") == home_identity && state.at("prefix") == request.prefix.string() &&
            state.at("bin_dir") == request.bin.string(), "homebrew-transition-source-changed",
            "Resume with the original Homebrew package and native destination.");
    } else {
        require(!present(request.home / "installation") && !present(request.prefix),
            "installation-home-conflict", "A native installation already owns this location.");
        if (phase == "preparing" || phase == "restored" || phase == "failed") cleanup_stage(request, state);
        state = {{"schema_version", schema}, {"phase", "preparing"}, {"ok", false}, {"source", brew.keg.string()},
            {"source_runtime", brew.runtime},
            {"home_identity", home_identity}, {"prefix", request.prefix.string()}, {"bin_dir", request.bin.string()},
            {"from_version", SHIN_OBSERVER_VERSION}, {"registry", registry_identity(request.home)},
            {"previous_service", brew.service(request.home)}, {"remove_package", request.remove_package}};
        journal.save(state);
    }
    RelaunchMonitor monitor{phase == "complete" ? request.prefix : brew.keg};
    const UpdateProgressViewer viewer(brew.keg, SHIN_OBSERVER_VERSION, request.language, request.parent != 0);
    const auto progress = viewer.sink();
    if (request.parent) {
        std::cout << Json{{"accepted", true}, {"pid", ::getpid()}}.dump() << std::endl;
        report_update(progress, {ReleaseUpdateStep::waiting_for_monitor});
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (::kill(request.parent, 0) == 0 && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        require(::kill(request.parent, 0) != 0, "update-monitor-open", "Close Monitor before switching the installation.");
        (void)std::freopen("/dev/null", "w", stdout);
        monitor.active = true;
    }
    bool cutting_over = resume;
    try {
        if (phase == "complete") return state;
        if (phase == "rolling-back" || phase == "recovery-required") {
            restore_brew(request, brew, state, journal);
            return state;
        }
        fs::path stage, candidate;
        if (resume) {
            stage = verified_stage(request, state);
            candidate = state.at("candidate").get<std::string>();
            require(state.at("candidate_manifest") == digest(read_text(candidate / "shin-kit.json", kMaximumStateBytes, false)),
                "homebrew-transition-stage-changed", "The saved native kit changed during migration.");
        } else {
            auto folder = (directory / "staging.XXXXXXXX").string();
            require(::mkdtemp(folder.data()), "update-download-failed", "Cannot create a private migration directory.");
            stage = fs::canonical(folder);
            state["stage"] = stage.string();
            state["stage_identity"] = directory_identity(stage, true);
            journal.save(state);
            candidate = request.kit;
            if (candidate.empty()) {
                const auto selected = select_homebrew_transition_release(parse_release_feed(fetch(
                    "https://api.github.com/repos/toseek-samurai/shin-context-engine/releases?per_page=30", kMaximumReleaseFeedBytes)),
                    SHIN_OBSERVER_VERSION);
                require(selected.value("available", false), "homebrew-transition-release-unavailable",
                    "A native kit for this Shin version or a newer compatible release is not yet available.");
                candidate = download_release_kit(selected, stage, progress);
            }
        }
        const auto target = verify_local_kit(candidate);
        const auto version = target.at("version").get<std::string>();
        require(version == SHIN_OBSERVER_VERSION || release_is_newer(version, SHIN_OBSERVER_VERSION),
            "homebrew-transition-release-unavailable", "Choose a native kit at least as recent as the installed Homebrew version.");
        if (!resume) {
            state["candidate"] = candidate.string();
            state["candidate_manifest"] = digest(read_text(candidate / "shin-kit.json", kMaximumStateBytes, false));
            state["version"] = version;
            state["clients"] = plan_clients(request, brew, stage, environment);
            state["projects"] = registered_local_projects(request.home).size();
            state["phase"] = "transferring";
            journal.save(state);
            cutting_over = true;
        }
        require(state.at("registry") == registry_identity(request.home), "homebrew-transition-registry-changed",
            "Project enrollment changed during preparation. Review the migration again.");
        brew.require_current();
        const auto native_cli = request.prefix / "bin/shin-ce";
        report_update(progress, {ReleaseUpdateStep::stopping_service});
        {
            const auto lock = lock_local_service_control(request.home);
            if (!present(request.home / "installation")) {
                const auto observed = brew.service(request.home);
                brew.require_current();
                if (observed.at("registered") == true || observed.at("loaded") == true)
                    (void)brew.call({"services", "stop", formula});
                else if (observed.at("running") == true) {
                    LocalProjectRequest stop; stop.home = request.home; stop.command = "service-stop";
                    (void)request_local_service(stop);
                }
                wait_stopped(request.home);
            }
            claim_homebrew_installation(request.prefix, request.bin, request.home, user, home_identity);
        }
        report_update(progress, {ReleaseUpdateStep::installing});
        (void)native(candidate / "bin/shin-ce", {"install", "--prefix", request.prefix.string(), "--home",
            request.home.string(), "--bin-dir", request.bin.string()}, 120);
        const auto installed = inspect_local_installation(request.prefix, user).status;
        require(installed.at("version") == version && installed.at("integrity_verified") == true,
            "homebrew-transition-native-failed", "Could not verify the native installation.");
        const auto& previous = state.at("previous_service");
        if (previous.at("registered") == true) {
            report_update(progress, {ReleaseUpdateStep::starting_service});
            (void)native(native_cli, {"service-install", "--home", request.home.string()}, 90);
        }
        if (previous.at("running") == true || previous.at("registered") == true || previous.at("loaded") == true) {
            report_update(progress, {ReleaseUpdateStep::checking_projects});
            (void)native(native_cli, {"service-start", "--home", request.home.string()}, 150);
            require(verified_local_service_peer(request.home).executable == native_cli, "installation-service-conflict",
                "The new service could not confirm ownership of the data directory.");
        }
        require(state.at("registry") == registry_identity(request.home), "homebrew-transition-registry-changed",
            "The native service did not confirm the original project registry.");
        report_update(progress, {ReleaseUpdateStep::confirming});
        state["config_switch_started"] = true;
        journal.save(state);
        switch_clients(state.at("clients"), stage, false);
        state["ok"] = true;
        state["phase"] = "complete";
        state["mcp_connections"] = state.at("clients").size();
        state["brew_removed"] = false;
        journal.save(state);
        cutting_over = false;
        monitor.prefix = request.prefix;
        state["agent_skills"] = refresh_managed_agent_skills(native_cli, user, environment, version);
        if (state.at("remove_package") == true) {
            try {
                brew.require_current();
                (void)brew.call({"uninstall", "--formula", formula});
                state["brew_removed"] = !present(brew.opt);
            } catch (const Error& error) { state["brew_removal_error"] = error_json(error); }
            journal.save(state);
        }
        cleanup_stage(request, state);
        report_update(progress, {ReleaseUpdateStep::completed});
        return state;
    } catch (const std::exception& failure) {
        const auto* error = dynamic_cast<const Error*>(&failure);
        state["ok"] = false;
        state["error"] = error ? error_json(*error) :
            error_json(Error("homebrew-transition-failed", "Could not confirm the native migration."));
        state["phase"] = cutting_over ? "rolling-back" : "failed";
        journal.save(state);
        if (cutting_over) {
            try { restore_brew(request, brew, state, journal); }
            catch (const Error& rollback) {
                state["phase"] = "recovery-required";
                state["recovery_error"] = error_json(rollback);
                journal.save(state);
            }
        } else cleanup_stage(request, state);
        report_update(progress, {ReleaseUpdateStep::failed});
        return state;
    }
 }
}
} // namespace shin::observer
