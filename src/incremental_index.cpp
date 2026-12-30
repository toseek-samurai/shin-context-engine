#include "incremental_index.h"
#include "source_cache_sqlite.h"
#include "source_routing.h"

namespace shin::context {
namespace {
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
void check(bool ok) {
    if (!ok) throw CliError("source-cache-records", "source-discovery", "Invalid incremental source image.",
                            1, false, "Use a clean automatic generation.");
}
Statement statement(sqlite3* db, const char* sql) {
    sqlite3_stmt* data = nullptr;
    const auto rc = sqlite3_prepare_v2(db, sql, -1, &data, nullptr);
    Statement result(data, sqlite3_finalize);
    check(source_sql_result(rc, "incremental index") == SQLITE_OK);
    return result;
}
std::string_view bytes(sqlite3_stmt* stmt, int column) {
    const auto* value = static_cast<const char*>(sqlite3_column_blob(stmt, column));
    const auto size = sqlite3_column_bytes(stmt, column);
    check(value && size > 0 && size <= 16384);
    return {value, static_cast<std::size_t>(size)};
}
constexpr std::int64_t stride = 1LL << 40;
constexpr std::int64_t last = std::numeric_limits<std::int64_t>::max() - kSourceIndexRows;
// Preserve the seven-field ownership header at ID zero. The optional
// extraction and row-layout format has a separate, versioned private tag.
constexpr std::int64_t layout_id = -1;
constexpr auto descriptors =
    "SELECT id,payload FROM cache_meta WHERE id< -1 ORDER BY id DESC";
constexpr std::size_t block_size = 8192;
static_assert(3 * IncrementalSources::max_file / block_size + 1 < kSourceIndexRows);

// Each file owns the same stable numeric range in both tables. Its
// descriptor uses the negative first row ID, its payload starts at first.
// Neither insertion nor deletion shifts the following files' payloads.
void erase_segment(sqlite3_stmt* stmt, std::int64_t first) {
    check(sqlite3_bind_int64(stmt, 1, first) == SQLITE_OK &&
          sqlite3_bind_int64(stmt, 2, first + static_cast<std::int64_t>(kSourceIndexRows)) == SQLITE_OK &&
          source_sql_step(stmt, "incremental index") == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK);
}
void insert(sqlite3_stmt* stmt, std::int64_t id, std::string_view value) {
    check(sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
          sqlite3_bind_blob(stmt, 2, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
          source_sql_step(stmt, "incremental index") == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK);
}
template<class Visit>
void visit_descriptors(sqlite3* db, Visit visit) {
    auto query = statement(db, descriptors);
    std::int64_t prior = 0;
    std::size_t total = 0;
    int rc;
    while ((rc = source_sql_step(query.get(), "incremental index")) == SQLITE_ROW) {
        const auto row = Json::parse(bytes(query.get(), 1));
        check(row.is_array() && row.size() == 14);
        const auto first = row.at(3).get<std::int64_t>();
        const auto count = row.at(4).get<std::size_t>();
        check(first > prior && first <= last && count <= kSourceIndexRows - total &&
              sqlite3_column_int64(query.get(), 0) == -first);
        total += count;
        prior = first + static_cast<std::int64_t>(kSourceIndexRows);
        visit(row, first, count);
    }
    check(rc == SQLITE_DONE);
}
}

std::string source_image_seal(const IncrementalSources::Hash& digest, std::size_t size,
                              const SourceCache::ReadRange& read) {
    // Commit to the length and ordered SHA-256 hashes of the exact pinned
    // image without retaining a second copy of a potentially large database.
    std::string proof = "shin.source-image.v1/" + std::to_string(size) + "/";
    std::string buffer;
    for (std::size_t at = 0; at < size; at += buffer.size()) {
        buffer.resize(std::min<std::size_t>(1024 * 1024, size - at));
        read(at, std::span(buffer));
        proof += digest(buffer);
    }
    return digest(proof);
}

std::vector<std::int64_t> source_row_order(sqlite3* db, const std::map<std::string, std::string>& sources) {
    std::vector<std::int64_t> result;
    auto file = sources.begin();
    visit_descriptors(db, [&](const Json& row, std::int64_t first, std::size_t count) {
        check(file != sources.end() && row[0] == file->first && row[1] == file->second);
        for (std::size_t i = 0; i < count; ++i) result.push_back(first + static_cast<std::int64_t>(i));
        ++file;
    });
    check(file == sources.end());
    return result;
}

void load_source_records(sqlite3* db, IncrementalSources& delta, const fs::path& root,
                         VerifiedSnapshot* captured) {
    auto blocks = statement(db, "SELECT id,payload FROM source_segments ORDER BY id");
    std::size_t capacity = IncrementalSources::max_extractions;
    visit_descriptors(db, [&](const Json& row, std::int64_t first, std::size_t count) {
        const auto path = row.at(0).get<std::string>();
        check(delta.previous.empty() || path > delta.previous.rbegin()->first);
        auto& file = delta.previous[path];
        file.content_hash = row.at(1).get<std::string>();
        file.sha256 = row.at(2).get<std::string>();
        file.first = first; file.count = count;
        file.bytes = row.at(5).get<std::size_t>();
        file.indexed = row.at(6).get<std::size_t>();
        file.fallback = row.at(7).get<std::size_t>();
        file.facts.count = row.at(10).get<std::size_t>();
        file.facts.bytes = row.at(11).get<std::size_t>();
        file.facts.identity = row.at(12).get<std::string>();
        check(file.sha256.size() == 64 && file.bytes <= kSourceIndexBytes && file.indexed <= SourceCache::maximum_bytes &&
              file.fallback <= count);
        auto id = first;
        std::string_view buffer;
        const auto load = [&](std::shared_ptr<const std::string>& data, std::size_t field) {
            auto length = row.at(field).get<std::size_t>();
            check(length <= capacity && length <= IncrementalSources::max_file);
            if (!length) return;
            capacity -= length;
            auto record = std::make_shared<std::string>();
            record->reserve(length);
            while (length) {
                if (buffer.empty()) {
                    check(source_sql_step(blocks.get(), "incremental index") == SQLITE_ROW &&
                          sqlite3_column_int64(blocks.get(), 0) == id++);
                    buffer = bytes(blocks.get(), 1);
                }
                const auto n = std::min(length, buffer.size());
                record->append(buffer.substr(0, n));
                buffer.remove_prefix(n);
                length -= n;
            }
            data = std::move(record);
        };
        load(file.extraction, 8);
        load(file.document, 9);
        load(file.bindings, 13);
        check(buffer.empty() && (!file.bindings || file.extraction));
    });
    check(source_sql_step(blocks.get(), "incremental index") == SQLITE_DONE);
    auto layout = statement(db, "SELECT payload FROM cache_meta WHERE id=-1");
    check(source_sql_step(layout.get(), "incremental index") == SQLITE_ROW);
    const auto header = Json::parse(bytes(layout.get(), 0));
    delta.prior_environment = header.at(6).get<std::string>();
    check(delta.prior_environment.empty() || delta.prior_environment.size() == 64);
    delta.load_segments(root, header.at(2).get<std::size_t>(), header.at(3).get<std::size_t>(),
                        header.at(4).get<std::string>(), header.at(5).get<std::string>(), captured);
}

std::optional<bool> source_record_mode(sqlite3* db) {
    auto marker = statement(db, "SELECT payload FROM cache_meta WHERE id=-1");
    const auto rc = source_sql_step(marker.get(), "incremental index");
    if (rc == SQLITE_DONE) {
        auto negative = statement(db, "SELECT 1 FROM cache_meta WHERE id<0 LIMIT 1");
        check(source_sql_step(negative.get(), "incremental index") == SQLITE_DONE);
        return std::nullopt;
    }
    check(rc == SQLITE_ROW);
    const auto layout = Json::parse(bytes(marker.get(), 0));
    check(layout.is_array() && layout.size() == 7 && layout.at(0) == "shin.incremental.v4");
    return layout.at(1).get<bool>();
}

void save_source_records(sqlite3* db, IncrementalSources& delta, bool routed, const SourceIndexPlan& plan) {
    auto write = statement(db, "INSERT INTO cache_meta(id,payload) VALUES (?,?) "
        "ON CONFLICT(id) DO UPDATE SET payload=excluded.payload WHERE cache_meta.payload IS NOT excluded.payload");
    auto put = statement(db, "INSERT INTO source_segments(id,payload) VALUES (?,?)");
    auto erase = statement(db, "DELETE FROM source_segments WHERE id>=? AND id<?");
    insert(write.get(), layout_id, Json::array({"shin.incremental.v4", routed, delta.fact_bytes, delta.term_bytes,
        delta.facts_sha256, delta.terms_sha256, delta.binding_environment}).dump());
    delta.retained_segments = 0;
    std::string buffer;
    const auto pages_in = [&](const char* pragma) {
        auto query = statement(db, pragma);
        check(source_sql_step(query.get(), "incremental index") == SQLITE_ROW);
        return static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0));
    };
    // Optional memoization must leave space for the index and its integrity
    // operations. The normal SQLite page and serialized size caps still apply.
    const auto pages = pages_in("PRAGMA page_count") - pages_in("PRAGMA freelist_count");
    // Existing payload pages already count against page_count. Budget only
    // additional growth, without shrinking optional coverage on every edit.
    std::size_t existing = 0;
    if (plan.incremental) {
        if (!plan.removed.empty()) {
            auto drop = statement(db, "DELETE FROM cache_meta WHERE id=?");
            for (const auto* file : plan.removed) {
                erase_segment(erase.get(), file->first);
                check(sqlite3_bind_int64(drop.get(), 1, -file->first) == SQLITE_OK &&
                      source_sql_step(drop.get(), "incremental index") == SQLITE_DONE && sqlite3_changes(db) == 1 &&
                      sqlite3_reset(drop.get()) == SQLITE_OK);
            }
        }
        for (auto [_, input] : plan.files) {
            if (!input) continue;
            if (input->extraction) existing += input->extraction->size();
            if (input->document) existing += input->document->size();
            if (input->bindings) existing += input->bindings->size();
        }
    }
    std::size_t index = 0;
    auto left = std::min(IncrementalSources::max_extractions,
        existing + (pages < 49152 ? (49152 - pages) * 2048U : std::size_t{0}));
    for (const auto& [path, file] : delta.next) {
        const auto take = [&](const auto& record) -> std::string_view {
            if (!record || record->size() > left) return {};
            left -= record->size();
            return *record;
        };
        const auto extraction = take(file.extraction), document = take(file.document);
        const auto bindings = extraction.empty() ? std::string_view{} : take(file.bindings);
        bool retained = false;
        const auto& entry = plan.files.at(index++);
        check(entry.output == &file);
        if (entry.prior) {
            const auto& input = *entry.prior;
            check(input.first == file.first);
            // Reuse immutable prior objects only. A changed dependency,
            // extraction or budget decision can replace even a matching path.
            if (input.extraction == (extraction.empty() ? nullptr : file.extraction) &&
                input.document == (document.empty() ? nullptr : file.document) &&
                input.bindings == (bindings.empty() ? nullptr : file.bindings)) {
                retained = true;
                if (!extraction.empty() || !document.empty()) ++delta.retained_segments;
                // A stable numeric range and identical payloads are not
                // enough. Rebased facts or new file routing still need
                // a new descriptor. Compare every serialized field.
                if (entry.unchanged() && input.count == file.count &&
                    input.bytes == file.bytes && input.indexed == file.indexed &&
                    input.fallback == file.fallback && input.facts.count == file.facts.count &&
                    input.facts.bytes == file.facts.bytes && input.facts.identity == file.facts.identity) {
                    ++delta.retained_descriptors;
                    continue;
                }
            } else erase_segment(erase.get(), file.first);
        }
        insert(write.get(), -file.first, Json::array({path, file.content_hash, file.sha256, file.first,
            file.count, file.bytes, file.indexed, file.fallback, extraction.size(), document.size(),
            file.facts.count, file.facts.bytes, file.facts.identity, bindings.size()}).dump());
        if (retained) continue;
        auto id = file.first;
        for (auto data : {extraction, document, bindings}) {
            while (!data.empty()) {
                const auto n = std::min(block_size - buffer.size(), data.size());
                buffer.append(data.substr(0, n)); data.remove_prefix(n);
                if (buffer.size() == block_size) {
                    insert(put.get(), id++, buffer); buffer.clear();
                }
            }
        }
        if (!buffer.empty()) { insert(put.get(), id, buffer); buffer.clear(); }
    }
}

