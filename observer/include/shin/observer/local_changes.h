#pragma once

#include "io.h"
#include <cstdint>
#include <functional>
#include <vector>

namespace shin::observer {
class LocalChanges {
public:
    // Optional watches may be declined on macOS when native setup stalls.
    // Only use this mode with an independent full-verification fallback.
    enum class Start { required, optional };
    // The predicate may run on a native worker; captures must outlive this object.
    // directory=true also denotes uncertainty about the entire subtree. Returning
    // false for a directory permits Linux to prune it. Do not reenter this object
    // or synchronously flush monitors from a predicate: native queues can be shared.
    // Invalid arguments throw Error; native/setup/predicate failures are unhealthy.
    // macOS can share a native stream over sibling containers. Logical
    // roots, identity fences and invalidation tokens remain per subscriber.
    // Event hits only. Unlike the predicate, this does not run while
    // enumerating directories to install watches on Linux.
    using Event = std::function<void(const fs::path&, bool directory)>;
    LocalChanges(std::vector<fs::path> roots,
                 std::function<bool(const fs::path&, bool directory)> relevant,
                 std::function<void()> notify = {}, std::vector<fs::path> stream_roots = {},
                 Start start = Start::required, Event event = {});
    ~LocalChanges();
    LocalChanges(const LocalChanges&) = delete;
    LocalChanges& operator=(const LocalChanges&) = delete;
    LocalChanges(LocalChanges&&) = delete;
    LocalChanges& operator=(LocalChanges&&) = delete;

    // An invalidation token, not a count of writes (native events coalesce).
    // Delivery can advance it during startup; compare baselines, not with zero.
    // Health is sticky false after lost events, setup failure or token overflow.
    std::uint64_t sequence() const noexcept;
    bool healthy() const noexcept;
    // Safe first failure code only, no native path or exception text.
    std::string failure_reason() const;
    // Only a fresh completed drain with the original token can report quiet.
    // Pending means this caller did not start or wait for a drain.
    enum class Membership { quiet, changed, unavailable, pending, timed_out };

    // Fence native delivery before comparing qualification's before/after tokens.
    // Destruction must be externally serialized with all calls to this object.
    struct FlushTiming {
        double total_ms = 0;
#ifdef __APPLE__
        Membership delivery = Membership::quiet;
        double serialized_ms = 0, native_ms = 0, callbacks_ms = 0;
        double bounded_wait_ms = 0, inventory_ms = 0;
        const char* waiting_on = nullptr; // Static stage name sampled at timeout.
#endif
    };
    void flush(FlushTiming* timing = nullptr);
#ifdef __APPLE__
    // False requires a complete independent inventory. A late callback
    // cannot certify edits made after the native flush started.
    bool flush_for_query(FlushTiming* timing = nullptr);
    // Only for an optional checkpoint after the coordinator observed a
    // change. A miss requires a new full observation without that checkpoint.
    bool flush_for_change(FlushTiming& timing) noexcept;
#endif
    // Establish a baseline before a full read. No previously observed
    // inventory or checkpoint may be reused on the strength of this call.
    bool begin_observation() noexcept;
    // Only provisional staging splits its one wait across two fresh probes.
    enum class DrainBudget { full, half };
    Membership membership_since(std::uint64_t epoch, DrainBudget budget = DrainBudget::full) noexcept;

private:
    Membership drain_for_membership(DrainBudget budget = DrainBudget::full) noexcept;
    class Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace shin::observer
