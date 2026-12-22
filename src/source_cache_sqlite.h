#pragma once

#include "source_cache.h"
#include "incremental_sources.h"

struct sqlite3;

namespace shin::context {
enum class SourceCacheCopy { missing, invalid, copied };

// Copies from a pinned private file into SQLite's temporary database. SQLite
// pages the input, and the cache owner verifies the file before accepting it.
SourceCacheCopy copy_source_cache(const SourceCache& cache, sqlite3* destination,
                                  std::chrono::steady_clock::time_point deadline,
                                  const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify = {});

// Stream a private, idle connection's main image into the atomic cache slot.
// An incremental publisher also needs the seal of exactly the bytes written.
std::string save_source_cache(sqlite3* db, const SourceCache& cache, std::chrono::steady_clock::time_point deadline,
                              const IncrementalSources::Hash* digest);
}
