#include "shin/observer/io.h"
#include "shin/observer/local_project.h"
#include "shin/observer/local_registry.h"

#include "../src/local_refresh_pool.h"
#include "../src/local_wait_events.h"
#include "../src/local_refresh_dispatch.h"

#include <map>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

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
    using namespace std::chrono_literals;
    const auto start = Clock::now();
    AdmissionIntervals waits;
    waits.enter(AdmissionIntervals::qualification, start);
    waits.enter(AdmissionIntervals::qualification, start + 5ms);
    waits.enter(AdmissionIntervals::publication, start + 7ms);
    check(waits.elapsed(start + 9ms) == Json{{"qualification", 7.0}, {"publication", 2.0}},
          "diagnostic snapshots must include a wait still in progress");
    waits.enter(AdmissionIntervals::reader, start + 10ms);
    waits.enter(AdmissionIntervals::project, start + 11ms);
    waits.enter(AdmissionIntervals::none, start + 13ms);
    waits.enter(AdmissionIntervals::publication, start + 30ms);
    const Json expected{{"qualification",7},{"publication",4},{"reader",1},{"project",2}};
    check(waits.finish(start + 31ms) == expected && waits.finish(start + 33ms) == expected,
          "overlapping admission intervals or execution time counted as queueing");
    auto maximum = Json::object();
    for (auto key : AdmissionIntervals::names) maximum[key] = 59999.999;
    for (auto key : AdmissionIntervals::reader_names) maximum[key] = 999.999;
    const auto events = wait_events(maximum);
    check(events.size() == maximum.size() && events.dump().size() <= 256 && events.at("inventory") == 999.999,
          "bounded event timings could drop an entire history record");
    check(permits_waiting_preload(ReaderRetry::automatic, PreloadSlot::absent, true),
          "a same-size edit lost early preparation after reader retirement");
    for (auto retry : {ReaderRetry::none, ReaderRetry::ordinary, ReaderRetry::automatic}) {
        check(!permits_waiting_preload(retry, PreloadSlot::absent, false), "preload displaced another project");
        check(permits_waiting_preload(retry, PreloadSlot::occupied, false), "parked reader could not donate its own slot");
        check(permits_waiting_preload(retry, PreloadSlot::released, true) &&
              !permits_waiting_preload(retry, PreloadSlot::released, false),
              "a late waiter lost a free replacement slot or displaced another project");
        if (retry != ReaderRetry::automatic)
            check(!permits_waiting_preload(retry, PreloadSlot::absent, true), "unrelated waiter started a speculative reader");
    }
    SelectionDemand demand;
    check(!demand.permits_preload(start, false, false), "an idle reader requested early preparation");
    demand.served(start);
    check(demand.permits_preload(start + 29s, false, false) &&
          !demand.permits_preload(start + 30s, false, false), "completed read demand did not expire");
    check(!demand.permits_preload(start + 1s, true, false) &&
          !demand.permits_preload(start + 1s, false, true), "optional reader competed with foreground work");
    demand.served(start + 25s);
    check(demand.permits_preload(start + 31s, false, false) &&
          !SelectionDemand{}.permits_preload(start + 31s, false, false),
          "a fresh read failed to renew demand or shared it with another reader");
    RefreshPressure pressure;
    pressure.observe({400, 100}, start);
    check(!pressure.cpu(start), "a single cumulative reading claimed CPU pressure");
    pressure.observe({485, 115}, start + 1s);
    check(pressure.reason(start + 1s) == "cpu-load", "saturation did not throttle spare work");
    check(pressure.preload_reason(start + 1s, false) == "cpu-load",
          "a quiet dispatch ignored a later CPU spike");
    SelectionDemand recent;
    recent.served(start);
    const auto deferred = DeferredPreload::after_pressure(recent, start + 1s);
    check(deferred && deferred->due == start + 2s &&
          !deferred->available(start + 1999ms, PreloadSlot::released, true) &&
          !deferred->available(start + 2s, PreloadSlot::absent, true) &&
          !deferred->available(start + 2s, PreloadSlot::occupied, true) &&
          !deferred->available(start + 2s, PreloadSlot::released, false),
          "a delayed preload fired early, lost its slot or displaced a reader");
    check(!DeferredPreload::after_pressure({}, start) &&
          !DeferredPreload::after_pressure(deferred->demand, start + 29s) &&
          !deferred->available(start + 30s, PreloadSlot::released, true),
          "a pressure check created demand or extended its original expiry");
    pressure.observe({495, 205}, start + 2s);
    check(pressure.reason(start + 2s).empty(), "load throttle did not clear");
    check(pressure.preload_reason(start + 2s, true).empty(),
          "dispatch pressure outlived a fresh recovery sample");
    check(deferred->available(start + 2s, PreloadSlot::released, true) &&
          deferred->demand.permits_preload(start + 2s, !pressure.preload_reason(start + 2s, true).empty(), false),
          "a fresh recovery sample could not reuse the released slot");
    check(deferred->trigger("source-cache-transfer") == "pressure-cleared",
          "a transfer recovery was counted as a late start");
    for (auto stage : {"qualification", "qualification-cache", "qualification-generation", "qualification-doctor"}) {
        check(DeferredPreload::in_window(stage) && deferred->trigger(stage) == "qualification-retry",
              "the same publication lost a pending retry on its final checks");
        const auto drained = DeferredPreload::after_selection(recent, start + 2s, stage);
        check(drained && drained->trigger(stage) == "recent-read" &&
              drained->available(start + 2s, PreloadSlot::released, true) &&
              !drained->available(start + 2s, PreloadSlot::occupied, true) &&
              !drained->available(start + 2s, PreloadSlot::released, false) &&
              !drained->available(start + 30s, PreloadSlot::released, true) &&
              !DeferredPreload::after_selection({}, start + 2s, stage),
              "selection completion reserved a slot, created demand or renewed its expiry");
    }
    for (auto stage : {"observation", "candidate-build", "publication", "source-cache", "final-verification"}) {
        check(!DeferredPreload::in_window(stage) && !DeferredPreload::after_selection(recent, start + 2s, stage),
              "a deferred reader crossed its publication window");
    }
    pressure.storage(51, start + 2s);
    check(pressure.reason(start + 4s) == "storage-latency" && pressure.reason(start + 7s).empty(),
          "slow required write did not yield temporarily");
    pressure.observe({100, 100}, start + 3s);
    check(!pressure.cpu(start + 3s), "CPU counter reset produced a synthetic load");
    check(pressure.preload_reason(start + 3s, false) == "storage-latency" &&
          pressure.preload_reason(start + 7s, true) == "unknown-load",
          "an absent CPU reading waived pressure or established recovery");
    pressure.observe({200, 100}, start + 4s);
    check(!pressure.cpu(start + 7s), "old CPU pressure delayed a later sweep");
    // A long first observation may be the only job until publication.
    // Model irregular coordinator wakeups without waiting on the host CPU.
    RefreshPressure active;
    unsigned reads = 0;
    const auto busy = [&]() -> std::optional<RefreshPressure::Cpu> {
        ++reads;
        return RefreshPressure::Cpu{95ULL * reads, 5ULL * reads};
    };
    active.sample_if_due(start, busy);
    active.sample_if_due(start + 249ms, busy);
    check(reads == 1 && !active.cpu(start + 249ms), "a baseline supplied CPU pressure");
    for (auto time = start + 250ms; time < start + 10s; time += 500ms)
        active.sample_if_due(time, busy);
    active.sample_if_due(start + 10s, busy);
    check(reads == 11 && active.reason(start + 10s) == "cpu-load",
          "a long observation lost its dispatch signal or polled too often");
    active.sample_if_due(start + 20s, busy);
    check(!active.cpu(start + 20s), "a stale baseline delayed work after an idle gap");
    active.sample_if_due(start + 20250ms, busy);
    check(active.reason(start + 20250ms) == "cpu-load", "second pressure sample was delayed");
    active.sample_if_due(start + 22s, [] { return std::optional<RefreshPressure::Cpu>{}; });
    check(!active.cpu(start + 24s), "failed CPU read renewed a stale pressure signal");
    const RefreshIntent periodic{RefreshCause::periodic, false, start};
    check(periodic.periodic() && !periodic.overdue(start + 4999ms) && periodic.overdue(start + 5s),
          "timer catch-up must be bounded");
    check(!RefreshIntent{RefreshCause::periodic, true}.periodic(), "reader demand treated as idle work");
    check(periodic.can_yield_to_reader(start + 4999ms) && !periodic.can_yield_to_reader(start + 5s) &&
          !RefreshIntent{RefreshCause::periodic, true, start}.can_yield_to_reader(start) &&
          !RefreshIntent{RefreshCause::periodic}.can_yield_to_reader(start),
          "reader warmup reset the original timer or deferred demand");
    for (auto cause : {RefreshCause::enrollment, RefreshCause::initial, RefreshCause::change,
                       RefreshCause::publication, RefreshCause::retry})
        check(!RefreshIntent{cause, false, start}.can_yield_to_reader(start),
              "reader warmup suppressed a required check");
    // A spare publication repeatedly moves the cursor beyond this timer.
    // Every rotation must still choose the same oldest eligible primary job.
    std::vector<RefreshIntent> due{periodic, {RefreshCause::publication, false, start + 1s},
        {RefreshCause::change, false, start + 3s}, {RefreshCause::periodic, false, start + 2s}};
    const auto pick = [&](Clock::time_point now) {
        return *std::min_element(due.begin(), due.end(),
            [now](const auto& a, const auto& b) { return a.precedes(b, now); });
    };
    for (std::size_t i = 0; i < due.size(); ++i) {
        check(!pick(start + 4999ms).periodic(), "early timer overtook a change");
        check(pick(start + 5s).queued == start && pick(start + 10s).queued == start,
              "a spare turn lost an overdue timer");
        std::rotate(due.begin(), due.begin() + 1, due.end());
    }
    pressure.storage(90, start + 10s);
    pressure.storage(80, start + 9s);
    check(pressure.reason(start + 14s) == "storage-latency" && pressure.reason(start + 15s).empty(),
          "a delayed turn shortened or renewed another write's pressure window");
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
    std::function<bool(const fs::path&)> warming;
    std::function<bool(const fs::path&)> selecting;
    unsigned interruptions = 0;
    bool occupied = false, capacity_checked = false;
    bool reader_warming(const fs::path& root) const override { return warming && warming(root); }
    bool selection_waiting(const fs::path& root) const override { return selecting && selecting(root); }
    bool primary_idle() const override { return !active.contains(held); }
    bool available(const RefreshIntent& intent) override {
        urgent = intent.interactive;
        if (occupied) {
            capacity_checked = true;
            return false;
        }
        if (active.contains(held) && intent.periodic()) return false;
        if (intent.interactive && refuse_reader) return false;
        return active.size() < 2;
    }

    bool begin_refresh(const LocalProjectRequest& request, const RefreshIntent& intent) override {
        if (intent.cause == RefreshCause::initial) {
            if (!deferred) {
                deferred = intent;
                return false; // Capacity was lost while persisting "checking".
            }
            resumed_once = intent.queued == deferred->queued && intent.write_completed == deferred->write_completed &&
                intent.write_completed != Clock::time_point{} && intent.storage_ms == deferred->storage_ms;
        }
        if (active.size() >= 2 || !active.emplace(request.root, request.maintenance_workspace_identity).second)
            invalid = true;
        if (starts.size() == 1) second_urgent = urgent;
        if (intent.interactive) readers.push_back(request.root);
        starts.push_back(request.root);
        return true;
    }

    std::optional<Json> collect_refresh(const fs::path& root) override {
        if (root == held) return {};
        const auto workspace_id = active.at(root);
        active.erase(root);
        if (interruptions) {
            --interruptions;
            throw Error("file-changed-during-verification", "interrupted observation");
        }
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
    std::optional<RefreshIntent> deferred;
    bool resumed_once = false, refuse_reader = false;
    bool urgent = false, second_urgent = false, invalid = false, cancelled = false;
    std::map<fs::path, std::string> active;
    std::vector<fs::path> starts, readers;
};

