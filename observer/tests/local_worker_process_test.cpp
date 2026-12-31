#include "shin/observer/local_worker_process.h"
#include "shin/observer/local_worker.h"
#include "shin/observer/local_service.h"
#include "shin/observer/local_rpc.h"
#include "../src/local_refresh_deadline.h"
#include "../src/local_refresh_pool.h"
#include "resident_metric.h"
#include <fstream>
#include <iostream>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <thread>
#include <vector>
#ifdef __APPLE__
#include <poll.h>
#include <sys/socket.h>
#endif
#ifdef __linux__
#include <time.h>
#endif
#ifdef _WIN32
#include "../../tests/core/windows_private_acl.h"
#else
#include <unistd.h>
#endif

namespace {
using namespace shin::observer;

void expect(bool value) {
    if (!value) throw std::runtime_error("local suspend observation");
}

void refresh_deadline() {
    using namespace std::chrono;
    const auto start = LocalRefreshDeadline::Clock::time_point{};
    LocalRefreshDeadline observation(start);
    expect(observation.observe("observation", 1000, start + seconds(1)));
    expect(observation.observe("observation-snapshot", 2000, start + seconds(2)));
    expect(observation.observe("observation-inventory", 4000, start + seconds(4)));
    expect(observation.observe("observation-comparison", 58000, start + seconds(58)));
    expect(observation.observe("observation-stability", 60000, start + seconds(60)));
    expect(observation.expired(start + seconds(61)));
    expect(!observation.observe("observation", 61000, start + seconds(61)));
    LocalRefreshDeadline moving(start);
    expect(moving.observe("candidate-build", 59000, start + seconds(59)));
    expect(!moving.expired(start + seconds(61)));
    expect(moving.observe("candidate-build", 118000, start + seconds(118)));
    expect(moving.expired(start + seconds(119))); // same-stage heartbeat cannot extend the stall
    expect(!moving.observe("publication", 119000, start + seconds(119))); // no revival after expiry
    LocalRefreshDeadline bounded(start);
    expect(bounded.observe("candidate-build", 40000, start + seconds(40)));
    expect(bounded.observe("candidate-validation", 80000, start + seconds(80)));
    expect(bounded.observe("publication", 120000, start + seconds(120)));
    expect(bounded.observe("source-cache-transfer", 160000, start + seconds(160)));
    expect(!bounded.expired(start + seconds(179)) && bounded.expired(start + seconds(180)));
    LocalRefreshDeadline invalid(start);
    expect(!invalid.observe("unknown-stage", 59000, start + seconds(59)));
    expect(!invalid.observe("publication", std::numeric_limits<double>::quiet_NaN(), start + seconds(59)));
    expect(!invalid.observe("publication", 180001, start + seconds(59)));
    expect(invalid.expired(start + seconds(60)));
    LocalRefreshDeadline monotonic(start);
    expect(monotonic.observe("candidate-build", 20000, start + seconds(20)));
    expect(!monotonic.observe("publication", 19000, start + seconds(79)));
    expect(monotonic.expired(start + seconds(80)));
}

LocalSuspendObservation scripted(std::vector<std::optional<SleepSample>> samples) {
    auto index = std::make_shared<std::size_t>(0);
    return LocalSuspendObservation([samples = std::move(samples), index]() mutable {
        if (*index >= samples.size()) return std::optional<SleepSample>{};
        return samples[(*index)++];
    });
}

void suspend_observation() {
    const auto native = native_suspend_sample();
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    expect(native.has_value());
    expect(std::isfinite(native->lower_ms) && std::isfinite(native->upper_ms) &&
        native->lower_ms >= 0.0 && native->upper_ms >= native->lower_ms);
#else
    expect(!native.has_value());
#endif

    // Ordinary elapsed time under load advances both clocks together.
    auto normal = scripted({SleepSample{1000, 1002}, SleepSample{1000, 1002}});
    expect(normal.available() && normal.suspended_ms() == 0.0);

    // A discontinuity in the sleep-including clock is observable as a lower bound.
    auto slept = scripted({SleepSample{1000, 1001}, SleepSample{1350, 1352}});
    expect(slept.suspended_ms() >= 349.0);

    // Overlapping wide bounds cannot establish that suspend time increased.
    auto jitter = scripted({SleepSample{100, 200}, SleepSample{150, 250}});
    expect(jitter.suspended_ms() == 0.0);

    // Unsupported baseline leaves the observation inert.
    auto unsupported = scripted({std::nullopt, SleepSample{1000, 1001}});
    expect(!unsupported.available() && unsupported.suspended_ms() == 0.0);

    LocalSuspendObservation unavailable([]() -> std::optional<SleepSample> {
        throw std::runtime_error("unavailable clock");
    });
    expect(!unavailable.available() && unavailable.suspended_ms() == 0.0);

    // Regressive and malformed samples are ignored; a later valid sample works.
    auto regressive = scripted({SleepSample{200, 210}, SleepSample{100, 110},
        SleepSample{std::numeric_limits<double>::quiet_NaN(), 300}, SleepSample{350, 360}});
    expect(regressive.suspended_ms() == 0.0);
    expect(regressive.suspended_ms() == 0.0);
    expect(regressive.suspended_ms() >= 140.0);

    // Missing or invalid follow-up evidence preserves any prior lower bound.
    auto retained = scripted({SleepSample{10, 11}, SleepSample{150, 151}, std::nullopt,
        SleepSample{std::numeric_limits<double>::infinity(), 500}});
    expect(retained.suspended_ms() >= 139.0);
    const double prior = retained.suspended_ms();
    expect(retained.suspended_ms() == prior);
}
}

