#include "local_uninstall.h"
#include "client_config.h"
#include "shin/observer/local_client_setup.h"
#include "shin/observer/local_registry.h"
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <stdio.h>
#endif

namespace shin::observer {
namespace {
bool present(const fs::path& path) { return fs::exists(fs::symlink_status(path)); }
bool inside(const fs::path& path, const fs::path& parent) {
    const auto relative = path.lexically_relative(parent);
    return !relative.empty() && *relative.begin() != "..";
}
fs::path staged_data_path(const fs::path& home, const std::string& identity) {
    return home.parent_path() / (".shin-uninstall-" + digest(identity).substr(0, 24));
}
bool owned_client(const Json& server, const std::string& client, const fs::path& adapter, const fs::path& home) {
    if (!server.is_object() || server.contains("url")) return false;
    auto command = server.value("command", Json());
    auto args = server.value("args", Json::array());
    if (client == "opencode") {
        if (server.value("type", "") != "local" || !command.is_array() || command.empty()) return false;
        args = command;
        command = args.front();
        args.erase(args.begin());
    }
    if (!command.is_string()) return false;
    const fs::path path(command.get<std::string>());
    std::error_code error;
    if (!path.is_absolute() || fs::canonical(path, error) != adapter || error) return false;
    if (!args.is_array() || args.size() % 2) throw Error("client-config-invalid", "Review the arguments of this installation's Shin entry.");
    bool matches_home = false;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (!args[i].is_string() || !args[i + 1].is_string())
            throw Error("client-config-invalid", "Review the arguments of this installation's Shin entry.");
        if (args[i] == "--home") {
            if (matches_home || fs::path(args[i + 1].get<std::string>()).lexically_normal() != home)
                throw Error("client-config-conflict", "This Shin entry selects a different data folder.");
            matches_home = true;
        }
    }
    if (!matches_home) throw Error("client-config-conflict", "This Shin entry has no verified data folder.");
    return true;
}
void verify_tree(const fs::path& root, const std::string& identity) {
    if (directory_identity(root, true) != identity)
        throw Error("installation-ownership-changed", "The data folder changed during removal.");
    struct stat base{};
    if (::lstat(root.c_str(), &base) != 0 || !S_ISDIR(base.st_mode) || base.st_uid != ::geteuid())
        throw Error("installation-data-unsafe", "The data folder could not be verified.");
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        struct stat info{};
        if (::lstat(entry.path().c_str(), &info) != 0 || info.st_dev != base.st_dev || info.st_uid != base.st_uid)
            throw Error("installation-data-unsafe", "The data folder contains a mounted or foreign-owned item. It was preserved.");
    }
    if (directory_identity(root, true) != identity)
        throw Error("installation-ownership-changed", "The data folder changed during removal.");
}
}

ClientRemovalReview review_client_removal(const fs::path& user, const Json& receipt, char** environment) {
    const fs::path home(receipt.at("home").get<std::string>());
    const auto adapter = fs::path(receipt.at("prefix").get<std::string>()) / "bin/shin-mcp";
    ClientRemovalReview review;
    for (const auto& target : local_client_transfer_targets(user, home, environment)) {
        const fs::path path(target.value("config", ""));
        const auto client = target.at("client").get<std::string>();
        const auto label = target.value("label", client);
        if (path.empty() || !target.value("config_exists", false)) continue;
        try {
            const auto before = read_user_config(path, kMaximumStateBytes);
            if (!owned_client(client_config::read_server(before, client), client, adapter, home)) continue;
            // The complete data folder is already in the reviewed removal.
            if (inside(path, home)) continue;
            const auto after = client_config::remove_server(before, client);
            review.edits.push_back({{"path", path.string()}, {"client", client}, {"label", label},
                {"parent", directory_identity(path.parent_path())}, {"before", digest(before)}, {"after", digest(after)}});
        } catch (const Error& error) {
            review.manual.push_back({{"path", path.string()}, {"label", label}, {"reason", error.code}});
        }
    }
    return review;
}

void remove_reviewed_clients(const Json& edits) {
    for (const auto& row : edits) {
        const fs::path path(row.at("path").get<std::string>());
        const auto before = read_user_config(path, kMaximumStateBytes);
        if (row.at("before") != digest(before))
            throw Error("uninstall-review-changed", "Agent settings changed. Review the removal again.");
        const auto after = client_config::remove_server(before, row.at("client").get<std::string>());
        if (row.at("after") != digest(after))
            throw Error("uninstall-review-changed", "Agent settings no longer match the reviewed removal.");
        replace_user_config(path, before, after, row.at("parent").get<std::string>());
    }
}

void verify_removable_data(const Json& receipt, bool inspect_contents) {
    const fs::path home(receipt.at("home").get<std::string>());
    const auto claim = StateStore(home / "installation", false).load();
    if (!claim || *claim != Json{{"schema_version", "shin.local-install-home.v1"}, {"prefix", receipt.at("prefix")},
                                  {"control_identity", receipt.at("control_identity")}})
        throw Error("installation-home-conflict", "The data folder does not belong to this installation.");
    if (present(home / "registry")) for (const auto& project : registered_local_projects(home)) {
        if (inside(project.root, home) || inside(home, project.root))
            throw Error("installation-data-unsafe", "The data folder overlaps a registered project. It was preserved.");
    }
    if (inspect_contents) verify_tree(home, receipt.at("home_identity").get<std::string>());
}

fs::path reviewed_removal_data_path(const Json& receipt, const Json& state) {
    const fs::path home(receipt.at("home").get<std::string>());
    if (!state.value("retiring_data", false)) return home;
    if (state.value("data_removed", false)) return {};
    const auto identity = receipt.at("home_identity").get<std::string>();
    const auto stage = staged_data_path(home, identity);
    const auto path = present(stage) ? stage : state.value("data_staged", false) ? fs::path{} : home;
    if (!path.empty() && directory_identity(path, true) != identity)
        throw Error("installation-ownership-changed", "The data folder changed during removal.");
    return path;
}

void remove_owned_installation_data(const Json& receipt, StateStore& owner, Json& state) {
    if (state.value("data_removed", false)) return;
    const fs::path home(receipt.at("home").get<std::string>());
    const auto identity = receipt.at("home_identity").get<std::string>();
    const auto stage = staged_data_path(home, identity);
    if (!state.value("data_staged", false)) {
        if (!present(stage)) {
            if (directory_identity(home, true) != identity)
                throw Error("installation-ownership-changed", "The data folder changed during removal.");
#ifdef __APPLE__
            if (::renamex_np(home.c_str(), stage.c_str(), RENAME_EXCL) != 0)
                throw Error("installation-data-remove-failed", "Could not set aside the verified data folder.");
#else
            throw Error("installation-platform-unsupported", "Native kit removal is available on macOS.");
#endif
            sync_directory(home.parent_path());
        }
        if (directory_identity(stage, true) != identity)
            throw Error("installation-ownership-changed", "The staged data folder does not belong to the installation.");
        state["data_staged"] = true;
        owner.save(state);
    }
    if (present(stage)) {
        verify_tree(stage, identity);
        fs::remove_all(stage);
        sync_directory(home.parent_path());
    }
    state["data_removed"] = true;
    owner.save(state);
}
}
