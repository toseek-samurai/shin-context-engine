#include "shin/observer/io.h"
#include "shin/observer/local_project.h"
#include "shin/observer/local_registry.h"

#include "../src/local_refresh_pool.h"
#include "../src/local_refresh_dispatch.h"

#include <map>
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shin::observer;
using Clock = std::chrono::steady_clock;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    fs::path root = fs::canonical(fs::temp_directory_path()) /
        ("shin-admission-" + std::to_string(Clock::now().time_since_epoch().count()));
    Fixture() {
        if (fs::exists(root)) throw std::runtime_error("fixture exists");
        ensure_private_directory(root);
    }
    ~Fixture() { std::error_code ignored; fs::remove_all(root, ignored); }
};

void admission_retries_share_the_serial_worker() {
    Fixture fixture;
    const auto home = fixture.root / "home";
    ensure_private_directory(home);
    ensure_private_directory(home / "projects");
    LocalProjectRequest input;
    input.home = home;
    const auto project = [&](const char* name) {
        auto request = input;
        request.root = fixture.root / name;
        fs::create_directory(request.root);
        const auto workspace = home / "projects" / digest(request.root.string());
        ensure_private_directory(workspace);
        request.maintenance_root_identity = directory_identity(request.root);
        request.maintenance_workspace_identity = directory_identity(workspace, true);
        StateStore binding(workspace, true);
        binding.save(Json{{"root", request.root.string()}, {"root_identity", request.maintenance_root_identity},
            {"workspace_identity", request.maintenance_workspace_identity}, {"prepared_snapshot", "preserved"}});
        return request;
    };
    const auto editing = project("editing"), moving = project("moving");
    const auto busy = project("busy"), waiting = project("waiting");
    unsigned scans = 0, first_retry = 0, second_retry = 0, edits = 0, changes = 0;
    unsigned prior_turn = 0, retries = 0;
    bool confirmed = false, premature = false, burst = false;
    LocalEnrollmentHooks enrollment;
    enrollment.read = [&] {
        ++scans;
        return std::vector{busy, waiting, editing, moving};
    };
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    const auto result = watch_local_projects(input, {}, 0, [&] {
        return retries == 2 || Clock::now() >= deadline;
    }, {}, enrollment, {}, [&](const LocalProjectRequest& request) {
        if (request.root == busy.root || request.root == waiting.root) {
            auto& attempts = request.root == busy.root ? first_retry : second_retry;
            if (++attempts > 1) {
                premature |= !confirmed;
                burst |= prior_turn == scans;
                prior_turn = scans;
                ++retries;
            }
            throw Error("writer-busy", "fixture writer is busy");
        }
        const bool stable = request.root == editing.root;
        auto& steps = stable ? edits : changes;
        const auto step = ++steps;
        Json response{{"ok", true}, {"phase", "current"}, {"rebuilt", false},
            {"refresh_authority", "private-bootstrap"}, {"workspace_identity", request.maintenance_workspace_identity}};
        if (step == 1) return response; // Controller admission.
        if (stable && request.maintenance_worktree == "settled") {
            confirmed = true;
            response["rebuilt"] = true;
        } else if (!stable || !confirmed) {
            response["phase"] = "coalescing";
            response["observation"] = {{"worktree_id", stable ? "settled" : std::to_string(step)}};
        }
        return response;
    });
    check(!premature, "a retry jumped ahead of the pending stable observation");
    check(!burst, "one registry scan retried more than one failed enrollment");
    check(first_retry == 2 && second_retry == 2 && confirmed && changes >= 3,
          "continuous edits starved the next failed enrollment or its sibling");
    check(result.at("scheduler").at("max_active_refreshes") == 1, "refresh concurrency changed");
}
void resource_admission() {
    const auto gib = RefreshCapacity::GiB;
    RefreshCapacity info{16 * gib, 6 * gib, 4};
    check(info.refusal(gib, 0).empty(), "a pair fits the shared reservation");
    check(info.refusal(std::nullopt, 0) == "memory-unknown" && info.refusal(0, 0) == "memory-unknown",
          "unknown worker memory admitted a second writer");
    check(info.refusal(gib, 3 * gib) == "memory-budget", "a previous stage peak was ignored");
    check(info.refusal(3 * gib, 0) == "memory-budget", "a large active worker was ignored");
    info.available = 5 * gib;
    check(info.refusal(gib, 0).empty(), "current RSS was charged twice");
    --info.available;
    check(info.refusal(gib, 0) == "memory-headroom", "the system reserve was consumed");
    info = {8 * gib, 7 * gib, 8};
    check(info.refusal(gib, 0) == "memory-budget", "small machines must stay serial");
    info = {48 * gib, 10 * gib, 2};
    check(info.refusal(gib, 0) == "cpu-capacity", "CPU floor ignored");
    info = {48 * gib, 0, 10};
    check(info.refusal(gib, 0) == "memory-unknown", "missing availability must not enable parallel work");
}