using namespace shin::observer;
using Clock = LocalWorkerProcess::Clock;
auto deadline(int seconds = 10) { return Clock::now() + std::chrono::seconds(seconds); }
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void resident_frame_checks() {
    const auto encode = [](const Json& rpc, bool reusable) {
        const auto frame = LocalResidentFrame::reply(rpc, reusable, Clock::now());
        check(frame.payload.find('\n') == std::string::npos, "worker emitted an embedded newline");
        const auto value = parse_json(frame.payload);
        check(frame.reusable == reusable && value.at("reusable") == reusable &&
              value.at("kind") == "response" && value.size() == 4, "worker frame shape changed");
        check(test::valid_resident_metric(value), "invalid/private resident metric");
        return value;
    };
    auto rpc = local_rpc::reply("frame");
    rpc["ok"] = true;
    rpc["result"] = {{"ok", true}, {"phase_ms", {{"source", 0.25}}},
                     {"text", "quote \" and \\ and \n},\"reusable\":false – 世界"}};
    const Json waits{{"index_lock", 0.125}, {"notifications", 0}, {"source_check", 1.5}};
    auto timed = parse_json(LocalResidentFrame::reply(rpc, true, Clock::now(), waits).payload);
    check(test::valid_resident_metric(timed) && timed.at("metric").at("reader_wait_ms") == waits,
          "valid reader timings were lost");
    auto& metric = timed.at("metric");
    metric["reader_wait_ms"]["source_check"] = "private";
    check(!test::valid_resident_metric(timed), "reader timing exposed text");
    metric["reader_wait_ms"] = {{"path", 0.5}};
    check(!test::valid_resident_metric(timed), "unknown reader timing accepted");
    metric.erase("reader_wait_ms");
    const Json cpu{{"source", 0.125}, {"documents", 1.0}};
    auto measured = parse_json(LocalResidentFrame::reply(rpc, true, Clock::now(),
        Json{{"thread_cpu_ms", cpu}}).payload);
    check(test::valid_resident_metric(measured) && measured.at("metric").at("thread_cpu_ms") == cpu &&
          !measured.at("metric").contains("reader_wait_ms"), "CPU time was lost or charged as wait");
    for (const auto& invalid : {Json{{"query", 1}}, Json{{"source", "private"}},
                                Json{{"documents", -1}}, Json{{"source", 60001}}, Json::object()}) {
        measured["metric"]["thread_cpu_ms"] = invalid;
        check(!test::valid_resident_metric(measured), "invalid worker CPU measurement accepted");
        const auto filtered = parse_json(LocalResidentFrame::reply(rpc, true, Clock::now(),
            Json{{"thread_cpu_ms", invalid}}).payload);
        check(test::valid_resident_metric(filtered) && !filtered.at("metric").contains("thread_cpu_ms"),
              "invalid CPU value exported by worker");
    }
    metric["query"] = "private";
    check(!test::valid_resident_metric(timed), "unknown top-level metric accepted");
    auto& text = rpc.at("result").at("text").get_ref<std::string&>();
    text.push_back('\0');
    text.append(128 * 1024 - 1 - rpc.dump().size(), 'x');
    const auto exact = encode(rpc, true);
    check(exact.at("response") == rpc && exact.at("metric").at("phase_ms") == rpc.at("result").at("phase_ms"),
          "encoded response changed at the byte limit");
    text.push_back('x');
    const auto refused = encode(rpc, true);
    check(refused.at("response").at("request_id") == "frame" &&
          refused.at("response").at("error").at("code") == "service-frame-too-large" &&
          !refused.at("response").contains("result") && !refused.at("metric").contains("phase_ms"),
          "oversized frame retained evidence or stale phase metrics");
    const auto error = local_rpc::failure("frame", "project-updating", "Try again.\n");
    check(encode(error, false).at("response") == error, "non-reusable failure changed");
}

