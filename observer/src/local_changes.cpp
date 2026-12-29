#include "shin/observer/local_changes.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <utility>

#if defined(_WIN32)
#include "shin/windows/changes.h"
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <future>
#include <sys/stat.h>
#elif defined(__linux__)
#include <array>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#endif

namespace shin::observer {
namespace {
constexpr std::size_t maximum_watches = 32768;
constexpr std::size_t maximum_depth = 256;
#ifdef __APPLE__
constexpr std::chrono::milliseconds membership_wait{20};
using DrainStage = std::atomic<const char*>;
#endif
constexpr std::size_t maximum_path_bytes = 4096;
#if !defined(_WIN32)
constexpr std::size_t maximum_event_bytes = 4U * 1024U * 1024U;

bool within(const fs::path& path, const fs::path& root) {
    const auto mismatch = std::mismatch(root.begin(), root.end(), path.begin(), path.end());
    return mismatch.first == root.end();
}
#endif

void require_directory(const fs::path& path) {
    fs::path component;
    std::size_t depth = 0;
    for (const auto& part : path) {
        if (++depth > maximum_depth) throw Error("change-monitor-limit", "Monitor path depth exceeded");
        component /= part;
        if (!fs::is_directory(fs::symlink_status(component))) {
            throw Error("change-monitor-setup", "Monitor roots must be existing non-symlink directories");
        }
    }
}

#if defined(__linux__)
class Descriptor {
public:
    explicit Descriptor(int value) : value_(value) {
        if (value_ < 0) throw Error("change-monitor-setup", "Cannot open monitor directory");
    }
    ~Descriptor() { if (value_ >= 0) ::close(value_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return value_; }
    int release() { return std::exchange(value_, -1); }
    void reset(int value) { if (value_ >= 0) ::close(value_); value_ = value; }
private:
    int value_;
};

int open_directory(const fs::path& path) {
    Descriptor current(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (const auto& part : path.relative_path()) {
        Descriptor next(::openat(current.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        current.reset(next.release());
    }
    return current.release();
}
#endif
} // namespace

class LocalChanges::Impl {
public:
    Impl(std::vector<fs::path> input, std::function<bool(const fs::path&, bool)> predicate, std::function<void()> wake)
        : roots(std::move(input)), relevant(std::move(predicate)), notify(std::move(wake)) {
        if (roots.empty() || roots.size() > maximum_watches || !relevant) {
            throw Error("change-monitor-invalid", "Monitor requires bounded roots and a predicate");
        }
    }

    bool deliver(const fs::path& path, bool directory) {
        if (!relevant(path, directory)) return false;
        if (on_event) on_event(path, directory);
        changed();
        return true;
    }

    void changed() noexcept {
        if (serial.fetch_add(1, std::memory_order_acq_rel) == std::numeric_limits<std::uint64_t>::max()) {
            failure.store("event-token-overflow", std::memory_order_release);
            good.store(false, std::memory_order_release);
        }
        try { if (notify) notify(); }
        catch (...) {
            auto previous = failure.load(std::memory_order_acquire);
            if (*previous == '\0') failure.compare_exchange_strong(previous, "event-notification-failed", std::memory_order_acq_rel);
            good.store(false, std::memory_order_release);
        }
    }

    void failed(const char* reason = "native-monitor-failed") noexcept {
        auto previous = failure.load(std::memory_order_acquire);
        if (*previous == '\0') failure.compare_exchange_strong(previous, reason, std::memory_order_acq_rel);
        changed();
        // Publish the invalidated token before unhealthy becomes observable.
        // A reader that acquires false health must not retain the old token.
        good.store(false, std::memory_order_release);
    }

    void start(std::vector<fs::path> stream_roots, [[maybe_unused]] Start mode) noexcept {
        try {
            for (auto& root : roots) {
                root = fs::absolute(root).lexically_normal();
                if (root != root.root_path() && root.filename().empty()) root = root.parent_path();
                if (root.native().size() > maximum_path_bytes || root.native().find('\0') != std::string::npos) {
                    throw Error("change-monitor-limit", "Monitor root path exceeded its bound");
                }
                require_directory(root);
            }
            std::sort(roots.begin(), roots.end());
            roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
#ifdef __APPLE__
            start_native(std::move(stream_roots), mode);
#else
            (void)stream_roots;
            start_native();
#endif
        } catch (...) {
            failed("native-setup-failed");
        }
    }

    std::vector<fs::path> roots;
    std::function<bool(const fs::path&, bool)> relevant;
    std::function<void()> notify;
    Event on_event;
    std::atomic<std::uint64_t> serial{0};
    std::atomic<bool> good{true};
    std::atomic<const char*> failure{""};
    std::mutex delivery;

#if defined(_WIN32)
    std::unique_ptr<windows::DirectoryChanges> native;
    void start_native() {
        native = std::make_unique<windows::DirectoryChanges>(roots,
            [this](const fs::path& path, bool directory) { deliver(path, directory); },
            [this] { failed(); });
    }
    void flush() { if (native) native->flush(); }
#elif defined(__APPLE__)
    struct Subscriber { std::mutex gate; Impl* owner = nullptr; };
    struct MacStream;
    std::shared_ptr<MacStream> native;
    std::shared_ptr<Subscriber> subscription;

    static void callback(ConstFSEventStreamRef, void* context, std::size_t count, void* paths,
                         const FSEventStreamEventFlags flags[], const FSEventStreamEventId[]) noexcept {
        auto& self = *static_cast<Impl*>(context);
        try {
            if (count > maximum_watches) { self.failed("event-batch-overflow"); return; }
            auto names = static_cast<char**>(paths);
            std::size_t bytes = 0;
            for (std::size_t i = 0; i < count; ++i) {
                const auto flag = flags[i];
                if (flag & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped |
                            kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) {
                    self.failed(flag & kFSEventStreamEventFlagRootChanged ? "root-changed" : "events-lost");
                    continue;
                }
                if (flag & kFSEventStreamEventFlagHistoryDone) continue;
                const auto length = ::strnlen(names[i], maximum_path_bytes + 1);
                bytes += length;
                if (length > maximum_path_bytes || bytes > maximum_event_bytes) { self.failed("event-byte-budget"); return; }
                const fs::path path = fs::path(std::string(names[i], length)).lexically_normal();
                if (!path.is_absolute()) { self.failed(); continue; }
                const bool directory = (flag & (kFSEventStreamEventFlagItemIsDir |
                    kFSEventStreamEventFlagMustScanSubDirs)) ||
                    !(flag & (kFSEventStreamEventFlagItemIsFile | kFSEventStreamEventFlagItemIsSymlink));
                const bool lost_volume = flag & (kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount);
                for (const auto& root : self.roots) {
                    if (within(path, root)) {
                        if (lost_volume) self.failed("volume-changed");
                        else self.deliver(path, directory);
                        break;
                    }
                    if (directory && within(root, path)) {
                        if (lost_volume) self.failed("volume-changed");
                        else self.deliver(root, true);
                    }
                }
            }
        } catch (...) { self.failed("event-callback-failed"); }
    }

    struct MacStream {
        explicit MacStream(std::vector<fs::path> paths) : roots(std::move(paths)) {}
        const std::vector<fs::path> roots;
        std::vector<std::pair<dev_t, ino_t>> identities;
        FSEventStreamRef stream = nullptr;
        dispatch_queue_t queue = nullptr;
        bool started = false;
        std::atomic<bool> reusable{true};
        // An upstream loss invalidates every subscription before delivery
        // enters the first predicate or notification. A local predicate error
        // or the replacement of one logical subdirectory stays local.
        std::atomic<const char*> loss{nullptr};
        std::mutex delivery, subscribers_mutex;
        std::atomic_flag pending_hint = ATOMIC_FLAG_INIT;
        std::vector<std::shared_ptr<Subscriber>> subscribers;

        void invalidate(const char* reason) noexcept {
            reusable.store(false, std::memory_order_release);
            const char* expected = nullptr;
            loss.compare_exchange_strong(expected, reason, std::memory_order_release);
        }

        static void fence(void*) {}
        static void callback(ConstFSEventStreamRef stream, void* context, std::size_t count, void* paths,
                             const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) noexcept {
            auto& self = *static_cast<MacStream*>(context);
            try {
                // A root/loss event can arrive before the first subscription.
                // Such a stream must never be handed to a fresh logical monitor.
                if (count > maximum_watches) self.invalidate("event-batch-overflow");
                else {
                    auto names = static_cast<char**>(paths);
                    std::size_t bytes = 0;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto flag = flags[i];
                        if (flag & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped |
                                    kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) {
                            self.invalidate(flag & kFSEventStreamEventFlagRootChanged ? "root-changed" : "events-lost");
                            break;
                        }
                        if (flag & kFSEventStreamEventFlagHistoryDone) continue;
                        const auto length = ::strnlen(names[i], maximum_path_bytes + 1);
                        bytes += length;
                        if (length > maximum_path_bytes || bytes > maximum_event_bytes || names[i][0] != '/') {
                            self.invalidate("event-byte-budget");
                            break;
                        }
                        if (flag & (kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) {
                            const auto path = fs::path(std::string(names[i], length)).lexically_normal();
                            if (std::any_of(self.roots.begin(), self.roots.end(), [&](const auto& root) {
                                    return within(path, root) || within(root, path);
                                })) self.reusable.store(false, std::memory_order_release);
                        }
                    }
                }
                std::vector<std::shared_ptr<Subscriber>> targets;
                { std::lock_guard lock(self.subscribers_mutex); targets = self.subscribers; }
                for (const auto& target : targets) {
                    // Teardown waits for this subscriber's active delivery;
                    // predicates run without the shared registry lock.
                    std::lock_guard lock(target->gate);
                    if (!target->owner) continue;
                    Impl::callback(stream, target->owner, count, paths, flags, ids);
                    if (!target->owner->good.load(std::memory_order_acquire))
                        self.reusable.store(false, std::memory_order_release);
                }
            } catch (...) {
                self.invalidate("event-callback-failed");
                std::lock_guard lock(self.subscribers_mutex);
                for (const auto& target : self.subscribers) {
                    std::lock_guard gate(target->gate);
                    if (target->owner) target->owner->failed("event-callback-failed");
                }
            }
        }

        std::shared_ptr<Subscriber> subscribe(Impl* owner) {
            auto target = std::make_shared<Subscriber>(); target->owner = owner;
            { std::lock_guard lock(subscribers_mutex);
              if (subscribers.size() >= maximum_watches)
                  throw Error("change-monitor-limit", "Monitor subscriber bound exceeded");
              subscribers.push_back(target); }
            if (!reusable.load(std::memory_order_acquire)) owner->failed();
            return target;
        }
        void unsubscribe(const std::shared_ptr<Subscriber>& target) {
            { std::lock_guard lock(target->gate); target->owner = nullptr; }
            std::lock_guard lock(subscribers_mutex);
            std::erase(subscribers, target);
        }

        // WatchRoot notifications can still be waiting behind a subscriber.
        // A new directory at the same path must not inherit this stream.
        bool verify_roots() noexcept {
            for (std::size_t i = 0; i < roots.size(); ++i) {
                struct stat st{};
                if (::lstat(roots[i].c_str(), &st) || !S_ISDIR(st.st_mode) ||
                    st.st_dev != identities[i].first || st.st_ino != identities[i].second) {
                    invalidate("root-changed");
                    return false;
                }
            }
            return true;
        }

        void start() {
            std::vector<std::string> names;
            for (const auto& root : roots) {
                names.push_back(root.string());
                struct stat st{};
                if (::lstat(root.c_str(), &st) || !S_ISDIR(st.st_mode)) {
                    throw Error("change-monitor-setup", "Cannot identify monitor root");
                }
                identities.emplace_back(st.st_dev, st.st_ino);
            }
            queue = dispatch_queue_create("shin.observer.local-changes", DISPATCH_QUEUE_SERIAL);
            if (!queue) throw Error("change-monitor-setup", "Cannot create monitor dispatch queue");
            dispatch_queue_set_specific(queue, this, this, nullptr);
            auto paths = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
            if (!paths) throw Error("change-monitor-setup", "Cannot allocate monitor roots");
            for (const auto& name : names) {
                auto path = CFStringCreateWithFileSystemRepresentation(nullptr, name.c_str());
                if (!path) {
                    CFRelease(paths);
                    throw Error("change-monitor-setup", "Cannot encode monitor root");
                }
                CFArrayAppendValue(paths, path);
                CFRelease(path);
            }
            FSEventStreamContext context{0, this, nullptr, nullptr, nullptr};
            stream = FSEventStreamCreate(nullptr, callback, &context, paths, kFSEventStreamEventIdSinceNow,
                0.020, kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                       kFSEventStreamCreateFlagWatchRoot);
            CFRelease(paths);
            if (!stream) throw Error("change-monitor-setup", "Cannot create native event stream");
            FSEventStreamSetDispatchQueue(stream, queue);
            started = FSEventStreamStart(stream);
            if (!started) throw Error("change-monitor-setup", "Cannot start native event stream");
            for (const auto& root : roots) require_directory(root);
            if (!verify_roots()) throw Error("change-monitor-setup", "Monitor root changed during stream setup");
        }

        bool flush(FlushTiming* timing = nullptr, DrainStage* stage = nullptr) {
            if (queue && dispatch_get_specific(this)) {
                throw Error("change-monitor-reentrant", "Cannot flush from the monitor predicate");
            }
            using Clock = std::chrono::steady_clock;
            const auto start = timing ? Clock::now() : Clock::time_point{};
            if (stage) stage->store("serialization", std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(delivery);
            if (started) {
                if (!stream || !queue) { reusable.store(false, std::memory_order_release); return false; }
                const auto acquired = timing ? Clock::now() : Clock::time_point{};
                if (stage) stage->store("native", std::memory_order_relaxed);
                FSEventStreamFlushSync(stream);
                const auto flushed = timing ? Clock::now() : Clock::time_point{};
                if (stage) stage->store("callbacks", std::memory_order_relaxed);
                dispatch_sync_f(queue, nullptr, fence);
                if (stage) stage->store("completion", std::memory_order_relaxed);
                if (timing) {
                    using Milliseconds = std::chrono::duration<double, std::milli>;
                    timing->serialized_ms = Milliseconds(acquired - start).count();
                    timing->native_ms = Milliseconds(flushed - acquired).count();
                    timing->callbacks_ms = Milliseconds(Clock::now() - flushed).count();
                }
            }
            return started;
        }

        ~MacStream() {
            if (stream) {
                if (started) FSEventStreamStop(stream);
                FSEventStreamInvalidate(stream);
                dispatch_sync_f(queue, nullptr, fence);
                FSEventStreamRelease(stream);
            }
            if (queue) dispatch_release(queue);
        }
    };

    template<class Task>
    static void dispatch_task(std::unique_ptr<Task> task) {
        dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), task.release(),
            [](void* context) {
                std::unique_ptr<Task> run(static_cast<Task*>(context));
                (*run)();
            });
    }

    static std::shared_ptr<MacStream> open_stream(const std::vector<fs::path>& paths, Start mode) {
        const auto open = [](const auto& roots) {
            auto created = std::make_shared<MacStream>(roots);
            created->start();
            return created;
        };
        if (mode == Start::required) return open(paths);
        // FSEventStreamStart can queue behind a slow flush on another stream.
        // Limit speculative native setup to one operation per process. A late
        // result owns only its paths and stream, never a subscriber or the pool.
        static std::atomic_flag opening = ATOMIC_FLAG_INIT;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        using Open = std::packaged_task<std::shared_ptr<MacStream>()>;
        auto task = std::make_unique<Open>([paths, open] {
            struct Reset { ~Reset() { opening.clear(std::memory_order_release); } } reset;
            return open(paths);
        });
        auto done = task->get_future();
        if (opening.test_and_set(std::memory_order_acquire)) return {};
        dispatch_task(std::move(task));
        if (done.wait_until(deadline) != std::future_status::ready) return {};
        return done.get();
    }

    static std::shared_ptr<MacStream> shared_stream(const std::vector<fs::path>& paths, Start mode) {
        static std::mutex pool_mutex;
        static std::map<std::vector<fs::path>, std::weak_ptr<MacStream>> pool;
        std::shared_ptr<MacStream> existing;
        {
            std::lock_guard lock(pool_mutex);
            std::erase_if(pool, [](const auto& entry) { return entry.second.expired(); });
            const auto found = pool.find(paths);
            if (found != pool.end()) existing = found->second.lock();
        }
        if (existing && existing->reusable.load(std::memory_order_acquire) && existing->verify_roots())
            return existing;
        auto created = open_stream(paths, mode);
        if (!created) return {};
        std::shared_ptr<MacStream> raced, selected;
        {
            std::lock_guard lock(pool_mutex);
            raced = pool[paths].lock();
            if (raced && raced->reusable.load(std::memory_order_acquire)) selected = raced;
            else { pool[paths] = created; selected = created; }
        }
        // Discard a concurrent redundant stream outside the registry lock:
        // its queue may be finishing a predicate that creates another monitor.
        return selected;
    }

    std::vector<std::pair<dev_t, ino_t>> identities;
    void start_native(std::vector<fs::path> upstream, Start mode) {
        if (!upstream.empty() && upstream != roots) {
            for (const auto& path : upstream) {
                if (path == path.root_path() || !path.is_absolute() || path != path.lexically_normal() ||
                    std::none_of(roots.begin(), roots.end(), [&](const auto& root) { return within(root, path); }))
                    throw Error("change-monitor-setup", "Unrelated native stream root");
            }
            for (const auto& root : roots) {
                if (std::none_of(upstream.begin(), upstream.end(), [&](const auto& path) {
                        return within(root, path);
                    })) throw Error("change-monitor-setup", "Native stream does not cover a monitor root");
                struct stat status{};
                if (::lstat(root.c_str(), &status) || !S_ISDIR(status.st_mode))
                    throw Error("change-monitor-setup", "Cannot identify a logical monitor root");
                identities.emplace_back(status.st_dev, status.st_ino);
            }
        }
        native = shared_stream(upstream.empty() ? roots : upstream, mode);
        if (!native) { failed("native-start-deferred"); return; }
        subscription = native->subscribe(this);
        verify_roots();
    }
    void verify_roots() {
        if (native && !native->verify_roots()) {
            failed("root-changed");
            return;
        }
        for (std::size_t i = 0; i < identities.size(); ++i) {
            struct stat status{};
            if (::lstat(roots[i].c_str(), &status) || !S_ISDIR(status.st_mode) ||
                status.st_dev != identities[i].first || status.st_ino != identities[i].second) {
                failed("root-changed");
                return;
            }
        }
    }
    void flush(FlushTiming* timing) {
        if (native && !native->flush(timing)) failed();
        if (good.load(std::memory_order_acquire)) verify_roots();
    }
    Membership flush_for_membership(std::chrono::milliseconds wait, FlushTiming* timing = nullptr,
                                    std::shared_ptr<DrainStage> stage = {}) {
        if (!native || !good.load(std::memory_order_acquire) || dispatch_get_specific(native.get()))
            return Membership::unavailable;
        if (native->pending_hint.test(std::memory_order_acquire)) return Membership::pending;
        // The OS can block a synchronous drain behind unrelated work. Use at
        // most one optional drain per shared stream, never on its callback
        // queue. The task owns only the native stream, not any subscriber.
        const auto deadline = std::chrono::steady_clock::now() + wait;
        // A delayed drain can outlive both the request and its subscriber.
        // Keep timing storage in the task, never borrow the caller's buffer.
        using Drain = std::packaged_task<std::pair<bool, FlushTiming>()>;
        auto task = std::make_unique<Drain>([stream = native, measure = timing != nullptr, stage] {
            struct Reset {
                std::atomic_flag& flag;
                ~Reset() { flag.clear(std::memory_order_release); }
            } reset{stream->pending_hint};
            FlushTiming measured;
            const bool completed = stream->flush(measure ? &measured : nullptr, stage.get());
            return std::pair{completed, measured};
        });
        auto done = task->get_future();
        if (native->pending_hint.test_and_set(std::memory_order_acquire)) return Membership::pending;
        dispatch_task(std::move(task));
        if (done.wait_until(deadline) != std::future_status::ready) {
            if (timing && stage) timing->waiting_on = stage->load(std::memory_order_relaxed);
            return Membership::timed_out;
        }
        const auto [completed, measured] = done.get();
        if (!completed) return Membership::unavailable;
        if (timing) *timing = measured;
        verify_roots();
        return Membership::quiet;
    }
    ~Impl() { if (native && subscription) native->unsubscribe(subscription); }

#elif defined(__linux__)
    struct Watch { fs::path path; bool root; bool subtree; };
    int events = -1;
    int wake = -1;
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::unordered_map<int, Watch> watches;
    std::unordered_set<int> retired;

    void add_tree(const fs::path& path, bool root) {
        Descriptor directory(open_directory(path));
        std::size_t entries = 0;
        walk(directory.get(), path, root, 0, entries);
        Descriptor current(open_directory(path));
        struct stat before{}, after{};
        if (::fstat(directory.get(), &before) != 0 || ::fstat(current.get(), &after) != 0 ||
            before.st_dev != after.st_dev || before.st_ino != after.st_ino) {
            throw Error("change-monitor-setup", "Monitor directory changed during setup");
        }
    }

    bool add_watch(int descriptor, const fs::path& path, bool root, bool subtree) {
        if (path.native().size() > maximum_path_bytes) {
            throw Error("change-monitor-limit", "Monitor directory watch bound exceeded");
        }
        // /proc is only an alias to an already O_NOFOLLOW-pinned directory. No
        // source symlinks are followed, including during concurrent replacement.
        const auto pinned = "/proc/self/fd/" + std::to_string(descriptor);
        const auto mask = IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_MASK_ADD |
            (subtree ? IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
                       IN_MOVED_FROM | IN_MOVED_TO : 0U);
        const int watch = ::inotify_add_watch(events, pinned.c_str(), mask);
        if (watch < 0 || retired.count(watch)) {
            throw Error("change-monitor-setup", "Cannot install unambiguous native directory watch");
        }
        const auto found = watches.find(watch);
        if (found != watches.end()) {
            if (found->second.path != path) throw Error("change-monitor-setup", "Aliased monitor directories");
            found->second.root = found->second.root || root;
            const bool new_subtree = subtree && !found->second.subtree;
            found->second.subtree = found->second.subtree || subtree;
            return new_subtree;
        }
        if (watches.size() + retired.size() >= maximum_watches) {
            ::inotify_rm_watch(events, watch);
            throw Error("change-monitor-limit", "Monitor directory watch bound exceeded");
        }
        watches.emplace(watch, Watch{path, root, subtree});
        return subtree;
    }

    void walk(int descriptor, const fs::path& path, bool root, std::size_t depth, std::size_t& entries) {
        if (depth > maximum_depth) throw Error("change-monitor-limit", "Monitor recursion bound exceeded");
        if (!add_watch(descriptor, path, root, true)) return;
        if (!relevant(path, true)) return;
        Descriptor duplicate(::fcntl(descriptor, F_DUPFD_CLOEXEC, 0));
        DIR* raw = ::fdopendir(duplicate.get());
        if (!raw) throw Error("change-monitor-setup", "Cannot enumerate monitor directory");
        duplicate.release();
        std::unique_ptr<DIR, int(*)(DIR*)> directory(raw, ::closedir);
        while (true) {
            errno = 0;
            auto* entry = ::readdir(directory.get());
            if (!entry) {
                if (errno) throw Error("change-monitor-setup", "Cannot read monitor directory");
                break;
            }
            if (++entries > 1024U * 1024U) throw Error("change-monitor-limit", "Monitor enumeration bound exceeded");
            if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
            struct stat status{};
            if (::fstatat(descriptor, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
                throw Error("change-monitor-setup", "Cannot inspect monitor entry");
            }
            if (!S_ISDIR(status.st_mode)) continue;
            const auto child_path = path / entry->d_name;
            if (!relevant(child_path, true)) continue;
            Descriptor child(::openat(descriptor, entry->d_name,
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            walk(child.get(), child_path, false, depth + 1, entries);
        }
    }

    void remove_tree(const fs::path& path) {
        for (auto it = watches.begin(); it != watches.end();) {
            if (!within(it->second.path, path)) { ++it; continue; }
            if (it->second.root) failed("root-changed");
            const int watch = it->first;
            if (::inotify_rm_watch(events, watch) != 0 && errno != EINVAL) failed();
            retired.insert(watch);
            it = watches.erase(it);
        }
    }

    void event(const inotify_event& entry, const char* name) {
        if (entry.mask & IN_Q_OVERFLOW) { failed("events-lost"); return; }
        if (retired.count(entry.wd)) {
            if (entry.mask & IN_IGNORED) retired.erase(entry.wd);
            return;
        }
        auto found = watches.find(entry.wd);
        if (found == watches.end()) { failed(); return; }
        const Watch watch = found->second;
        if (entry.mask & IN_UNMOUNT) { failed("volume-changed"); return; }
        if (entry.mask & IN_IGNORED) { failed(); watches.erase(found); return; }
        if (entry.mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
            if (watch.root) { failed(); return; }
            deliver(watch.path, true);
            remove_tree(watch.path);
            return;
        }
        if (!watch.subtree) return;
        const auto path = entry.len ? watch.path / name : watch.path;
        if (path.native().size() > maximum_path_bytes) { failed(); return; }
        const bool directory = !entry.len || (entry.mask & IN_ISDIR);
        const bool accepted = deliver(path, directory);
        if (directory && (entry.mask & (IN_DELETE | IN_MOVED_FROM))) remove_tree(path);
        if (directory && accepted && (entry.mask & (IN_CREATE | IN_MOVED_TO))) {
            // Bracket watch installation: qualification crossing the unwatched
            // interval must see the second invalidation, even if files preexist.
            add_tree(path, false);
            changed();
        }
    }

    void drain() noexcept {
        try {
            alignas(inotify_event) std::array<char, 64U * 1024U> buffer{};
            std::size_t bytes = 0;
            while (good.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire)) {
                const auto count = ::read(events, buffer.data(), buffer.size());
                if (count < 0 && errno == EINTR) continue;
                if (count < 0 && errno == EAGAIN) return;
                if (count <= 0) { failed(); return; }
                bytes += static_cast<std::size_t>(count);
                if (bytes > maximum_event_bytes) { failed(); return; }
                std::size_t offset = 0;
                while (offset < static_cast<std::size_t>(count)) {
                    const auto remaining = static_cast<std::size_t>(count) - offset;
                    if (remaining < sizeof(inotify_event)) { failed(); return; }
                    const auto& entry = *reinterpret_cast<const inotify_event*>(buffer.data() + offset);
                    if (entry.len > remaining - sizeof(entry) || entry.len > maximum_path_bytes) { failed(); return; }
                    const char* name = buffer.data() + offset + sizeof(entry);
                    if (entry.len && (!std::memchr(name, '\0', entry.len) || std::strchr(name, '/') ||
                        !std::strcmp(name, ".") || !std::strcmp(name, ".."))) { failed(); return; }
                    event(entry, name);
                    if (!good.load(std::memory_order_acquire)) return;
                    offset += sizeof(entry) + entry.len;
                }
            }
        } catch (...) { failed(); }
    }

    void start_native() {
        events = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        wake = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (events < 0 || wake < 0) throw Error("change-monitor-setup", "Cannot create native monitor descriptors");
        for (const auto& root : roots) {
            // inotify does not report a root's MOVE_SELF when only an ancestor
            // moves. Protect each ancestor without recursively observing it.
            fs::path parent = root.parent_path();
            while (!parent.empty()) {
                Descriptor directory(open_directory(parent));
                add_watch(directory.get(), parent, true, false);
                if (parent == parent.root_path()) break;
                parent = parent.parent_path();
            }
            add_tree(root, true);
        }
        worker = std::thread([this] {
            while (!stopping.load(std::memory_order_acquire) && good.load(std::memory_order_acquire)) {
                pollfd descriptors[]{{events, POLLIN, 0}, {wake, POLLIN, 0}};
                const int result = ::poll(descriptors, 2, -1);
                if (result < 0 && errno == EINTR) continue;
                if (result < 0 || ((descriptors[0].revents | descriptors[1].revents) & (POLLERR | POLLHUP | POLLNVAL))) {
                    failed(); return;
                }
                if (descriptors[1].revents & POLLIN) return;
                if (descriptors[0].revents & POLLIN) {
                    std::lock_guard<std::mutex> lock(delivery);
                    drain();
                }
            }
        });
    }

    void flush() {
        std::lock_guard<std::mutex> lock(delivery);
        if (events >= 0 && good.load(std::memory_order_acquire)) drain();
    }

    ~Impl() {
        stopping.store(true, std::memory_order_release);
        if (worker.joinable()) {
            const std::uint64_t signal = 1;
            ssize_t result;
            do { result = ::write(wake, &signal, sizeof(signal)); } while (result < 0 && errno == EINTR);
            worker.join();
        }
        if (events >= 0) ::close(events);
        if (wake >= 0) ::close(wake);
    }
#else
    void start_native() { throw Error("change-monitor-unavailable", "Native change monitoring is unsupported"); }
    void flush() {}
#endif
};

LocalChanges::LocalChanges(std::vector<fs::path> roots,
    std::function<bool(const fs::path&, bool)> relevant, std::function<void()> notify,
    std::vector<fs::path> stream_roots, Start mode, Event on_event)
    : impl_(std::make_unique<Impl>(std::move(roots), std::move(relevant), std::move(notify))) {
    impl_->on_event = std::move(on_event);
    impl_->start(std::move(stream_roots), mode);
}
LocalChanges::~LocalChanges() = default;
std::uint64_t LocalChanges::sequence() const noexcept {
#ifdef __APPLE__
    // A terminal token and false health come from the same publication.
    // Individual callbacks can still be waiting for an earlier subscriber.
    if (impl_->native && impl_->native->loss.load(std::memory_order_acquire))
        return std::numeric_limits<std::uint64_t>::max();
#endif
    return impl_->serial.load(std::memory_order_acquire);
}
bool LocalChanges::healthy() const noexcept {
#ifdef __APPLE__
    if (impl_->native && impl_->native->loss.load(std::memory_order_acquire)) return false;
#endif
    return impl_->good.load(std::memory_order_acquire);
}
std::string LocalChanges::failure_reason() const {
    const auto reason = impl_->failure.load(std::memory_order_acquire);
#ifdef __APPLE__
    if (!*reason && impl_->native)
        if (const auto loss = impl_->native->loss.load(std::memory_order_acquire)) return loss;
#endif
    return reason;
}
void LocalChanges::flush(FlushTiming* timing) {
    using Clock = std::chrono::steady_clock;
    if (timing) *timing = {};
    const auto start = timing ? Clock::now() : Clock::time_point{};
#ifdef __APPLE__
    impl_->flush(timing);
#else
    impl_->flush();
#endif
    if (timing) timing->total_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
#ifdef __APPLE__
bool LocalChanges::flush_for_query(FlushTiming* timing) {
    using Clock = std::chrono::steady_clock;
    if (timing) *timing = {};
    const auto start = timing ? Clock::now() : Clock::time_point{};
    const auto result = impl_->flush_for_membership(std::chrono::milliseconds(10), timing);
    if (result == Membership::pending || result == Membership::timed_out) impl_->verify_roots();
    if (result == Membership::unavailable || !healthy())
        throw Error("project-updating", "Source observation is unavailable.");
    if (timing) {
        timing->delivery = result;
        timing->total_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (result != Membership::quiet) timing->bounded_wait_ms = timing->total_ms;
    }
    return result == Membership::quiet;
}

bool LocalChanges::flush_for_change(FlushTiming& timing) noexcept {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    timing = {};
    try {
        // A late drain may outlive this call. Only a static stage label
        // crosses that boundary, never a reference to the worker's timings.
        timing.delivery = impl_->flush_for_membership(membership_wait, &timing,
                                                       std::make_shared<DrainStage>("dispatch"));
        if (!healthy()) timing.delivery = Membership::unavailable;
    } catch (...) {
        timing.delivery = Membership::unavailable;
    }
    timing.total_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return timing.delivery == Membership::quiet;
}
#endif
LocalChanges::Membership LocalChanges::drain_for_membership([[maybe_unused]] DrainBudget budget) noexcept {
    try {
#ifdef __APPLE__
        const auto wait = budget == DrainBudget::half ? membership_wait / 2 : membership_wait;
        const auto result = impl_->flush_for_membership(wait);
#else
        flush();
        const auto result = Membership::quiet;
#endif
        return healthy() ? result : Membership::unavailable;
    } catch (...) { return Membership::unavailable; }
}
bool LocalChanges::begin_observation() noexcept {
    return drain_for_membership() == Membership::quiet;
}
LocalChanges::Membership LocalChanges::membership_since(std::uint64_t epoch, DrainBudget budget) noexcept {
    const auto result = drain_for_membership(budget);
    if (result == Membership::unavailable) return result;
    return sequence() != epoch ? Membership::changed : result;
}
} // namespace shin::observer
