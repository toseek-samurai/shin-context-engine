#pragma once
#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
namespace shin::observer {
// Only the input owner consumes bytes or dispatches queued messages. A slot
// release may race the transition into read(), so the wake must be durable.
class LocalStdin {
public:
    LocalStdin();
    ~LocalStdin();
    LocalStdin(const LocalStdin&) = delete;
    LocalStdin& operator=(const LocalStdin&) = delete;
    void wake() noexcept;
    std::optional<std::string> read(std::chrono::steady_clock::time_point deadline);
private:
#ifdef _WIN32
    void* event_ = nullptr;
#else
    int pipe_[2]{-1, -1};
#endif
};
bool local_stdout_write(std::string_view bytes, const std::atomic<bool>& running, std::chrono::steady_clock::time_point deadline);
}
