#include "source_cache_sqlite.h"
#include "context_internal.h"

#include <cstring>
#include <exception>
#include <sqlite3.h>

namespace shin::context {
namespace {
constexpr char cache_name[] = "/shin-source-cache";

struct CacheImage {
    std::size_t size;
    const SourceCache::ReadRange& read;
    std::exception_ptr error;
};

struct CacheFile {
    sqlite3_file file;
    CacheImage* image;
};

const sqlite3_io_methods cache_io = [] {
    sqlite3_io_methods methods{};
    methods.iVersion = 1;
    methods.xClose = [](sqlite3_file*) { return SQLITE_OK; };
    methods.xRead = [](sqlite3_file* file, void* bytes, int count, sqlite3_int64 offset) noexcept {
        auto& image = *reinterpret_cast<CacheFile*>(file)->image;
        if (offset < 0 || count < 0) return SQLITE_IOERR_READ;
        const auto start = static_cast<std::uint64_t>(offset);
        const auto length = static_cast<std::size_t>(count);
        const auto available = start < image.size ? image.size - static_cast<std::size_t>(start) : 0;
        const auto copied = std::min(available, length);
        auto* buffer = static_cast<char*>(bytes);
        try {
            if (copied != 0) image.read(static_cast<std::size_t>(start), {buffer, copied});
        } catch (...) {
            image.error = std::current_exception();
            return SQLITE_IOERR_READ;
        }
        if (copied == length) return SQLITE_OK;
        std::memset(buffer + copied, 0, length - copied);
        return SQLITE_IOERR_SHORT_READ;
    };
    methods.xWrite = [](sqlite3_file*, const void*, int, sqlite3_int64) { return SQLITE_READONLY; };
    methods.xTruncate = [](sqlite3_file*, sqlite3_int64) { return SQLITE_READONLY; };
    methods.xSync = [](sqlite3_file*, int) { return SQLITE_READONLY; };
    methods.xFileSize = [](sqlite3_file* file, sqlite3_int64* size) {
        *size = static_cast<sqlite3_int64>(reinterpret_cast<CacheFile*>(file)->image->size);
        return SQLITE_OK;
    };
    methods.xLock = [](sqlite3_file*, int) { return SQLITE_OK; };
    methods.xUnlock = methods.xLock;
    methods.xCheckReservedLock = [](sqlite3_file*, int* reserved) { *reserved = 0; return SQLITE_OK; };
    methods.xFileControl = [](sqlite3_file*, int, void*) { return SQLITE_NOTFOUND; };
    methods.xSectorSize = [](sqlite3_file*) { return 4096; };
    methods.xDeviceCharacteristics = [](sqlite3_file*) { return SQLITE_IOCAP_IMMUTABLE; };
    return methods;
}();

class CacheVfs {
public:
    explicit CacheVfs(CacheImage& image)
        : name_("shin-source-cache-" + std::to_string(reinterpret_cast<std::uintptr_t>(this))) {
        vfs_.iVersion = 1;
        vfs_.szOsFile = sizeof(CacheFile);
        vfs_.mxPathname = sizeof(cache_name) + 16;
        vfs_.zName = name_.c_str();
        vfs_.pAppData = &image;
        vfs_.xOpen = [](sqlite3_vfs* vfs, sqlite3_filename path, sqlite3_file* file, int flags, int* opened) {
            if (!path || std::strcmp(path, cache_name) != 0 ||
                (flags & (SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_READONLY)) != (SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_READONLY))
                return SQLITE_CANTOPEN;
            std::construct_at(reinterpret_cast<CacheFile*>(file), CacheFile{{&cache_io}, static_cast<CacheImage*>(vfs->pAppData)});
            if (opened) *opened = SQLITE_OPEN_READONLY;
            return SQLITE_OK;
        };
        vfs_.xDelete = [](sqlite3_vfs*, const char*, int) { return SQLITE_READONLY; };
        vfs_.xAccess = [](sqlite3_vfs*, const char*, int, int* present) { *present = 0; return SQLITE_OK; };
        vfs_.xFullPathname = [](sqlite3_vfs*, const char* name, int size, char* output) {
            if (std::strcmp(name, cache_name) != 0 || size < static_cast<int>(sizeof(cache_name))) return SQLITE_CANTOPEN;
            std::memcpy(output, cache_name, sizeof(cache_name));
            return SQLITE_OK;
        };
        vfs_.xRandomness = [](sqlite3_vfs*, int bytes, char* out) {
            auto* system = sqlite3_vfs_find(nullptr);
            return system->xRandomness(system, bytes, out);
        };
        vfs_.xSleep = [](sqlite3_vfs*, int micros) {
            auto* system = sqlite3_vfs_find(nullptr);
            return system->xSleep(system, micros);
        };
        vfs_.xCurrentTime = [](sqlite3_vfs*, double* time) {
            auto* system = sqlite3_vfs_find(nullptr);
            return system->xCurrentTime(system, time);
        };
        if (sqlite3_vfs_register(&vfs_, 0) != SQLITE_OK)
            throw CliError("source-cache-sqlite-vfs", "source-cache", "Cannot open the private source cache reader.",
                           1, false, "Retry after restarting the local service.");
    }
    ~CacheVfs() { sqlite3_vfs_unregister(&vfs_); }
    CacheVfs(const CacheVfs&) = delete;
    CacheVfs& operator=(const CacheVfs&) = delete;

    const char* name() const { return name_.c_str(); }

private:
    std::string name_;
    sqlite3_vfs vfs_{};
};
}

SourceCacheCopy copy_source_cache(const SourceCache& cache, sqlite3* destination, SteadyClock::time_point deadline,
                                  const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify) {
    bool copied = false;
    const bool present = cache.read_image([&](std::size_t length, const SourceCache::ReadRange& read) {
        if (length == 0 || (verify && !verify(length, read))) return;
        CacheImage image{length, read, {}};
        CacheVfs vfs(image);
        sqlite3* input = nullptr;
        const auto opened = sqlite3_open_v2(cache_name, &input, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, vfs.name());
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(input, sqlite3_close);
        if (image.error) std::rethrow_exception(image.error);
        if (opened != SQLITE_OK) return;
        auto* backup = sqlite3_backup_init(destination, "main", input, "main");
        if (!backup) return;
        int step;
        do { step = sqlite3_backup_step(backup, 256); }
        while (step == SQLITE_OK && SteadyClock::now() < deadline);
        const auto finished = sqlite3_backup_finish(backup);
        if (image.error) std::rethrow_exception(image.error);
        copied = step == SQLITE_DONE && finished == SQLITE_OK;
    });
    if (!present) return SourceCacheCopy::missing;
    return copied ? SourceCacheCopy::copied : SourceCacheCopy::invalid;
}
}
