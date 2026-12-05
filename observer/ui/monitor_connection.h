#pragma once

#include <chrono>
#include <string>
#include <utility>

namespace shin::ui {
class MonitorConnection {
public:
    using Clock = std::chrono::steady_clock;

    void received(Clock::time_point now) {
        last_response_ = now;
        failures_ = 0;
        status_ = Status::connected;
    }

    void failed(std::string code) {
        last_error_ = std::move(code);
        status_ = ++failures_ >= 3 ? Status::offline : Status::updating;
    }

    void check_freshness(Clock::time_point now) {
        if (connected() && now - last_response_ > std::chrono::seconds(6)) {
            status_ = Status::updating;
            last_error_ = "service-response-expired";
        }
    }

    bool connected() const { return status_ == Status::connected; }
    bool updating() const { return status_ == Status::updating; }
    Clock::time_point last_response() const { return last_response_; }
    unsigned consecutive_failures() const { return failures_; }
    const std::string& last_error() const { return last_error_; }

private:
    enum class Status { updating, connected, offline };
    Status status_ = Status::updating;
    Clock::time_point last_response_{};
    unsigned failures_ = 0;
    std::string last_error_;
};
} // namespace shin::ui
