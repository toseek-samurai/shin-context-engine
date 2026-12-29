#pragma once
#include "local_project.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>

namespace shin::observer {
struct LocalReadLane;
inline constexpr auto kExecutionWaitLimit = std::chrono::milliseconds(500);
// Internal worker envelopes only; never a public enrollment or authorization API.
Json execute_local_worker_read(const Json& payload);
Json execute_local_worker_refresh(const Json& payload, const std::function<bool()>& stopped,
                                  const std::function<void(const Json&)>& progress = {},
                                  std::shared_ptr<LocalRefreshSession>* session = nullptr);
// One owned serial background process, bounded independently of resident readers.
class LocalRefreshWorker {
public:
    Json execute(const Json& payload, const std::function<bool()>& stopped,
                 const std::function<void(const Json&)>& progress = {});
private:
    struct Entry {
        std::shared_ptr<LocalRefreshSession> session;
        std::uint64_t used = 0;
        double full_ms = 0, idle_ms = 0;
        double saved_ms() const { return std::max(0.0, full_ms - idle_ms); }
    };
    std::map<std::string, Entry> sessions_;
    std::uint64_t sequence_ = 0;
};
Json local_worker_metric(const Json& response, double duration_ms, std::size_t response_bytes);

// The transport owns the line terminator. The metric counts the nested RPC
// response including its terminator, not the enclosing worker message.
struct LocalResidentFrame {
    std::string payload;
    bool reusable = false;
    static LocalResidentFrame reply(Json response, bool reusable, std::chrono::steady_clock::time_point started,
                                    const Json& intervals = nullptr);
};
// A single process owns the generation. Only full, current reads may overlap.
class LocalResidentWorker {
public:
    using Continuation = std::function<Json(std::chrono::steady_clock::time_point)>;
    using EditCheckpoint = std::function<Json(const Json&, std::chrono::steady_clock::time_point)>;
    explicit LocalResidentWorker(const Json& preparation, const Continuation& continuation = {});
    bool observed_unchanged() const;
    // One private invalidation notice. Only the service can request retention.
    std::optional<Json> idle_notification();
    Json ready() const;
    LocalResidentFrame execute(const std::string& frame, std::chrono::steady_clock::time_point started,
                               const EditCheckpoint& checkpoint = {});
    // Private pair frames are generation-bound. The transport always emits
    // ordinary, individually bounded replies in admission order.
    bool dispatch(const std::string& frame, std::chrono::steady_clock::time_point started,
                  const EditCheckpoint& checkpoint, const std::function<void(const std::string&)>& send);
private:
    LocalResidentFrame run(const std::string& frame, std::chrono::steady_clock::time_point started,
                           const EditCheckpoint& checkpoint, LocalReadLane* lane);
    LocalProjectRequest request_;
    std::shared_ptr<LocalQuerySession> session_;
    Json preparation_;
    std::string startup_proof_;
    bool allow_selection_ = false, first_selection_ = true;
    std::atomic<bool> notified_{false};
};
// Cold reads and qualification use the same owned process adapter as the service.
Json request_local_worker(const LocalProjectRequest& request, const fs::path& executable,
                          const std::function<bool()>& cancelled = {});
}