void write(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary); out << content; out.close(); check(!out.fail(), "fixture write");
}
struct Fixture {
    fs::path path = fs::canonical(fs::temp_directory_path()) /
        ("shin-worker-process-" + std::to_string(Clock::now().time_since_epoch().count()));
    Fixture() { ensure_private_directory(path, true); }
    ~Fixture() { std::error_code ignored; fs::remove_all(path, ignored); }
};
Json preparation(const LocalProjectRequest& request) {
    return {{"schema_version", "shin.local-resident.v1"}, {"version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION},
        {"root", request.root.string()}, {"home", request.home.string()}, {"root_identity", directory_identity(request.root)},
        {"workspace_identity", directory_identity(request.home / "projects" / digest(request.root.string()), true)}};
}
Json query(const LocalProjectRequest& request) {
    auto result = local_rpc::reply("fixture");
    result.update({{"root", request.root.string()}, {"command", "query"}, {"query", "quotaLimit"},
        {"path", ""}, {"record", ""}, {"snapshot", ""}});
    return result;
}
#ifdef __APPLE__
void delayed_consumer(const fs::path& executable, LocalProjectRequest request) {
    using namespace std::chrono_literals;
    request.root = request.root.parent_path() / "delayed-consumer";
    ensure_private_directory(request.root);
    std::string lines;
    for (int i = 0; i < 180; ++i)
        lines += "article " + std::to_string(i) + " contains an independent observation for the next shipment.\n";
    write(request.root / "ledger.txt", lines);
    check(local_project(request).at("local_ready") == true, "delayed consumer fixture");
    const auto narrow = executable.parent_path() / "narrow-worker.exe";
    fs::copy_file(executable, narrow);
    for (bool limited : {false, true}) {
        LocalWorkerProcess worker(limited ? narrow : executable, LocalWorkerRole::resident);
        worker.send(preparation(request), deadline());
        const auto ready = worker.receive(deadline());
        auto read = query(request);
        read.update({{"command", "read"}, {"query", ""}, {"path", "ledger.txt"},
                     {"snapshot", ready.at("preparation").at("snapshot_id")}});
        worker.send(read, deadline());
        // Leave the first bytes in the socket beyond the writer's deadline.
        pollfd input{static_cast<int>(worker.readiness().native), POLLIN, 0};
        check(::poll(&input, 1, 5000) == 1 && (input.revents & POLLIN), "missing first reply bytes");
        std::this_thread::sleep_for(2250ms);
        if (limited) {
            const auto until = deadline(4);
            for (;;) {
                const auto result = worker.poll();
                check(!result.frame, "a failed write appended a second frame to a partial reply");
                if (result.ended) break;
                check(Clock::now() < until, "interrupted stream remained open");
                std::this_thread::sleep_for(5ms);
            }
        } else {
            const auto result = worker.receive(deadline());
            check(result.at("response").at("ok") && result.at("response").at("request_id") == "fixture" &&
                  result.dump().size() > 8192, "delayed coordinator lost a bounded resident response");
            worker.send(query(request), deadline());
            check(worker.receive(deadline()).at("response").at("ok"), "delayed response corrupted the next call");
        }
    }
}
#endif
Json refresh(const LocalProjectRequest& request, const fs::path& executable,
             const std::function<void(const Json&)>& progress = {}) {
    LocalWorkerProcess child(executable, LocalWorkerRole::refresh);
    Json payload{{"schema_version", "shin.local-refresh.v1"}, {"version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION},
        {"root", request.root.string()}, {"home", request.home.string()}, {"root_identity", request.maintenance_root_identity},
        {"workspace_identity", request.maintenance_workspace_identity}, {"worktree", request.maintenance_worktree}};
    if (progress) payload["diagnostics"] = true;
    child.send(payload, deadline());
    const auto result = child.receive(deadline(), request.maintenance_stop, progress);
    child.stop();
    return result;
}
void scenario() {
    resident_frame_checks();
    Fixture fixture;
    const auto executable = fixture.path / "worker.exe";
    fs::copy_file(current_executable_path(), executable);
#ifdef _WIN32
    fixture_private_acl(executable);
#endif
    {
        const auto stalled = fixture.path / "progress-fixture.exe";
        fs::copy_file(current_executable_path(), stalled);
#ifdef _WIN32
        fixture_private_acl(stalled);
#endif
        LocalWorkerProcess timeout_worker(stalled, LocalWorkerRole::refresh);
        timeout_worker.send({{"diagnostics", true}}, deadline());
        // Establish the child has started before testing a stalled response.
        // A newly copied binary may still be undergoing OS checks at launch.
        const auto startup = deadline();
        auto first = timeout_worker.poll();
        while (!first.frame && !first.ended && Clock::now() < startup) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            first = timeout_worker.poll();
        }
        check(first.frame && parse_json(*first.frame).value("stage", "") == "admission",
              "refresh fixture failed to start");
        std::string last_stage;
        bool timed_out = false;
        try {
            (void)timeout_worker.receive(Clock::now() + std::chrono::seconds(2), {}, [&](const Json& frame) {
                last_stage = frame.value("stage", "");
            });
        } catch (const Error& error) { timed_out = error.code == "service-timeout"; }
        timeout_worker.stop();
        check(timed_out && last_stage == "candidate-validation", "refresh deadline lost last-stage progress evidence");

        double sleep_offset = 0;
        const auto sample = [&]() -> std::optional<SleepSample> {
            return SleepSample{sleep_offset, sleep_offset};
        };
        LocalWorkerProcess suspended_worker(stalled, LocalWorkerRole::refresh, sample);
        suspended_worker.send({{"diagnostics", true}}, deadline());
        sleep_offset = 255000;
        bool suspended = false;
        bool pumped_after_sleep = false;
        try {
            (void)suspended_worker.receive(Clock::now() - std::chrono::seconds(1), [&] {
                pumped_after_sleep = true; return false;
            });
        } catch (const Error& error) { suspended = error.code == "refresh-suspended"; }
        suspended_worker.stop();
        check(suspended && !pumped_after_sleep, "sleep must interrupt refresh before expired deadline or client pump");
        LocalWorkerProcess read_worker(stalled, LocalWorkerRole::read, sample);
        sleep_offset += 255000;
        bool read_timeout = false;
        try { (void)read_worker.receive(Clock::now() - std::chrono::seconds(1)); }
        catch (const Error& error) { read_timeout = error.code == "service-timeout"; }
        check(read_timeout, "sleep detection must not reclassify read deadlines");

        LocalWorkerProcess cancelled_worker(stalled, LocalWorkerRole::refresh);
        cancelled_worker.send({{"diagnostics", true}}, deadline());
        bool saw_progress = false;
        bool cancelled = false;
        try {
            (void)cancelled_worker.receive(deadline(), [&] { return saw_progress; }, [&](const Json&) { saw_progress = true; });
        } catch (const Error& error) { cancelled = error.code == "service-request-cancelled"; }
        cancelled_worker.stop();
        check(cancelled && saw_progress, "refresh progress cancellation was not observed");
    }
    {
        const auto wire = fixture.path / "wire-fixture.exe";
        fs::copy_file(current_executable_path(), wire);
#ifdef _WIN32
        fixture_private_acl(wire);
#endif
        for (const auto role : {LocalWorkerRole::refresh, LocalWorkerRole::read}) {
            LocalWorkerProcess malformed(wire, role);
            bool rejected = false;
            try { (void)malformed.receive(deadline()); }
            catch (const Error& error) { rejected = error.code == "service-frame-invalid"; }
            check(rejected, "one-shot worker accepted concatenated replies");
        }
    }
    LocalProjectRequest first; first.home = fixture.path / "home"; ensure_private_directory(first.home);
    first.root = fixture.path / "first"; first.profile_dir = fs::path(SHIN_TEST_PROFILES); first.profile_dir_explicit = true;
    auto second = first; second.root = fixture.path / "second";
    for (auto* project : {&first, &second}) {
        ensure_private_directory(project->root);
        write(project->root / "README.md", "# Quota\n\nquotaLimit owns the quota.\n");
        write(project->root / "quota.cpp", project == &first ? "int quotaLimit() { return 17; }\n" : "int quotaLimit() { return 99; }\n");
        project->command = "init"; check(local_project(*project).at("local_ready") == true, "init failed");
    }
#ifdef __APPLE__
    delayed_consumer(executable, first);
#endif
    {
        LocalRefreshPool pool;
        auto a = first, b = second;
        a.maintenance_root_identity = directory_identity(a.root);
        b.maintenance_root_identity = directory_identity(b.root);
        RefreshIntent turn{RefreshCause::change, true, Clock::now()};
        auto* active = pool.try_start(a, executable, turn, false);
        check(active != nullptr, "first worker was not admitted");
        check(!active->run->constrained && !active->run->work.contains("parallelism_limit"),
              "unknown initial CPU sample constrained the refresh");
        // Use the real worker pool and deadlines without depending on the
        // machine being saturated at the exact moment of a head swap.
        auto& run = *active->run;
        const auto step = [&](const char* stage, int elapsed) {
            check(run.progress(*active->worker, {{"stage", stage}, {"elapsed_ms", elapsed}}),
                  "preload fixture lost a publication progress frame");
        };
        step("source-cache-transfer", 1);
        const auto handoff = Clock::now();
        SelectionDemand demand;
        demand.served(handoff);
        run.deferred_preload = DeferredPreload::after_pressure(demand, handoff);
        const auto wake = [&] {
            std::vector<LocalReadySource> sources;
            auto until = Clock::time_point::max();
            pool.wait_sources(sources, until);
            return until;
        };
        const auto due = handoff + std::chrono::seconds(1);
        step("qualification", 2);
        step("qualification-cache", 3);
        step("qualification-doctor", 4);
        check(run.deferred_preload && wake() == due &&
              run.deferred_preload->trigger(run.stage) == "qualification-retry" &&
              run.deferred_preload->available(due, PreloadSlot::released, true),
              "qualification cancelled or postponed a reader retry");
        step("source-cache", 5);
        check(!run.deferred_preload && wake() == run.deadline.next_deadline(),
              "an obsolete timer survived the publication window");
        // The first decision may also be serial on a smaller host. Either
        // way a slow write must prevent overlap even for interactive demand.
        (void)pool.available(turn, false);
        turn.storage_ms = 83;
        turn.write_completed = Clock::now();
        check(!pool.try_start(b, executable, turn, false), "slow watch write admitted a second worker");
        Json state;
        pool.status(state);
        check(state.at("refresh_pressure") == "storage-latency" && state.at("refresh_workers") == 1 &&
              state.at("peak_refresh_workers") == 1 && pool.find(a.root) == active && !pool.find(b.root),
              "late refusal lost its pressure signal or changed active work");
        pool.release(*active, false);
        auto* next = pool.try_start(b, executable, turn, false);
        check(next != nullptr, "disk pressure blocked serial progress");
        check(next->run->constrained && next->run->work.at("parallelism_limit") == RefreshPressure::constrained_workers,
              "disk pressure did not reduce refresh parallelism");
        pool.release(*next, true);
    }
    {
        // Background qualification can own this writer throughout a cold
        // reader's preparation. Unchanged committed authority is still usable.
        StateStore maintenance(first.home / "projects" / digest(first.root.string()), true);
        LocalWorkerProcess reader(executable, LocalWorkerRole::resident);
        reader.send(preparation(first), deadline());
        check(reader.receive(deadline()).at("kind") == "ready", "maintenance lock starved a verified cold reader");
        reader.send(query(first), deadline());
        check(reader.receive(deadline()).at("response").at("result").at("source_context").get<std::string>().find("return 17") != std::string::npos,
            "maintenance lock blocked verified source retrieval");
        reader.stop();
        write(first.root / "quota.cpp", "int quotaLimit() { return 18; }\n");
        LocalWorkerProcess stale(executable, LocalWorkerRole::resident);
        stale.send(preparation(first), deadline());
        check(stale.receive(deadline()).at("kind") == "preparation-failed", "maintenance reader accepted changed sources");
        write(first.root / "quota.cpp", "int quotaLimit() { return 17; }\n");
    }
    {
        auto read = first; read.command = "query"; read.query = "quotaLimit";
        check(request_local_worker(read, executable).at("source_context").get<std::string>().find("return 17") != std::string::npos,
            "common cold worker failed");
        check(qualify_local_project(read, executable).at("local_ready") == true, "common qualification failed");
        bool cancelled = false;
        try { (void)request_local_worker(read, executable, [] { return true; }); }
        catch (const Error& error) { cancelled = error.code == "service-request-cancelled"; }
        check(cancelled, "cold worker ignored cancellation");
        read.command = "init";
        bool denied = false;
        try { (void)request_local_worker(read, executable); }
        catch (const Error& error) { denied = error.code == "service-method-denied"; }
        check(denied, "cold worker admitted enrollment");
    }
    {
        LocalWorkerProcess waiting(executable, LocalWorkerRole::resident);
        LocalWorkerProcess ready(executable, LocalWorkerRole::resident);
        std::uint64_t pumps = 0;
        const auto pump = [&] { check(!waiting.poll().frame, "unprepared worker replied"); ++pumps; return false; };
        ready.send(preparation(second), deadline(), pump);
        check(ready.receive(deadline(), pump).at("kind") == "ready", "independent preparation failed");
        ready.send(query(second), deadline(), pump);
        const auto result = ready.receive(deadline(), pump);
        check(pumps >= 2 && result.at("response").at("result").at("source_context").get<std::string>().find("return 99") != std::string::npos,
            "waiting worker blocked or mixed another project");
        const auto rss = ready.rss_bytes();
        check(rss && *rss > 0 && ready.process_id() != waiting.process_id(), "owned worker RAM/identity unavailable");
        bool cancelled = false;
        try { (void)waiting.receive(deadline(), [] { return true; }); }
        catch (const Error& error) { cancelled = error.code == "service-request-cancelled"; }
        check(cancelled, "receive cancellation ignored");
        waiting.stop(); waiting.stop();
        check(!waiting.rss_bytes(), "stopped worker still reports live memory");
    }
    {
        LocalWorkerProcess resident(executable, LocalWorkerRole::resident);
        resident.send(preparation(first), deadline());
        const auto initial = resident.receive(deadline()); check(initial.at("kind") == "ready", "preparation failed");
        for (int i = 1; i <= 3; ++i) {
            resident.send(query(first), deadline());
            const auto response = resident.receive(deadline());
            check(test::valid_resident_metric(response) && response.at("metric").contains("reader_wait_ms"),
                  "invalid/private resident query metric");
            const auto& work = response.at("response").at("result").at("work_performed");
            check(work.at("full_generations") == 0 && work.at("resident_hit") == true && work.at("request_sequence") == i,
                "shared process lost resident session");
        }
        write(first.root / "quota.cpp", "int quotaLimit() { return 8181; }\n");
        check(resident.receive(deadline()).at("kind") == "invalidated", "idle source invalidation missing");
    }
    const auto watched = watch_local_projects(first, {first.root, second.root}, 2, [] { return false; }, {}, {}, {},
        [&](const LocalProjectRequest& request) { return refresh(request, executable); });
    for (const auto& project : watched.at("projects"))
        check(project.at("failures") == 0 && project.at("last_result").at("phase") == "current", "shared refresh failed");
    {
        std::uint64_t refresh_calls = 0;
        const auto suspended_retry = watch_local_projects(first, {first.root}, 3, [] { return false; }, {}, {}, {},
            [&](const LocalProjectRequest& request) -> Json {
                ++refresh_calls;
                if (refresh_calls == 2) throw Error("refresh-suspended", "fixture suspension");
                if (refresh_calls == 3) {
                    std::ifstream input(first.home / "projects" / digest(first.root.string()) / "watch/state.json");
                    Json watch_state; input >> watch_state;
                    check(bool(input), "read suspended watch state");
                    check(watch_state.at("last_result").at("phase") == "coalescing" &&
                          watch_state.at("last_result").at("retry_reason") == "refresh-suspended" &&
                          watch_state.at("suspended_refreshes") == 1 && watch_state.at("failures") == 0,
                          "suspended refresh did not coalesce without counting as failure");
                }
                return refresh(request, executable);
            });
        const auto& retry_state = suspended_retry.at("watch");
        check(refresh_calls == 4 && retry_state.at("last_result").at("phase") == "current" &&
              retry_state.at("suspended_refreshes") == 1 && retry_state.at("failures") == 0,
              "suspended refresh did not retry to readiness");
    }
    {
        LocalProjectRequest request = first;
        request.maintenance_root_identity = directory_identity(request.root);
        request.maintenance_workspace_identity = directory_identity(request.home / "projects" / digest(request.root.string()), true);
        std::size_t progress_frames = 0;
        const auto result = refresh(request, executable, [&](const Json& frame) {
            check(frame.value("kind", "") == "progress" && frame.at("stage").is_string(), "invalid refresh progress frame");
            ++progress_frames;
        });
        check(result.at("ok") == true && progress_frames > 0, "opt-in refresh progress missing");
        auto start = preparation(first);
        start["retain_on_change"] = true;
        start["preload"] = true;
        const Json commit{{"kind", "published"}, {"snapshot", result.at("observation").at("snapshot_id")},
                          {"live_qualification", result.at("live_qualification")}};
        for (const auto* flag : {"parallel_audit", "parallel_cache"}) for (auto invalid : {preparation(first), start}) {
            invalid[flag] = true;
            bool refused = false;
            try { LocalResidentWorker worker(invalid); }
            catch (const Error& error) { refused = error.code == "resident-frame-invalid"; }
            check(refused, "worker allowed an unbound helper or combined it with publication preload");
        }
        for (const bool warm : {false, true}) for (const bool valid : {false, true}) {
            LocalWorkerProcess handoff(executable, LocalWorkerRole::resident);
            handoff.send(start, deadline());
            check(handoff.receive(deadline()) == Json{{"kind", "preloaded"}},
                  "preload became ready before the publisher confirmed the generation");
            if (warm) {
                handoff.send({{"kind", "warm-cache"}}, deadline());
                check(handoff.receive(deadline()) == Json{{"kind", "preloaded"}},
                      "cache preload became ready before the publisher confirmed the generation");
            }
            handoff.send(valid ? commit : query(first), deadline());
            const auto reply = handoff.receive(deadline());
            if (!valid) {
                check(reply.at("kind") == "preparation-failed", "a query activated an unconfirmed reader");
                continue;
            }
            check(reply.at("kind") == "ready" && reply.at("preparation").at("publication_preloaded") == true &&
                  reply.at("preparation").at("snapshot_id") == commit.at("snapshot") &&
                  !reply.contains("live_qualification"), "confirmed handoff did not bind the new generation");
            const auto& phases = reply.at("preparation").at("reader_preparation").at("phase_ms");
            check(phases.contains("preload-generation") && phases.contains("preload-graph") &&
                  phases.contains("final-verification"), "worker skipped the input preparation or final byte check");
            handoff.send(query(first), deadline());
            const auto answer = handoff.receive(deadline()).at("response");
            check(answer.at("ok") == true && answer.at("result").at("snapshot_id") == commit.at("snapshot"),
                  "preloaded query did not use the confirmed publication");
        }
        // The service still knows the previous qualification when a new
        // file lands between admission and the normal reader's first scan.
        // The reader must stand down for the publisher, never serve its old
        // snapshot or record a permanent failure against this project.
        {
            auto normal = preparation(first);
            normal["retain_on_change"] = true;
            normal["live_qualification"] = commit.at("live_qualification");
            const auto extra = first.root / "new.cpp";
            write(extra, "int newQuota() { return 42; }\n");
            LocalWorkerProcess changed(executable, LocalWorkerRole::resident);
            changed.send(normal, deadline());
            const auto refused = changed.receive(deadline());
            check(refused.at("kind") == "preparation-failed" && refused.at("code") == "project-updating",
                  "a cold reader mistook a new source for a broken qualification");
            fs::remove(extra);
        }
        bool saw_progress = false;
        try {
            LocalWorkerProcess child(executable, LocalWorkerRole::refresh);
            Json payload{{"schema_version", "shin.local-refresh.v1"}, {"version", SHIN_OBSERVER_VERSION},
                {"core_version", SHIN_VERSION}, {"root", request.root.string()}, {"home", request.home.string()},
                {"root_identity", request.maintenance_root_identity}, {"workspace_identity", request.maintenance_workspace_identity},
                {"worktree", request.maintenance_worktree}, {"diagnostics", true}};
            for (const auto* key : {"constrained", "change_pending"}) {
                for (const auto& invalid : {Json(false), Json(1), Json("true")}) {
                    payload[key] = invalid;
                    check(execute_local_worker_refresh(payload, {}).at("error").at("code") == "refresh-worker-failed",
                          "worker accepted an invalid scheduling hint");
                }
                payload.erase(key);
            }
            auto conflict = payload;
            conflict["change_pending"] = conflict["requalify"] = true;
            check(execute_local_worker_refresh(conflict, {}).at("error").at("code") == "refresh-worker-failed",
                  "worker accepted a change shortcut for a mandatory retry");
            payload["constrained"] = true;
            check(execute_local_worker_refresh(payload, {}).at("ok") == true, "constrained refresh failed");
            child.send(payload, deadline());
            (void)child.receive(deadline(), [&] { return saw_progress; }, [&](const Json&) { saw_progress = true; });
            check(false, "progress cancellation was ignored");
        } catch (const Error& error) {
            check(error.code == "service-request-cancelled", "progress cancellation returned wrong error");
        }
        check(saw_progress, "cancellation test did not receive a progress frame");
    }
    for (const auto* project : {&first, &second}) {
        LocalWorkerProcess resident(executable, LocalWorkerRole::resident);
        resident.send(preparation(*project), deadline()); check(resident.receive(deadline()).at("kind") == "ready", "reprepare failed");
        resident.send(query(*project), deadline());
        const auto result = resident.receive(deadline()).at("response").at("result");
        check(result.at("source_context").get<std::string>().find(project == &first ? "return 8181" : "return 99") != std::string::npos,
            "shared process mixed refreshed sources");
    }
}
int progress_timeout_worker() {
    std::cout << Json{{"kind", "progress"}, {"stage", "admission"}, {"elapsed_ms", 0.0}}.dump() << '\n';
    std::cout << Json{{"kind", "progress"}, {"stage", "candidate-validation"}, {"elapsed_ms", 140.0}}.dump() << '\n' << std::flush;
#ifdef _WIN32
    ::Sleep(INFINITE);
#else
    for (;;) ::pause();
#endif
    return 0;
}
int invalid_wire_worker() {
    // One native write makes the malformed burst deterministic. The parent
    // owns termination, so pipe buffers survive until its parser rejects them.
    constexpr char bytes[] = "{}\n{}\n";
#ifdef _WIN32
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    const auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    check(event != nullptr, "wire fixture event");
    OVERLAPPED operation{}; operation.hEvent = event;
    DWORD written = 0;
    bool ok = WriteFile(output, bytes, sizeof(bytes) - 1, &written, &operation) != 0;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0) CancelIoEx(output, &operation);
        ok = GetOverlappedResult(output, &operation, &written, TRUE) != 0;
    }
    CloseHandle(event);
    check(ok && written == sizeof(bytes) - 1, "wire fixture write");
    WaitForSingleObject(GetCurrentProcess(), INFINITE);
