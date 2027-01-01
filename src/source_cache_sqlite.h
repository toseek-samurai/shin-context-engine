#pragma once

#include "source_cache.h"
#include "incremental_sources.h"

#include <sqlite3.h>

namespace shin::context {
bool set_source_sql_limits(sqlite3* db);
// The caller owns the deadline and keeps it alive until close or replacement.
void set_sql_deadline(sqlite3* db, SteadyClock::time_point& deadline);

[[noreturn]] void source_discovery_timeout(const char* stage);

// These private connections are interrupted only by the deadline handler.
// Classify the return code before an integrity or binding check can turn a
// timeout into a cache miss, a corrupt row or a generic SQLite failure.
inline int source_sql_result(int rc, const char* stage) {
    if (rc == SQLITE_INTERRUPT) source_discovery_timeout(stage);
    return rc;
}

inline int source_sql_step(sqlite3_stmt* statement, const char* stage) {
    return source_sql_result(sqlite3_step(statement), stage);
}

enum class SourceCacheCopy { missing, invalid, expired, copied };

// Only the detached file belongs to this connection. The publication lock
// and the slot's original descriptor never escape the opening operation.
std::shared_ptr<sqlite3> open_reader_image(SourceCache::ReaderImage image);

// Copies from a pinned private file into SQLite's temporary database. SQLite
// pages the input, and the cache owner verifies the file before accepting it.
SourceCacheCopy copy_source_cache(const SourceCache& cache, sqlite3* destination,
                                  std::chrono::steady_clock::time_point deadline,
                                  const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify = {});

// Stream a private, idle connection's main image into the atomic cache slot.
// An incremental publisher also needs the seal of exactly the bytes written.
std::string save_source_cache(sqlite3* db, const SourceCache& cache, std::chrono::steady_clock::time_point deadline,
                              const IncrementalSources::Hash* digest, SourceCache::Update* update = nullptr);
}
