#include "shin/observer/local_worker.h"
#include "shin/observer/local_service.h"
#include "shin/observer/local_rpc.h"
#include "shin/windows/transport.h"
#include "context_internal.h"
#include "local_refresh_deadline.h"
#include <windows.h>
#include <thread>

namespace shin::observer {
namespace {
namespace native = shin::windows;
using Clock = std::chrono::steady_clock;
auto deadline(int seconds) { return Clock::now() + std::chrono::seconds(seconds); }
// Unlike a cooperative IO timeout, this also bounds a blocked Core operation.
class WorkerDeadline {
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread timer;
public:
    explicit WorkerDeadline(DWORD milliseconds) {
        if (!done) throw Error("service-worker-failed", "Cannot establish worker deadline.");
        try {
            timer = std::thread([this, milliseconds] {
                if (WaitForSingleObject(done, milliseconds) != WAIT_OBJECT_0)
                    TerminateProcess(GetCurrentProcess(), 124);
            });
        } catch (...) { CloseHandle(done); throw; }
    }
    ~WorkerDeadline() { SetEvent(done); timer.join(); CloseHandle(done); }
};
int read_worker() {
    WorkerDeadline bound(30000);
    auto [input, output] = native::Channel::worker_stdio();
    Json result;
    try {
        const auto payload = parse_json(input.read_frame(16384, deadline(2)));
        result = execute_local_worker_read(payload);
    } catch (const Error& error) {
        result = local_rpc::failure("", error.code, error.what());
    }
    output.write_frame(result.dump(), 128 * 1024, deadline(2));
    output.finish_reply(deadline(2));
    return 0;
}
}
int local_service_worker() { return read_worker(); }
int local_refresh_worker() {
    auto [input, output] = native::Channel::worker_stdio();
    LocalRefreshWorker refresh;
    for (;;) {
        try {
            if (!input.wait_input(Clock::now() + std::chrono::seconds(1))) continue;
        } catch (const native::TransportError& error) {
            if (error.code == "service-disconnected") return 0;
            throw;
        }
        WorkerDeadline bound(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(
            LocalRefreshDeadline::operation_limit).count())); // Bound blocked Core work independently of the parent.
        Json result;
        try {
            const auto payload = parse_json(input.read_frame(16384, deadline(2)));
            result = refresh.execute(payload, [&] { return input.input_or_closed(); },
                [&](const Json& progress) { output.write_frame(progress.dump(), 128 * 1024, deadline(2)); });
        } catch (const Error& error) { result = {{"ok", false}, {"error", error_json(error)}}; }
        output.write_frame(result.dump(), 128 * 1024, deadline(2));
    }
}
int local_resident_worker() {
    auto [input, output] = native::Channel::worker_stdio();
    std::unique_ptr<LocalResidentWorker> resident;
    {
        WorkerDeadline bound(60000);
        try {
            const auto payload = parse_json(input.read_frame(8192, deadline(2)));
            resident = std::make_unique<LocalResidentWorker>(payload, [&](Clock::time_point handoff) {
                output.write_frame("{\"kind\":\"preloaded\"}", 128 * 1024, std::min(handoff, deadline(2)));
                return parse_json(input.read_frame(8192, handoff));
            });
            output.write_frame(resident->ready().dump(), 128 * 1024, deadline(2));
        } catch (const std::exception& error) {
            const auto* observer = dynamic_cast<const Error*>(&error);
            const auto* core = dynamic_cast<const shin::context::CliError*>(&error);
            const auto code = observer ? observer->code : core ? core->code() : "resident-preparation-failed";
            const auto diagnostic = observer ? observer->diagnostic : core ? core->diagnostic() : Json();
            auto frame = error_json(Error(code, "Project reader preparation requires attention.", diagnostic));
            frame["kind"] = "preparation-failed";
            output.write_frame(frame.dump(), 128 * 1024, deadline(2));
            output.finish_reply(deadline(2));
            return 1;
        }
    }
    for (;;) {
        bool available = false;
        try { available = input.wait_input(Clock::now() + std::chrono::milliseconds(100)); }
        catch (const native::TransportError& error) {
            if (error.code == "service-disconnected") return 0;
            throw;
        }
        if (!available) {
            const auto notice = resident->idle_notification();
            if (!notice) continue;
            output.write_frame(notice->dump(), 128 * 1024, deadline(2));
            // finish_reply waits for the peer to close. After sources-changed
            // the coordinator keeps this channel open for verified selections.
            if (notice->at("kind") == "invalidated") {
                output.finish_reply(deadline(2));
                return 0;
            }
            continue;
        }
        WorkerDeadline bound(30000);
        const auto started = Clock::now();
        std::string frame;
        try { frame = input.read_frame(8192, deadline(2)); }
        catch (const native::TransportError& error) {
            if (error.code == "service-disconnected") return 0;
            throw;
        }
        const auto reusable = resident->dispatch(frame, started, [&](const Json& checkpoint, Clock::time_point until) {
            output.write_frame(checkpoint.dump(), 128 * 1024, until);
            return parse_json(input.read_frame(8192, until));
        }, [&](const std::string& payload) { output.write_frame(payload, 128 * 1024, deadline(2)); });
        if (!reusable) {
            output.finish_reply(deadline(2));
            return 0;
        }
    }
}

} // namespace shin::observer