#else
    check(::write(STDOUT_FILENO, bytes, sizeof(bytes) - 1) == static_cast<ssize_t>(sizeof(bytes) - 1), "wire fixture write");
    for (;;) ::pause();
#endif
    return 1;
}
int main(int argc, char** argv) {
    try {
#ifdef __APPLE__
        if (argc == 2) {
            const auto* policy = std::getenv("MallocSpaceEfficient");
            const auto role = std::string_view(argv[1]);
            const bool persistent = role == "_refresh-worker" || role == "_resident-worker";
            check(persistent ? policy && std::string_view(policy) == "1" : !policy,
                  "worker allocator policy crossed a role boundary");
            if (fs::path(argv[0]).filename() == "narrow-worker.exe") {
                constexpr int capacity = 4096;
                check(::setsockopt(STDOUT_FILENO, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) == 0,
                      "cannot force a short write in the fixture");
            }
        }
#endif
        if (argc == 2 && fs::path(argv[0]).filename() == "progress-fixture.exe") return progress_timeout_worker();
        if (argc == 2 && fs::path(argv[0]).filename() == "wire-fixture.exe") return invalid_wire_worker();
        if (argc == 2 && std::string_view(argv[1]) == "_resident-worker") return local_resident_worker();
        if (argc == 2 && std::string_view(argv[1]) == "_refresh-worker") return local_refresh_worker();
        if (argc == 2 && std::string_view(argv[1]) == "_service-worker") return local_service_worker();
        if (argc != 1) return 2;
        suspend_observation();
        refresh_deadline();
        scenario(); std::cout << "shared worker pump, isolation, refresh and RAM passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
