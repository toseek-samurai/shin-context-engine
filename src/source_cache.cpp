#include "source_cache.h"
#include "changed_pages.h"
#include "context_internal.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#if defined(__APPLE__)
#include "private_clone_macos.h"
#elif defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

namespace shin::context {
namespace {
void checked(bool ok, const char* code = "source-cache-io") {
    if (!ok) throw CliError(code, "source-cache", "Private source cache is unavailable or unsafe.",
                            1, false, "Check the private cache directory; uncached source search remains available.");
}
struct Fd {
    int value = -1;
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { if (value >= 0) ::close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (value >= 0) ::close(value);
        value = std::exchange(other.value, -1);
        return *this;
    }
};
struct stat status(int fd) {
    struct stat s {};
    checked(::fstat(fd, &s) == 0);
    return s;
}
void private_file(const struct stat& s) {
    checked(S_ISREG(s.st_mode) && s.st_uid == ::geteuid() && (s.st_mode & 07777) == 0600 && s.st_nlink == 1,
            "source-cache-unsafe-file");
}
bool same(const struct stat& a, const struct stat& b) {
#if defined(__APPLE__)
    const auto am = a.st_mtimespec, bm = b.st_mtimespec, ac = a.st_ctimespec, bc = b.st_ctimespec;
#else
    const auto am = a.st_mtim, bm = b.st_mtim, ac = a.st_ctim, bc = b.st_ctim;
#endif
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size &&
        a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_nlink == b.st_nlink &&
        am.tv_sec == bm.tv_sec && am.tv_nsec == bm.tv_nsec && ac.tv_sec == bc.tv_sec && ac.tv_nsec == bc.tv_nsec;
}

// A cold or resized image takes the normal exclusive-create path. Never
// follow a link or patch the original. Both slots belong to the same locked
// cache directory, and only a new, private inode may be written.
Fd clone_image(int directory, const char* source, const char* pending, std::size_t size) {
#if defined(__APPLE__) || defined(FICLONE)
    Fd original(::openat(directory, source, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (original.value < 0) return Fd{};
    const auto before = status(original.value);
    private_file(before);
    if (before.st_size != static_cast<off_t>(size)) return Fd{};
#ifdef __APPLE__
    if (::fclonefileat(original.value, directory, pending, CLONE_NOOWNERCOPY)) return Fd{};
    Fd copy(::openat(directory, pending, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_EXLOCK));
    checked(copy.value >= 0);
#else
    Fd copy(::openat(directory, pending, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    checked(copy.value >= 0);
    if (::ioctl(copy.value, FICLONE, original.value)) {
        checked(::unlinkat(directory, pending, 0) == 0);
        return Fd{};
    }
#endif
    const auto info = status(copy.value);
    private_file(info);
    checked(info.st_dev == before.st_dev && info.st_ino != before.st_ino && info.st_size == before.st_size,
            "source-cache-file-changed");
    return copy;
#else
    (void)directory; (void)source; (void)pending; (void)size;
    return Fd{};
#endif
}

// Never lend SQLite a descriptor for the published inode. The reader has
// no writable path and never creates or consumes the writer's pending slot.
Fd private_reader_file(int source, int directory) {
#if defined(__APPLE__)
    (void)directory;
    return Fd(private_reader_clone(source, [] { checked(false, "source-cache-file-changed"); }));
#elif defined(FICLONE) && defined(O_TMPFILE)
    Fd copy(::openat(directory, ".", O_RDWR | O_CLOEXEC | O_TMPFILE | O_EXCL, 0600));
    if (copy.value < 0 || ::ioctl(copy.value, FICLONE, source)) return Fd{};
    return copy;
#else
    (void)source; (void)directory;
    return Fd{};
#endif
}

void read_range(int fd, std::size_t length, std::size_t offset, std::span<char> buffer) {
    checked(offset <= length && buffer.size() <= length - offset);
    while (!buffer.empty()) {
        const auto count = ::pread(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        checked(count > 0, "source-cache-file-changed");
        offset += static_cast<std::size_t>(count);
        buffer = buffer.subspan(static_cast<std::size_t>(count));
    }
}

void write_range(int fd, std::size_t offset, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto count = ::pwrite(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        checked(count > 0);
        offset += static_cast<std::size_t>(count);
        bytes.remove_prefix(static_cast<std::size_t>(count));
    }
}
Fd directory_at(const fs::path& path) {
    checked(path.is_absolute() && path.lexically_normal() == path, "source-cache-invalid-directory");
    Fd fd(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    checked(fd.value >= 0);
    for (const auto& part : path.relative_path()) {
        Fd child(::openat(fd.value, part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        checked(child.value >= 0, "source-cache-invalid-directory");
        fd = std::move(child);
    }
    return fd;
}
}

struct SourceCache::Impl {
    Impl(const fs::path& path, const std::string& key, Open mode) : path(path) {
        checked(!path.filename().empty() && key.size() == 16 &&
                key.find_first_not_of("0123456789abcdef") == std::string::npos, "source-cache-invalid-directory");
        const auto parent = directory_at(path.parent_path());
        if (mode != Open::existing)
            checked(::mkdirat(parent.value, path.filename().c_str(), 0700) == 0 || errno == EEXIST);
        directory = directory_at(path);
        const auto s = status(directory.value);
        checked(s.st_uid == ::geteuid() && (s.st_mode & 07777) == 0700, "source-cache-invalid-directory");
        name = key + ".sqlite";
        pending = key + ".pending";
        const int access = mode == Open::existing ? O_RDONLY : O_RDWR | O_CREAT;
        lock = Fd(::openat(directory.value, (key + ".lock").c_str(),
                          access | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
        checked(lock.value >= 0);
        private_file(status(lock.value));
        while (::flock(lock.value, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EINTR) continue;
            checked(false, errno == EWOULDBLOCK ? "source-cache-busy" : "source-cache-io");
        }
        verify_directory();
        if (mode == Open::recover) {
            check_name(pending);
            checked(::unlinkat(directory.value, pending.c_str(), 0) == 0 || errno == ENOENT);
        }
    }
    void verify_directory() const {
        const auto current = directory_at(path);
        const auto a = status(directory.value), b = status(current.value);
        checked(a.st_dev == b.st_dev && a.st_ino == b.st_ino && b.st_uid == ::geteuid() &&
                (b.st_mode & 07777) == 0700, "source-cache-directory-changed");
        struct stat named {};
        const auto lock_name = name.substr(0, 16) + ".lock";
        checked(::fstatat(directory.value, lock_name.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
                same(status(lock.value), named), "source-cache-lock-changed");
    }
    void check_name(const std::string& file) const {
        struct stat s {};
        if (::fstatat(directory.value, file.c_str(), &s, AT_SYMLINK_NOFOLLOW) == 0) private_file(s);
        else checked(errno == ENOENT);
    }
    template<class Visit> bool visit_image(const Visit& visit) const {
        verify_directory();
        Fd file(::openat(directory.value, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (file.value < 0) { checked(errno == ENOENT); return false; }
        const auto before = status(file.value);
        private_file(before);
        if (before.st_size < 0 || static_cast<std::uintmax_t>(before.st_size) > maximum_bytes) return false;
        visit(file.value, static_cast<std::size_t>(before.st_size));
        struct stat named {};
        checked(::fstatat(directory.value, name.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
                same(before, status(file.value)) && same(before, named), "source-cache-file-changed");
        verify_directory();
        return true;
    }
    fs::path path;
    std::string name, pending;
    Fd directory, lock;
};
SourceCache::SourceCache(const fs::path& directory, const std::string& key, Open mode)
    : read_only_(mode == Open::existing), impl_(std::make_unique<Impl>(directory, key, mode)) {}
SourceCache::~SourceCache() = default;

bool SourceCache::read_image(const ReadImage& visit) const {
    return impl_->visit_image([&](int fd, std::size_t length) {
        visit(length, [=](std::size_t offset, std::span<char> buffer) { read_range(fd, length, offset, buffer); });
    });
}

std::optional<SourceCache::ReaderImage> SourceCache::clone_for_reader(SteadyClock::time_point deadline) const {
    std::optional<ReaderImage> result;
    impl_->visit_image([&](int fd, std::size_t length) {
        if (length < 8 * 1024 * 1024 || SteadyClock::now() >= deadline) return;
        auto copy = private_reader_file(fd, impl_->directory.value);
        if (copy.value < 0) return;
        const auto original = status(fd);
        const auto info = status(copy.value);
        checked(S_ISREG(info.st_mode) && info.st_uid == ::geteuid() && (info.st_mode & 07777) == 0600 &&
                info.st_nlink == 0 && info.st_dev == original.st_dev && info.st_ino != original.st_ino &&
                info.st_size == original.st_size, "source-cache-file-changed");
        // Check the detached file against the pinned original before allowing
        // any SQL. In particular a newly opened clone is not proof of identity.
        constexpr std::size_t block = 64 * 1024;
        auto bytes = std::make_unique_for_overwrite<char[]>(2 * block);
        for (std::size_t at = 0; at < length; at += block) {
            if (SteadyClock::now() >= deadline) return;
            const auto n = std::min(block, length - at);
            read_range(fd, length, at, {bytes.get(), n});
            read_range(copy.value, length, at, {bytes.get() + block, n});
            checked(!std::memcmp(bytes.get(), bytes.get() + block, n), "source-cache-file-changed");
        }
        checked(same(info, status(copy.value)), "source-cache-file-changed");
        result = ReaderImage{length, [file = std::make_shared<Fd>(std::move(copy)), length]
            (std::size_t offset, std::span<char> buffer) { read_range(file->value, length, offset, buffer); }};
    });
    return result;
}

void SourceCache::save_image(std::size_t size, const WriteImage& produce, Update* update) const {
    checked(!read_only_);
    checked(size <= maximum_bytes);
    impl_->verify_directory();
    impl_->check_name(impl_->name);
    impl_->check_name(impl_->pending);
    // Only our fixed pending slot is recoverable. Unknown files are untouched.
    checked(::unlinkat(impl_->directory.value, impl_->pending.c_str(), 0) == 0 || errno == ENOENT);
    Fd file;
    if (update && size >= 1024 * 1024)
        file = clone_image(impl_->directory.value, impl_->name.c_str(), impl_->pending.c_str(), size);
    const bool cloned = file.value >= 0;
    if (!cloned) file = Fd(::openat(impl_->directory.value, impl_->pending.c_str(),
                                   O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    checked(file.value >= 0);
    private_file(status(file.value));
    constexpr std::size_t window = 64 * 1024;
    auto buffer = cloned ? std::make_unique_for_overwrite<char[]>(window) : nullptr;
    std::size_t remaining = size, retained = 0;
    produce([&](std::string_view bytes) {
        checked(bytes.size() <= remaining);
        auto position = size - remaining;
        if (!cloned) {
            write_range(file.value, position, bytes);
            remaining -= bytes.size();
            return;
        }
        while (!bytes.empty()) {
            const auto chunk = bytes.substr(0, window);
            ssize_t count;
            do {
                count = ::pread(file.value, buffer.get(), chunk.size(), static_cast<off_t>(position));
            } while (count < 0 && errno == EINTR);
            checked(count == static_cast<ssize_t>(chunk.size()), "source-cache-file-changed");
            retained += patch_changed_pages({buffer.get(), chunk.size()}, chunk,
                [&](std::size_t at, std::string_view changed) { write_range(file.value, position + at, changed); });
            bytes.remove_prefix(chunk.size());
            position += chunk.size();
            remaining -= chunk.size();
        }
    });
    checked(remaining == 0 && status(file.value).st_size == static_cast<off_t>(size));
    checked(::fsync(file.value) == 0);
    impl_->verify_directory();
    impl_->check_name(impl_->name);
    struct stat named {};
    const auto completed = status(file.value);
    private_file(completed);
    checked(::fstatat(impl_->directory.value, impl_->pending.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
            same(completed, named), "source-cache-file-changed");
    checked(::renameat(impl_->directory.value, impl_->pending.c_str(),
                       impl_->directory.value, impl_->name.c_str()) == 0);
    checked(::fsync(impl_->directory.value) == 0);
    impl_->verify_directory();
    if (update) *update = {size, retained};
}
}
