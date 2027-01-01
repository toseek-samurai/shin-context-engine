#include "source_cache_sqlite.h"
#include "context_internal.h"
#include "incremental_index.h"

#include <cstring>
#include <exception>
#include <sqlite3.h>

namespace shin::context {
[[noreturn]] void source_discovery_timeout(const char* stage) {
    throw CliError("source-discovery-timeout", "source-discovery",
                   std::string("Source discovery exceeded its time limit during ") + stage + ".",
                   1, false, "Check system load and retry the operation.");
}

bool set_source_sql_limits(sqlite3* db) {
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 16384);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 16384);
    return sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK &&
           sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK;
}

void set_sql_deadline(sqlite3* db, SteadyClock::time_point& deadline) {
    sqlite3_progress_handler(db, 1000, [](void* pointer) {
        return SteadyClock::now() >= *static_cast<const SteadyClock::time_point*>(pointer) ? 1 : 0;
    }, &deadline);
}

namespace {
constexpr char cache_name[] = "/shin-source-cache";

struct CacheImage {
    std::size_t size;
    const SourceCache::ReadRange& read;
    std::exception_ptr error;
    bool detached = false;
    // Coalesce consecutive pages only within this handle. Readers never
    // share a window across connections or publications.
    std::string window{};
    std::size_t begin = 0;

