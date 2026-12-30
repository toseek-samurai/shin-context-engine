#pragma once
#include "code_graph.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace shin::ui::graph {

// One optional worker per Monitor, independent of status polling. Only the
// latest action can publish. Closing a page does not wait for transport.
class Channel {
public:
    using Transport = std::function<Json(const LocalProjectRequest&, const std::function<bool()>&)>;
    explicit Channel(shin::observer::fs::path home, Transport send = shin::observer::request_local_service)
        : home_(std::move(home)), send_(std::move(send)) {}
    ~Channel() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            ++revision_;
        }
        ready_.notify_one();
    }
    void submit(Request request) {
        std::lock_guard lock(mutex_);
        if (!worker_.joinable()) worker_ = std::jthread([this] { run(); });
        ++revision_;
        result_.reset();
        pending_ = std::move(request);
        ready_.notify_one();
    }
    void cancel() {
        std::lock_guard lock(mutex_);
        ++revision_;
        pending_.reset();
        result_.reset();
    }
    std::optional<Result> take() {
        std::lock_guard lock(mutex_);
        return std::exchange(result_, std::nullopt);
    }
private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return pending_ || stopping_; });
            if (stopping_) return;
            auto job = std::move(*pending_);
            pending_.reset();
            const auto ticket = revision_.load();
            lock.unlock();
            Result result;
            const auto cancelled = [this, ticket] { return ticket != revision_.load(); };
            try {
                if (job.operation == Operation::map && job.pin.snapshot.empty()) {
                    LocalProjectRequest status;
                    status.command = "status";
                    status.home = home_;
                    status.root = job.pin.root;
                    const auto ready = send_(status, cancelled);
                    require_full_graph(ready);
                    current(ready.at("root") == job.pin.root && ready.at("local_ready") == true);
                    job.pin.project = ready.at("project_id").get<std::string>();
                    job.pin.workspace = ready.at("workspace_id").get<std::string>();
                    job.pin.snapshot = ready.at("snapshot_id").get<std::string>();
                }
                const auto reply = send_(service_request(home_, job), cancelled);
                if (!cancelled()) result = decode(job, reply);
            } catch (const Error& error) {
                // Coverage may have changed between status and inspection.
                result.failure = job.operation == Operation::map && error.code == "partial-file-path-required"
                    ? "graph-partial-coverage" : error.code;
            } catch (const std::exception&) {
                result.failure = "graph-response-invalid";
            }
            lock.lock();
            if (!cancelled()) result_ = std::move(result);
        }
    }
    const shin::observer::fs::path home_;
    const Transport send_;
    std::mutex mutex_;
    std::condition_variable ready_;
    bool stopping_ = false;
    std::atomic<std::uint64_t> revision_{0};
    std::optional<Request> pending_;
    std::optional<Result> result_;
    std::jthread worker_; // Joined before any of its inputs are destroyed.
};

} // namespace shin::ui::graph
