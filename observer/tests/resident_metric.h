#pragma once
#include "shin/observer/io.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace shin::observer::test {

// Keep this contract independent of the producer. Counting fields alone
// would also accept a private value in place of an optional timing.
inline bool valid_resident_metric(const Json& frame) {
    const auto& metric = frame.at("metric");
    const auto& response = frame.at("response");
    const auto milliseconds = [](const Json& value) {
        return value.is_number() && std::isfinite(value.get<double>()) && value.get<double>() >= 0;
    };
    const auto timings = [&](const Json& values, const auto& allowed) {
        if (!values.is_object() || values.empty()) return false;
        for (const auto& [key, value] : values.items())
            if (std::find(allowed.begin(), allowed.end(), key) == allowed.end() || !milliseconds(value))
                return false;
        return true;
    };
    if (!metric.is_object() || metric.value("schema_version", Json{}) != "shin.worker-metric.v1" ||
        !metric.contains("duration_ms") || !milliseconds(metric.at("duration_ms")) ||
        !metric.contains("response_bytes") || !metric.at("response_bytes").is_number_unsigned() ||
        metric.at("response_bytes") != response.dump().size() + 1 ||
        !metric.contains("ok") || !metric.at("ok").is_boolean() || metric.at("ok") != response.at("ok"))
        return false;
    const auto code = response.contains("error") ? response.at("error").at("code") :
        Json(response.at("ok") == true ? "" : "result-not-ok");
    if (!code.is_string() || metric.value("error_code", Json{}) != code) return false;
    const bool phases = response.contains("result") && response.at("result").contains("phase_ms");
    if (metric.contains("phase_ms") != phases) return false;
    constexpr std::array phase_keys{"admission", "retrieval", "documents", "source", "source_collection",
                                    "final_verification"};
    if (phases && (metric.at("phase_ms") != response.at("result").at("phase_ms") ||
                   !timings(metric.at("phase_ms"), phase_keys))) return false;
    constexpr std::array wait_keys{"index_lock", "observation", "source_index", "reply_order",
                                   "notifications", "inventory", "source_check"};
    const bool waits = metric.contains("reader_wait_ms");
    if (waits && !timings(metric.at("reader_wait_ms"), wait_keys)) return false;
    constexpr std::array cpu_keys{"source", "documents"};
    const bool cpu = metric.contains("thread_cpu_ms");
    if (cpu) {
        const auto& values = metric.at("thread_cpu_ms");
        if (!timings(values, cpu_keys) ||
            std::any_of(values.begin(), values.end(), [](const Json& ms) { return ms > 60000; })) return false;
    }
    return metric.size() == 5u + static_cast<unsigned>(phases) + static_cast<unsigned>(waits) +
        static_cast<unsigned>(cpu);
}

} // namespace shin::observer::test
