#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <utility>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace shin::observer {
// A project list walk may warm every standby reader. Prefer an unused
// or expired reader to one that recently served context. A successful
// status probe cannot renew the context window or reorder active projects.
// This is a ranking, never a pin: real demand may replace even the last
// recent reader. Busy readers and pending requests are filtered by Service.
struct ResidentActivity {
    using Time = std::chrono::steady_clock::time_point;
    Time last_used = std::chrono::steady_clock::now();
    std::optional<Time> last_context;

    auto retention_key(Time cutoff) const {
        const bool recent = last_context && *last_context > cutoff;
        return std::pair{recent, recent ? *last_context : last_used};
    }
};

// Idle retention target, not a cap on active queries or preparation peaks.
inline constexpr std::uint64_t kResidentRetentionBytes = 768ULL * 1024 * 1024;
struct ResidentRetentionSample {
    std::optional<std::uint64_t> rss;
    bool idle;
    std::uint64_t idle_ms;
};
inline std::optional<std::size_t> resident_memory_victim(
    const std::vector<ResidentRetentionSample>& samples, std::uint64_t budget = kResidentRetentionBytes) {
    std::uint64_t total = 0;
    std::optional<std::size_t> victim;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto& item = samples[i];
        if (!item.rss) return {}; // Unknown is not zero and cannot justify eviction.
        total += std::min(*item.rss, std::numeric_limits<std::uint64_t>::max() - total);
        if (item.idle && item.idle_ms >= 2000 && (!victim || item.idle_ms > samples[*victim].idle_ms)) victim = i;
    }
    return total > budget ? victim : std::nullopt;
}
}
