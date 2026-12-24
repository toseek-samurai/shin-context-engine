#include "context_internal.h"
#include "execution_io.h"

#ifdef _WIN32
#include "shin/windows/file.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace shin::context {
namespace {

#ifndef _WIN32
class Descriptor {
public:
    explicit Descriptor(int value) : value_(value) {}
    ~Descriptor() { if (value_ >= 0) ::close(value_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return value_; }
    void replace(int value) { if (value_ >= 0) ::close(value_); value_ = value; }
private:
    int value_;
};
#endif

[[noreturn]] void unavailable() {
    throw CliError("unsafe-execution-file", "filesystem",
                   "Execution input must be an accessible regular file without symlink components.",
                   1, false, "Review the explicitly selected local input path.");
}

std::string read_regular_file(const fs::path& root, const std::string& relative_path,
                              std::size_t maximum_bytes, bool source, [[maybe_unused]] int pinned = -1) {
    if (!profile_relative_path_valid(relative_path)) unavailable();
#ifdef _WIN32
    try {
        windows::ReadFile file(root / fs::path(std::u8string(relative_path.begin(), relative_path.end())));
        return file.read(maximum_bytes);
    } catch (const std::length_error&) {
        throw_usage_error("execution-input-too-large", "Execution input exceeds its byte budget.");
    } catch (const std::system_error& error) {
        if (source) throw_source_observation_error("read-source-content", error.code());
        unavailable();
    } catch (const std::exception&) { unavailable(); }
#else
    const auto io_failure = [source](int error) {
        if (source) throw_source_observation_error("read-source-content", {error, std::generic_category()});
        unavailable();
    };
    Descriptor directory(pinned < 0 ? ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1);
    int parent = pinned < 0 ? directory.get() : pinned;
    if (parent < 0) io_failure(errno);
    const fs::path relative(relative_path);
#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY)
    // Resolve every relative component under the pinned root in one syscall.
    // O_NOFOLLOW alone protects only the leaf. Never retry a refusal with it.
    Descriptor file(::openat(parent, relative_path.c_str(),
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK));
#else
    for (const fs::path& component : relative.parent_path()) {
        const int child = ::openat(parent, component.c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (child < 0) io_failure(errno);
        directory.replace(child);
        parent = child;
    }
    Descriptor file(::openat(parent, relative.filename().c_str(),
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
#endif
    struct stat status {};
    if (file.get() < 0 || ::fstat(file.get(), &status) != 0) io_failure(errno);
    if (!S_ISREG(status.st_mode) || status.st_size < 0) unavailable();
    if (static_cast<std::uintmax_t>(status.st_size) > maximum_bytes) {
        throw_usage_error("execution-input-too-large", "Execution input exceeds its byte budget.");
    }
    const fs::path path = root / relative;
    const FileMetadata before = file_metadata(path);
    if (before.device_id != static_cast<std::uint64_t>(status.st_dev) ||
        before.file_id != static_cast<std::uint64_t>(status.st_ino) ||
        before.byte_count != static_cast<std::uintmax_t>(status.st_size)) {
        throw_file_changed_during_verification(path);
    }
    std::string content;
    content.reserve(static_cast<std::size_t>(status.st_size));
    // Append exactly the bytes returned by read(), including short reads.
    std::array<char, 65536> buffer;
    for (;;) {
        const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) io_failure(errno);
        if (count == 0) break;
        if (static_cast<std::size_t>(count) > maximum_bytes - content.size()) {
            throw_usage_error("execution-input-too-large", "Execution input grew beyond its byte budget.");
        }
        content.append(buffer.data(), static_cast<std::size_t>(count));
    }
#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY) && defined(AT_SYMLINK_NOFOLLOW_ANY)
    // Darwin rejects an intermediate symlink and reports the link itself for
    // the leaf. Recheck the type and identity in either case, then fence the
    // original named path too (the pinned directory might have moved).
    struct stat after {};
    const bool unsafe = ::fstatat(parent, relative_path.c_str(), &after, AT_SYMLINK_NOFOLLOW_ANY) != 0 ||
        !S_ISREG(after.st_mode) || after.st_dev != status.st_dev || after.st_ino != status.st_ino;
#else
    const bool unsafe = profile_path_contains_symlink(root, relative_path);
#endif
    if (unsafe || file_metadata(path) != before ||
        content.size() != before.byte_count) {
        throw_file_changed_during_verification(path);
    }
    return content;
#endif
}

}  // namespace

struct SourceReadBatch::Directory {
    fs::path root;
    Purpose purpose;
#ifndef _WIN32
    Descriptor pin;
    struct stat identity {};

    Directory(const fs::path& path, Purpose mode)
        : root(path), purpose(mode), pin(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
        if (pin.get() < 0 || ::fstat(pin.get(), &identity) != 0) {
            if (purpose == Purpose::execution) unavailable();
            throw_source_observation_error("read-source-content", {errno, std::generic_category()});
        }
    }
    void verify() const {
        struct stat current {};
        if (::lstat(root.c_str(), &current) != 0) {
            if (purpose == Purpose::execution) unavailable();
            throw_source_observation_error("read-source-metadata", {errno, std::generic_category()});
        }
        if (!S_ISDIR(current.st_mode) || current.st_dev != identity.st_dev || current.st_ino != identity.st_ino)
            throw_source_changed_during_verification("verify-source-metadata");
    }
#else
    Directory(const fs::path& path, Purpose mode) : root(path), purpose(mode) {}
#endif
};

SourceReadBatch::SourceReadBatch(const fs::path& root, Purpose purpose)
    : directory_(std::make_unique<Directory>(root, purpose)) {}
SourceReadBatch::~SourceReadBatch() = default;

std::string SourceReadBatch::read(const std::string& path, std::size_t maximum_bytes) const {
    const bool observation = directory_->purpose == Purpose::observation;
#ifdef _WIN32
    return read_regular_file(directory_->root, path, maximum_bytes, observation);
#else
    directory_->verify();
    // A pinned directory does not grant continued permission to read it.
    if (::faccessat(directory_->pin.get(), ".", R_OK | X_OK, AT_EACCESS) != 0) {
        if (!observation) unavailable();
        throw_source_observation_error("read-source-content", {errno, std::generic_category()});
    }
    auto content = read_regular_file(directory_->root, path, maximum_bytes, observation, directory_->pin.get());
    directory_->verify();
    return content;
#endif
}

std::string read_execution_file(const fs::path& root, const std::string& relative_path, std::size_t maximum_bytes) {
    return read_regular_file(root, relative_path, maximum_bytes, false);
}

std::string read_bounded_source_file(const fs::path& root, const std::string& relative_path, std::size_t maximum_bytes) {
    return read_regular_file(root, relative_path, maximum_bytes, true);
}

std::string read_execution_report_file(const fs::path& path, std::size_t maximum_bytes) {
    const fs::path absolute = fs::absolute(path);
    std::error_code error;
    const fs::path parent = fs::canonical(absolute.parent_path(), error);
    if (error) unavailable();
    return read_execution_file(parent, absolute.filename().generic_string(), maximum_bytes);
}

}  // namespace shin::context