void selection_after_interruption(const LocalProjectRequest& project) {
    using namespace std::chrono_literals;
    enum class Demand { retained, cancelled, lost_capacity, waiting };
    for (const auto scenario : {Demand::retained, Demand::cancelled, Demand::lost_capacity, Demand::waiting}) {
        ControlledDispatch pool;
        pool.interruptions = 2;
        bool live = scenario != Demand::retained;
        bool finished = false, healthy = false;
        unsigned races = 0, probes = 0;
        Clock::time_point reported{}, early{};
        pool.selecting = [&](const fs::path& root) {
            check(root == project.root && races == 1, "another interruption renewed the reader retry");
            ++probes;
            return live;
        };
        const auto admit = [&](const auto&) {
            return Json{{"refresh_authority", "private-bootstrap"},
                        {"workspace_identity", project.maintenance_workspace_identity}};
        };
        const auto report = [&](const auto&, const Json& state) {
            if (state.at("phase") == "checking") return;
            check(state.at("phase") == "coalescing" && state.at("retry_after_ms") == 1000 &&
                  state.at("publications") == 0 && state.at("failures") == 0,
                  "interruption changed normal backoff or publication state");
            ++races;
            healthy = state.at("change_monitor_healthy").get<bool>();
            pool.occupied = scenario == Demand::lost_capacity && healthy;
            reported = Clock::now();
        };
        // Keep a demand hint even after cancellation. Inspect the scheduled
        // deadline, not how quickly a loaded host resumes a sleeping thread.
        const auto demand = [&] { return std::vector{project.root}; };
        const auto wait = [&](Clock::time_point deadline) {
            if (!races || !pool.active.empty()) return;
            if (pool.occupied && pool.capacity_checked) {
                pool.occupied = live = false; // Cancel before a slot becomes available.
                return;
            }
            if (races == 1 && healthy && live) {
                check(deadline <= reported + 100ms, "live selection kept the idle retry timer");
                early = deadline;
                if (scenario == Demand::cancelled) live = false;
                std::this_thread::sleep_until(deadline);
                return;
            }
            if (!live && early != Clock::time_point{})
                check(deadline == early + 900ms, "cancelled selection left an early scan armed");
            finished = true;
        };
        const auto stop = Clock::now() + 4s;
        run_local_watch_loop(project, {project.root}, 3, [&] { return finished || Clock::now() >= stop; },
                             {}, {}, report, admit, demand, nullptr, wait, &pool);
        const auto expected = healthy && scenario == Demand::waiting ? 2u : 1u;
        check(finished && !pool.invalid && pool.starts.size() == expected && races == expected &&
              (!healthy || probes > 0), "interrupted reader retry was lost, repeated or granted to stale demand");
        check(!healthy || scenario != Demand::lost_capacity || pool.capacity_checked,
              "early retry bypassed worker capacity");
    }
}

