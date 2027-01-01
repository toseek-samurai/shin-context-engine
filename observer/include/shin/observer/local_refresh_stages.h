#pragma once
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string_view>

namespace shin::observer {
inline constexpr std::size_t kRefreshWorkLimitBytes = 2048;

// Keep verification deadlines separate from temporary lock contention.
inline constexpr bool verification_timeout(std::string_view code) noexcept {
    return code == "refresh-timeout" || code == "source-discovery-timeout" ||
           code == "resident-preparation-timeout";
}

// The caller must still check the operation, FIFO ticket and original
// deadline. Access and integrity errors never qualify for a waiting slot.
inline constexpr bool retryable_preparation(std::string_view code) noexcept {
    return verification_timeout(code) || code == "source-cache-busy";
}

// Shared by worker progress, deadlines, admission and history. Only these
// fixed identifiers may cross the diagnostic boundary; never paths or errors.
inline bool local_refresh_stage(std::string_view stage) {
    constexpr std::string_view stages[]{"admission", "observation", "observation-snapshot", "observation-inventory",
        "observation-comparison", "observation-stability", "candidate-build", "candidate-inputs", "candidate-validation",
        "publication", "qualification", "source-cache", "candidate-source-cache", "source-cache-transfer",
        "final-verification", "qualification-cache", "qualification-snapshot", "qualification-generation",
        "qualification-profile", "qualification-doctor", "qualification-adoption", "qualification-fingerprint",
        "qualification-ready", "validation-profile-check", "validation-check", "validation-doctor",
        "validation-vacuum", "validation-eval", "validation-pack-eval", "validation-adoption-check",
        "validation-freshness", "validation-generation"};
    return std::find(std::begin(stages), std::end(stages), stage) != std::end(stages);
}
}