class ControlledDispatch final : public LocalRefreshDispatch {
public:
    bool available(bool priority) override {
        urgent = priority;
        return active.size() < 2;
    }

    void begin_refresh(const LocalProjectRequest& request) override {
        if (active.size() >= 2 || !active.emplace(request.root, request.maintenance_workspace_identity).second)
            invalid = true;
        if (starts.size() == 1) second_urgent = urgent;
        starts.push_back(request.root);
    }

    std::optional<Json> collect_refresh(const fs::path& root) override {
        if (root == held) return {};
        const auto workspace_id = active.at(root);
        active.erase(root);
        if (root == failed) throw Error("refresh-worker-disconnected", "fixture worker stopped");
        if (root == detached) {
            const auto directory = home / "projects" / digest(root.string());
            StateStore owner(directory, true);
            set_local_project_lifecycle(directory, *owner.load(), "detaching");
        }
        return Json{{"ok", true}, {"phase", "current"}, {"rebuilt", false},
                    {"refresh_authority", "private-bootstrap"}, {"workspace_identity", workspace_id}};
    }

    void cancel_refresh(const fs::path& root) noexcept override {
        if (active.erase(root) && root == held) cancelled = true;
    }

    fs::path home, held, failed, detached;
    bool urgent = false, second_urgent = false, invalid = false, cancelled = false;
    std::map<fs::path, std::string> active;
    std::vector<fs::path> starts;
};

void concurrent_admissions() {
    Fixture fixture;
    LocalProjectRequest input;
    input.home = fixture.root / "home";
    ensure_private_directory(input.home);
    ensure_private_directory(input.home / "projects");
    std::vector<LocalProjectRequest> registered;
    for (auto name : {"large", "failed", "retiring", "interactive"}) {
        auto& entry = registered.emplace_back(input);
        entry.root = fixture.root / name;
        fs::create_directory(entry.root);
        const auto workspace = entry.home / "projects" / digest(entry.root.string());
        ensure_private_directory(workspace);
        entry.maintenance_root_identity = directory_identity(entry.root);
        entry.maintenance_workspace_identity = directory_identity(workspace, true);
        StateStore owner(workspace, true);
        owner.save(Json{{"root", entry.root.string()}, {"root_identity", entry.maintenance_root_identity},
            {"workspace_identity", entry.maintenance_workspace_identity}, {"prepared_snapshot", "preserved"}});
    }
    ControlledDispatch pool;
    pool.home = input.home;
    pool.held = registered[0].root;
    pool.failed = registered[1].root;
    pool.detached = registered[2].root;
    const auto& wanted = registered[3].root;
    LocalEnrollmentHooks hooks;
    hooks.read = [&] { return registered; };
    std::map<fs::path, std::string> outcomes;
    hooks.report = [&](const auto& request, const auto& error, unsigned) {
        if (!request.root.empty()) outcomes[request.root] = error;
    };
    bool checked = false;
    int pumps = 0;
    const auto finished = [&] { return pumps > 100 || (checked && outcomes.size() == 3); };
    const auto result = run_local_watch_loop(input, {}, 0, finished, [&] { ++pumps; }, hooks,
        [&](const auto& root, const Json& state) {
            if (root == wanted && state.at("phase") == "current" && pool.active.contains(pool.held)) checked = true;
        }, {}, [&] {
            return pool.active.contains(pool.held) ? std::vector{wanted} : std::vector<fs::path>{};
        }, nullptr, [](auto) {}, &pool);
    check(!pool.invalid && pool.starts.size() == 5 && pool.starts.front() == pool.held &&
          pool.starts.at(1) == wanted && pool.second_urgent, "missed interactive priority or double dispatch");
    check(checked && outcomes.at(wanted).empty() && !outcomes.contains(pool.held),
          "held admission blocked or inherited another project's readiness");
    check(outcomes.at(pool.failed) == "refresh-worker-disconnected" && outcomes.at(pool.detached) == "project-detached",
          "worker loss or a changed lifecycle produced a grant");
    check(pool.active.empty() && pool.cancelled && result.at("watch").at("ticks") == 1,
          "shutdown did not drain held admission");
}
} // namespace

int main() {
    try {
        resource_admission();
        concurrent_admissions();
        admission_retries_share_the_serial_worker();
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