void check_reader_turn(const LocalProjectRequest& project) {
    ControlledDispatch pool;
    bool waiting = false, ready = false;
    pool.warming = [&](const auto& root) {
        check(root == project.root && pool.starts.size() == 1, "unexpected timer during warmup");
        waiting = true;
        return !ready;
    };
    const auto admit = [&](const auto&) {
        return Json{{"refresh_authority", "private-bootstrap"},
                    {"workspace_identity", project.maintenance_workspace_identity}};
    };
    const auto stop = Clock::now() + std::chrono::seconds(5);
    const auto result = run_local_watch_loop(project, {project.root}, 2, [&] { return Clock::now() >= stop; },
        {}, {}, {}, admit, {}, nullptr, [&](auto deadline) {
            if (waiting && !ready) {
                check(pool.starts.size() == 1 && pool.active.empty(), "periodic scan ran during warmup");
                ready = true; // Simulate the reader's ready frame waking this wait.
            } else if (pool.active.empty() && !pool.starts.empty()) {
                std::this_thread::sleep_until(deadline);
            }
        }, &pool);
    check(ready && pool.starts.size() == 2 && result.at("watch").at("ticks") == 2,
          "deferred timer was skipped or repeated");
}

void stalled_primary_and_waiting_readers(const std::vector<LocalProjectRequest>& projects) {
    using namespace std::chrono_literals;
    ControlledDispatch pool;
    std::vector<fs::path> roots;
    for (const auto& project : projects) roots.push_back(project.root);
    pool.held = roots[0];
    const auto admit = [&](const auto& request) {
        const auto workspace = request.home / "projects" / digest(request.root.string());
        return Json{{"refresh_authority", "private-bootstrap"},
                    {"workspace_identity", directory_identity(workspace, true)}};
    };
    // Hold one primary turn across two cold reader requests. The fourth
    // project has only a timer and must retain its place on the primary.
    bool requesting = false, resumed = false, refused = false;
    auto timers_due = Clock::time_point{};
    const auto stop = Clock::now() + 6s;
    const auto demand = [&] {
        if (!requesting || resumed) return std::vector<fs::path>{};
        if (pool.readers.empty()) return std::vector{roots[1], roots[2]};
        if (pool.readers.size() == 1) {
            pool.refuse_reader = !refused;
            return std::vector{roots[2]};
        }
        check(pool.active.contains(roots[0]) && pool.starts.size() == 6, "lost the held primary");
        pool.held.clear();
        resumed = true;
        return std::vector<fs::path>{};
    };
    LocalProjectRequest input;
    input.home = projects.front().home;
    run_local_watch_loop(input, roots, 0, [&] {
        return pool.starts.size() >= 7 || Clock::now() >= stop;
    }, {}, {}, [&](const auto&, const Json& state) {
        if (!requesting && state.at("phase") == "current")
            timers_due = std::max(timers_due, Clock::now() + std::chrono::milliseconds(state.at("retry_after_ms").get<unsigned>()));
    }, admit, demand, nullptr, [&](auto) {
        if (pool.starts.size() < 4 || pool.active.size() != 1 || resumed) return;
        if (!requesting) {
            // Let all three ordinary reconciliation timers become due.
            std::this_thread::sleep_until(timers_due);
            requesting = true;
        } else if (pool.refuse_reader) {
            check(pool.starts.size() == 5, "reader bypassed a capacity refusal");
            refused = true;
        } else {
            throw std::runtime_error("an ineligible timer blocked a waiting reader on the spare");
        }
    }, &pool);
    check(!pool.invalid && refused && resumed && pool.readers == std::vector{roots[1], roots[2]},
          "reader priority or resource admission changed while the primary was blocked");
    check(pool.starts.size() == 7 && pool.starts.back() == roots[3], "deferred timer lost its primary turn");
}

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
    check_reader_turn(registered.front());
    selection_after_interruption(registered.front());
    stalled_primary_and_waiting_readers(registered);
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
    int pumps = 0, checking = 0;
    const auto finished = [&] { return pumps > 100 || (checked && outcomes.size() == 3); };
    const auto result = run_local_watch_loop(input, {}, 0, finished, [&] { ++pumps; }, hooks,
        [&](const auto& root, const Json& state) {
            if (root == wanted && state.at("phase") == "checking") ++checking;
            if (root == wanted && state.at("phase") == "current" && pool.active.contains(pool.held)) checked = true;
        }, {}, [&] {
            return pool.active.contains(pool.held) ? std::vector{wanted} : std::vector<fs::path>{};
        }, nullptr, [](auto) {}, &pool);
    check(!pool.invalid && pool.starts.size() == 5 && pool.starts.front() == pool.held &&
          pool.starts.at(1) == wanted && pool.second_urgent, "missed interactive priority or double dispatch");
    check(checked && outcomes.at(wanted).empty() && !outcomes.contains(pool.held),
          "held admission blocked or inherited another project's readiness");
    check(pool.resumed_once && checking == 1 && result.at("watch").at("failures") == 0,
          "a deferred check lost its place, repeated a write or became a failure");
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
