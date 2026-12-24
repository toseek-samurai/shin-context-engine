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
    LocalChanges(std::vector<fs::path> roots,
                 std::function<bool(const fs::path&, bool directory)> relevant,
                 std::function<void()> notify = {}, std::vector<fs::path> stream_roots = {},
                 Start start = Start::required);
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
        double bounded_wait_ms = 0, inventory_ms = 0, interrupted_ms = 0;
#endif
    };
    void flush(FlushTiming* timing = nullptr);
#ifdef __APPLE__
    // A false result requires an independent inventory or a successful
    // completion from this exact call. A peer's drain has no such signal.
    bool flush_for_query(std::function<bool()>& completed, FlushTiming* timing = nullptr);
#endif
    // Establish a baseline before a full read. No previously observed
    // inventory or checkpoint may be reused on the strength of this call.
    bool begin_observation() noexcept;
    Membership membership_since(std::uint64_t epoch) noexcept;

private:
    Membership drain_for_membership() noexcept;
    class Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace shin::observer
