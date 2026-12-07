#include "homebrew_service_handoff.h"
#include "shin/observer/local_package.h"
#include "shin/observer/local_service_platform.h"
#include <array>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace shin::observer {
namespace {
bool trusted(const fs::path& path, bool directory) {
    struct stat info{};
    return ::lstat(path.c_str(), &info) == 0 && (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode)) &&
        (info.st_uid == ::geteuid() || info.st_uid == 0) && !(info.st_mode & 06022);
}
pid_t probe_runtime(const fs::path& executable) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    int error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    for (int fd : {STDOUT_FILENO, STDERR_FILENO})
        if (!error) error = posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", O_WRONLY, 0);
    std::array<char*, 3> arguments{const_cast<char*>(executable.c_str()), const_cast<char*>("_verify-homebrew-runtime"), nullptr};
    std::array<char*, 2> environment{const_cast<char*>("LC_ALL=C"), nullptr};
    pid_t child = -1;
    if (!error) error = posix_spawn(&child, executable.c_str(), &actions, nullptr, arguments.data(), environment.data());
    posix_spawn_file_actions_destroy(&actions);
    return error ? -1 : child;
}
}

HomebrewServiceHandoff::HomebrewServiceHandoff(const fs::path& executable)
    : running_keg(package_payload_prefix(executable)), rack(running_keg.parent_path()), opt(SHIN_OBSERVER_HOMEBREW_PREFIX) {
    // A source build, a relocated payload or a manually selected old Cellar
    // binary cannot claim the lifecycle of another formula's running service.
    std::error_code error;
    if (fs::canonical(opt, error) == running_keg && rack.filename() == opt.filename() && trusted(rack, true)) {
        rack_identity = directory_identity(rack);
        running_identity = service_executable_identity(executable);
    }
}

HomebrewServiceHandoff::~HomebrewServiceHandoff() { discard_probe(); }

std::optional<HomebrewServiceHandoff::Candidate> HomebrewServiceHandoff::selected() const {
    try {
        if (rack_identity.empty() || !fs::is_symlink(fs::symlink_status(opt))) return std::nullopt;
        const auto keg = fs::canonical(opt);
        if (keg.parent_path() != rack) return std::nullopt;
        const auto binary = keg / "bin/shin-ce";
        const auto identity = service_executable_identity(binary);
        if (keg == running_keg && identity == running_identity) return std::nullopt;
        if (directory_identity(rack) != rack_identity || !trusted(rack, true) || !trusted(keg, true) ||
            !trusted(keg / "bin", true) || !trusted(binary, false) || ::access(binary.c_str(), X_OK) != 0)
            return std::nullopt;
        return Candidate{binary, identity};
    } catch (const std::exception&) {
        // An unlink/relink or a failed install can leave a brief gap in opt.
        return std::nullopt;
    }
}

void HomebrewServiceHandoff::discard_probe() noexcept {
    if (probe <= 0) return;
    ::kill(probe, SIGKILL);
    while (::waitpid(probe, nullptr, 0) < 0 && errno == EINTR) {}
    probe = -1;
}

bool HomebrewServiceHandoff::ready() {
    if (verified) return true;
    const auto now = Clock::now();
    if (now < next_check) return false;
    next_check = now + std::chrono::seconds(1);
    const auto current = selected();
    if (probe > 0 && current == candidate) {
        int status = 0;
        const auto waited = ::waitpid(probe, &status, WNOHANG);
        if (waited == probe) {
            probe = -1;
            verified = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (!verified) next_check = now + std::chrono::seconds(10);
            return verified;
        }
        if (waited < 0 && errno != EINTR) probe = -1;
        if (probe > 0 && now < probe_deadline) return false;
        discard_probe();
        next_check = now + std::chrono::seconds(10);
        return false;
    }
    discard_probe();
    candidate = current;
    if (candidate) {
        probe = probe_runtime(candidate->executable);
        probe_deadline = now + std::chrono::seconds(10);
        if (probe <= 0) next_check = probe_deadline;
    }
    return false;
}

void HomebrewServiceHandoff::apply(char** arguments) {
    if (verified && candidate && candidate == selected()) {
        // Keep the existing command, --home and environment. The candidate's
        // direct image path cannot be redirected by a later opt link change.
        auto* original = arguments[0];
        arguments[0] = const_cast<char*>(candidate->executable.c_str());
        ::execv(candidate->executable.c_str(), arguments);
        arguments[0] = original;
    }
    // Keep running this generation if Homebrew changed the selection while
    // the service drained, or if the OS refused to load the new image.
    verified = false;
    candidate.reset();
    next_check = Clock::now() + std::chrono::seconds(10);
}
} // namespace shin::observer
