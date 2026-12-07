#pragma once
#include "shin/observer/io.h"
#include <chrono>
#include <sys/types.h>

namespace shin::observer {
// A running registered service follows the opt link for its own formula.
// This never starts a stopped service or contacts another data home.
class HomebrewServiceHandoff {
public:
    explicit HomebrewServiceHandoff(const fs::path& executable);
    ~HomebrewServiceHandoff();
    HomebrewServiceHandoff(const HomebrewServiceHandoff&) = delete;
    HomebrewServiceHandoff& operator=(const HomebrewServiceHandoff&) = delete;

    bool ready();
    bool replacement_verified() const { return verified; }
    // Call after the old service has released its socket, workers and state.
    // A successful exec keeps the original session or launchd process.
    void apply(char** arguments);

private:
    using Clock = std::chrono::steady_clock;
    struct Candidate {
        fs::path executable;
        std::string identity;
        bool operator==(const Candidate&) const = default;
    };
    std::optional<Candidate> selected() const;
    void discard_probe() noexcept;
    fs::path running_keg, rack, opt;
    std::string rack_identity, running_identity;
    Clock::time_point next_check{}, probe_deadline{};
    std::optional<Candidate> candidate;
    pid_t probe = -1;
    bool verified = false;
};
} // namespace shin::observer