    void copy(std::size_t offset, std::span<char> out) {
        constexpr std::size_t block = 64 * 1024;
        if (out.size() > block) return read(offset, out);
        if (offset < begin || offset + out.size() > begin + window.size()) {
            begin = offset;
            window.resize(std::min(block, size - offset));
            read(offset, std::span(window));
        }
        std::memcpy(out.data(), window.data() + (offset - begin), out.size());
    }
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
            if (copied != 0) image.copy(static_cast<std::size_t>(start), {buffer, copied});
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
        vfs_.szOsFile = std::max(static_cast<int>(sizeof(CacheFile)), sqlite3_vfs_find(nullptr)->szOsFile);
        vfs_.mxPathname = sizeof(cache_name) + 16;
        vfs_.zName = name_.c_str();
        vfs_.pAppData = &image;
        vfs_.xOpen = [](sqlite3_vfs* vfs, sqlite3_filename path, sqlite3_file* file, int flags, int* opened) {
            auto* data = static_cast<CacheImage*>(vfs->pAppData);
            // SQLite owns any spill from temp.route_fragments. No second
            // named database, journal or WAL may be opened by this VFS.
            if (data->detached && !path && (flags & SQLITE_OPEN_DELETEONCLOSE)) {
                auto* system = sqlite3_vfs_find(nullptr);
                if (system->szOsFile > vfs->szOsFile) return SQLITE_CANTOPEN;
                return system->xOpen(system, path, file, flags, opened);
            }
            if (!path || std::strcmp(path, cache_name) != 0 || !(flags & SQLITE_OPEN_MAIN_DB) ||
                !(flags & SQLITE_OPEN_READONLY) || (flags & (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)))
                return SQLITE_CANTOPEN;
            std::construct_at(reinterpret_cast<CacheFile*>(file), CacheFile{{&cache_io}, data});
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
    ~CacheVfs() { unregister(); }
    void unregister() {
        if (registered_) sqlite3_vfs_unregister(&vfs_);
        registered_ = false;
    }
    CacheVfs(const CacheVfs&) = delete;
    CacheVfs& operator=(const CacheVfs&) = delete;

    const char* name() const { return name_.c_str(); }

private:
    std::string name_;
    sqlite3_vfs vfs_{};
    bool registered_ = true;
};

struct DetachedReader {
    explicit DetachedReader(SourceCache::ReaderImage data)
        : source(std::move(data)), image{source.size, source.read, {}, true}, vfs(image) {}
    SourceCache::ReaderImage source;
    CacheImage image;
    CacheVfs vfs;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
};
}

std::shared_ptr<sqlite3> open_reader_image(SourceCache::ReaderImage image) {
    if (!image.read || !image.size || image.size > SourceCache::maximum_bytes) return {};
    auto reader = std::make_shared<DetachedReader>(std::move(image));
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2(cache_name, &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX,
                                        reader->vfs.name());
    reader->db.reset(raw);
    reader->vfs.unregister();
    if (reader->image.error) std::rethrow_exception(reader->image.error);
    if (opened != SQLITE_OK) return {};
    // Aliasing keeps the VFS, read window and descriptor alive until after
    // sqlite3_close, including when a preload moves to the resident reader.
    return {std::move(reader), raw};
}

SourceCacheCopy copy_source_cache(const SourceCache& cache, sqlite3* destination, SteadyClock::time_point deadline,
                                  const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify) {
    auto result = SourceCacheCopy::invalid;
    const bool present = cache.read_image([&](std::size_t length, const SourceCache::ReadRange& read) {
        if (SteadyClock::now() >= deadline) {
            result = SourceCacheCopy::expired;
            return;
        }
        if (length == 0 || (verify && !verify(length, read))) return;
        CacheImage image{length, read, {}};
        CacheVfs vfs(image);
        sqlite3* input = nullptr;
        const auto opened = sqlite3_open_v2(cache_name, &input, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, vfs.name());
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(input, sqlite3_close);
        if (image.error) std::rethrow_exception(image.error);
        if (opened != SQLITE_OK) return;
        // This pager walks the image once. Retain a small window for the
        // header and sequential pages, independently of the search pager.
        // Setting cache_size can read the schema, so apply the same bounds
        // as the private destination before running the pragma.
        if (!set_source_sql_limits(input)) return;
        set_sql_deadline(input, deadline);
        const int configured = sqlite3_exec(input, "PRAGMA main.cache_size=-128", nullptr, nullptr, nullptr);
        if (image.error) std::rethrow_exception(image.error);
        if (configured == SQLITE_INTERRUPT || SteadyClock::now() >= deadline) {
            result = SourceCacheCopy::expired;
            return;
        }
        if (configured != SQLITE_OK) return;
        auto* backup = sqlite3_backup_init(destination, "main", input, "main");
        if (!backup) return;
        int step = SQLITE_OK;
        while (step == SQLITE_OK && SteadyClock::now() < deadline)
            step = sqlite3_backup_step(backup, 256);
        const auto finished = sqlite3_backup_finish(backup);
        if (image.error) std::rethrow_exception(image.error);
        // SQLITE_OK without SQLITE_DONE means the loop hit its deadline.
        // Finish the handle before reporting interruption or a partial copy.
        if (step == SQLITE_INTERRUPT || finished == SQLITE_INTERRUPT)
            result = SourceCacheCopy::expired;
        else if (finished == SQLITE_OK && (step == SQLITE_OK || step == SQLITE_DONE))
            result = step == SQLITE_DONE && SteadyClock::now() < deadline
                ? SourceCacheCopy::copied : SourceCacheCopy::expired;
    });
    return present ? result : SourceCacheCopy::missing;
}

std::string save_source_cache(sqlite3* db, const SourceCache& cache, SteadyClock::time_point deadline,
                              const IncrementalSources::Hash* digest, SourceCache::Update* update) {
    const auto check = [&](bool ok) {
        if (SteadyClock::now() >= deadline) source_discovery_timeout("cache serialization");
        if (!ok) throw CliError("source-cache-size", "source-discovery",
                                "The private source image is incomplete or exceeds its bound.",
                                1, false, "Check the source cache and retry.");
    };
    const auto query = [&](const char* sql) {
        sqlite3_stmt* raw = nullptr;
        const auto rc = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        check(source_sql_result(rc, "cache serialization") == SQLITE_OK && sqlite3_stmt_readonly(raw));
        return stmt;
    };
    int defensive = 0;
    check(sqlite3_get_autocommit(db) && sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, -1, &defensive) == SQLITE_OK &&
          defensive == 1);
    // All private images use 4 KiB pages. Read through the pager, including
    // dirty pages still in SQLite memory. Never open its temporary pathname.
    constexpr std::size_t page = 4096;
    auto count = query("PRAGMA main.page_count");
    check(source_sql_step(count.get(), "cache serialization") == SQLITE_ROW);
    const auto pages = sqlite3_column_int64(count.get(), 0);
    check(pages > 0 && pages <= static_cast<sqlite3_int64>(SourceCache::maximum_bytes / page));
    const auto size = static_cast<std::size_t>(pages) * page;
    auto source = query("SELECT pgno, data FROM main.sqlite_dbpage('main') ORDER BY pgno");
    std::string seal;
    cache.save_image(size, [&](const SourceCache::Write& write) {
        std::size_t position = 0;
        const auto transfer = [&](std::size_t offset, std::span<char> buffer) {
            check(position == offset && buffer.size() % page == 0 && buffer.size() <= size - position);
            for (std::size_t i = 0; i < buffer.size(); i += page) {
                check(source_sql_step(source.get(), "cache serialization") == SQLITE_ROW &&
                      sqlite3_column_int64(source.get(), 0) == static_cast<sqlite3_int64>(position / page + 1) &&
                      sqlite3_column_type(source.get(), 1) == SQLITE_BLOB &&
                      sqlite3_column_bytes(source.get(), 1) == static_cast<int>(page));
                const auto* data = sqlite3_column_blob(source.get(), 1);
                check(data != nullptr);
                std::memcpy(buffer.data() + i, data, page);
                position += page;
            }
            write({buffer.data(), buffer.size()});
        };
        if (digest) seal = source_image_seal(*digest, size, transfer);
        else {
            std::string block(std::min<std::size_t>(size, 1024 * 1024), '\0');
            while (position < size) transfer(position, std::span(block).first(std::min(size - position, block.size())));
        }
        check(position == size && source_sql_step(source.get(), "cache serialization") == SQLITE_DONE &&
              source_sql_step(count.get(), "cache serialization") == SQLITE_DONE);
    }, update);
    return seal;
}
}
