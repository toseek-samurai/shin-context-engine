#pragma once

#include "source_cache.h"

struct sqlite3;

namespace shin::context {
enum class SourceCacheCopy { missing, invalid, copied };

// Copies from a pinned private file into SQLite's temporary database. SQLite
// pages the input, and the cache owner verifies the file before accepting it.
SourceCacheCopy copy_source_cache(const SourceCache& cache, sqlite3* destination,
                                  std::chrono::steady_clock::time_point deadline,
                                  const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify = {});
}
