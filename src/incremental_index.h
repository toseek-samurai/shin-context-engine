#pragma once

#include "incremental_sources.h"
#include "source_cache.h"
#include <sqlite3.h>

namespace shin::context {
// Negative metadata IDs are private preparation data. Positive IDs continue
// to enumerate search rows in lexical path and physical source order.
struct SourceCacheSeed {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    bool routed = false;
};

std::string source_image_seal(const IncrementalSources::Hash& digest, std::size_t size,
                              const SourceCache::ReadRange& read);
void load_source_records(sqlite3* db, IncrementalSources& delta, const fs::path& root);
std::optional<bool> source_record_mode(sqlite3* db);
void save_source_records(sqlite3* db, IncrementalSources& delta, bool routed, bool update);
// Allocate ordered, disjoint ranges. Rebalance by a full build on exhaustion.
bool assign_source_ranges(IncrementalSources& delta, bool use_prior);
bool same_source_projection(const IncrementalSources::File& a, const IncrementalSources::File& b);
void remove_changed_rows(sqlite3* db, const IncrementalSources& delta);
std::vector<std::int64_t> source_row_order(sqlite3* db, const std::map<std::string, std::string>& sources);
}