bool SourceIndexPlan::Entry::unchanged() const {
    return prior && prior->sha256 == output->sha256 && prior->content_hash == output->content_hash;
}

SourceIndexPlan::SourceIndexPlan(IncrementalSources& delta, bool use_seed) {
    files.reserve(delta.next.size());
    auto prior = delta.previous.cbegin();
    const auto end = delta.previous.cend();
    for (auto& [path, file] : delta.next) {
        const File* match = nullptr;
        if (use_seed) {
            while (prior != end && prior->first < path) removed.push_back(&(prior++)->second);
            if (prior != end && prior->first == path) match = &(prior++)->second;
        }
        files.push_back({&file, match});
    }
    if (use_seed) {
        while (prior != end) removed.push_back(&(prior++)->second);
        if (assign_ranges()) {
            incremental = true;
            return;
        }
        // Gap exhaustion discards the ENTIRE seed, including deletions.
        // Rebalance in a fresh database before touching a single SQLite row.
        removed.clear();
        for (auto& entry : files) entry.prior = nullptr;
    }
    check(assign_ranges());
}

bool SourceIndexPlan::assign_ranges() {
    // Leave enough room for one complete chunk budget between file IDs.
    std::int64_t left = 0;
    for (std::size_t i = 0; i < files.size();) {
        auto end = i;
        while (end < files.size() && !files[end].prior) ++end;
        const auto slots = static_cast<std::int64_t>(end - i) + 1;
        const auto right = end < files.size() ? files[end].prior->first :
            left + std::min(last - left, stride * slots);
        if (right <= left || right > last) return false;
        const auto step = (right - left) / slots;
        if (step <= static_cast<std::int64_t>(kSourceIndexRows)) return false;
        while (i < end) {
            left += step;
            files[i++].output->first = left;
        }
        if (i < files.size()) files[i++].output->first = left = right;
    }
    return true;
}

void remove_changed_rows(sqlite3* db, const SourceIndexPlan& plan) {
    auto erase = statement(db, "DELETE FROM chunks WHERE rowid>=? AND rowid<?");
    auto meta = statement(db, "DELETE FROM cache_meta WHERE id>=? AND id<?");
    const auto drop = [&](const auto& file) {
        for (auto* stmt : {erase.get(), meta.get()}) {
            check(sqlite3_bind_int64(stmt, 1, file.first) == SQLITE_OK &&
                  sqlite3_bind_int64(stmt, 2, file.first + static_cast<std::int64_t>(file.count)) == SQLITE_OK &&
                  source_sql_step(stmt, "incremental index") == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK &&
                  static_cast<std::size_t>(sqlite3_changes(db)) == file.count);
        }
    };
    for (const auto* file : plan.removed) drop(*file);
    for (const auto& entry : plan.files)
        if (entry.prior && !entry.unchanged()) drop(*entry.prior);
}
}
