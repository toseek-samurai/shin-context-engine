#include "incremental_index.h"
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
    check(rc == SQLITE_OK);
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
static_assert(2 * IncrementalSources::max_file / block_size + 1 < kSourceIndexRows);

// Each file owns the same stable numeric range in both tables. Its
// descriptor uses the negative first row ID, its payload starts at first.
// Neither insertion nor deletion shifts the following files' payloads.
void erase_segment(sqlite3_stmt* stmt, std::int64_t first) {
    check(sqlite3_bind_int64(stmt, 1, first) == SQLITE_OK &&
          sqlite3_bind_int64(stmt, 2, first + static_cast<std::int64_t>(kSourceIndexRows)) == SQLITE_OK &&
          sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK);
}
void insert(sqlite3_stmt* stmt, std::int64_t id, std::string_view value) {
    check(sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
          sqlite3_bind_blob(stmt, 2, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
          sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK);
}
template<class Visit>
void visit_descriptors(sqlite3* db, Visit visit) {
    auto query = statement(db, descriptors);
    std::int64_t prior = 0;
    std::size_t total = 0;
    int rc;
    while ((rc = sqlite3_step(query.get())) == SQLITE_ROW) {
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

void load_source_records(sqlite3* db, IncrementalSources& delta, const fs::path& root) {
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
        file.redacted = row.at(8).get<bool>();
        file.facts.count = row.at(11).get<std::size_t>();
        file.facts.bytes = row.at(12).get<std::size_t>();
        file.facts.identity = row.at(13).get<std::string>();
        check(file.sha256.size() == 64 && file.bytes <= kSourceIndexBytes && file.indexed <= SourceCache::maximum_bytes &&
              file.fallback <= count);
        auto id = first;
        std::string_view buffer;
        std::size_t field = 9;
        for (auto* data : {&file.extraction, &file.document}) {
            auto length = row.at(field++).get<std::size_t>();
            check(length <= capacity && length <= IncrementalSources::max_file);
            if (!length) continue;
            capacity -= length;
            auto record = std::make_shared<std::string>();
            record->reserve(length);
            while (length) {
                if (buffer.empty()) {
                    check(sqlite3_step(blocks.get()) == SQLITE_ROW && sqlite3_column_int64(blocks.get(), 0) == id++);
                    buffer = bytes(blocks.get(), 1);
                }
                const auto n = std::min(length, buffer.size());
                record->append(buffer.substr(0, n));
                buffer.remove_prefix(n);
                length -= n;
            }
            *data = std::move(record);
        }
        check(buffer.empty());
    });
    check(sqlite3_step(blocks.get()) == SQLITE_DONE);
    auto layout = statement(db, "SELECT payload FROM cache_meta WHERE id=-1");
    check(sqlite3_step(layout.get()) == SQLITE_ROW);
    const auto header = Json::parse(bytes(layout.get(), 0));
    delta.load_segments(root, header.at(2).get<std::size_t>(), header.at(3).get<std::size_t>(),
                        header.at(4).get<std::string>(), header.at(5).get<std::string>());
}

std::optional<bool> source_record_mode(sqlite3* db) {
    auto marker = statement(db, "SELECT payload FROM cache_meta WHERE id=-1");
    const auto rc = sqlite3_step(marker.get());
    if (rc == SQLITE_DONE) {
        auto negative = statement(db, "SELECT 1 FROM cache_meta WHERE id<0 LIMIT 1");
        check(sqlite3_step(negative.get()) == SQLITE_DONE);
        return std::nullopt;
    }
    check(rc == SQLITE_ROW);
    const auto layout = Json::parse(bytes(marker.get(), 0));
    check(layout.is_array() && layout.size() == 6 && layout.at(0) == "shin.incremental.v2");
    return layout.at(1).get<bool>();
}

void save_source_records(sqlite3* db, IncrementalSources& delta, bool routed, bool update) {
    auto write = statement(db, "INSERT INTO cache_meta(id,payload) VALUES (?,?) "
        "ON CONFLICT(id) DO UPDATE SET payload=excluded.payload WHERE cache_meta.payload IS NOT excluded.payload");
    auto put = statement(db, "INSERT INTO source_segments(id,payload) VALUES (?,?)");
    auto erase = statement(db, "DELETE FROM source_segments WHERE id>=? AND id<?");
    insert(write.get(), layout_id, Json::array({"shin.incremental.v2", routed, delta.fact_bytes, delta.term_bytes,
        delta.facts_sha256, delta.terms_sha256}).dump());
    delta.retained_segments = 0;
    std::string buffer;
    const auto pages_in = [&](const char* pragma) {
        auto query = statement(db, pragma);
        check(sqlite3_step(query.get()) == SQLITE_ROW);
        return static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0));
    };
    // Optional memoization must leave space for the index and its integrity
    // operations. The normal SQLite page and serialized size caps still apply.
    const auto pages = pages_in("PRAGMA page_count") - pages_in("PRAGMA freelist_count");
    // Existing payload pages already count against page_count. Budget only
    // additional growth, without shrinking optional coverage on every edit.
    std::size_t existing = 0;
    if (update) {
        for (const auto& [path, file] : delta.previous) {
            if (!delta.next.contains(path)) {
                erase_segment(erase.get(), file.first);
                auto drop = statement(db, "DELETE FROM cache_meta WHERE id=?");
                check(sqlite3_bind_int64(drop.get(), 1, -file.first) == SQLITE_OK &&
                      sqlite3_step(drop.get()) == SQLITE_DONE && sqlite3_changes(db) == 1);
                continue;
            }
            if (file.extraction) existing += file.extraction->size();
            if (file.document) existing += file.document->size();
        }
    }
    auto left = std::min(IncrementalSources::max_extractions,
        existing + (pages < 49152 ? (49152 - pages) * 2048U : std::size_t{0}));
    for (const auto& [path, file] : delta.next) {
        const auto take = [&](const auto& record) -> std::string_view {
            if (!record || record->size() > left) return {};
            left -= record->size();
            return *record;
        };
        const auto extraction = take(file.extraction), document = take(file.document);
        insert(write.get(), -file.first, Json::array({path, file.content_hash, file.sha256, file.first,
            file.count, file.bytes, file.indexed, file.fallback, file.redacted, extraction.size(), document.size(),
            file.facts.count, file.facts.bytes, file.facts.identity}).dump());
        if (update) {
            const auto old = delta.previous.find(path);
            if (old != delta.previous.end()) {
                const auto& input = old->second;
                check(input.first == file.first);
                // Reuse immutable prior objects only. A changed dependency,
                // redaction or budget decision can replace even a matching path.
                if (input.extraction == (extraction.empty() ? nullptr : file.extraction) &&
                    input.document == (document.empty() ? nullptr : file.document)) {
                    if (!extraction.empty() || !document.empty()) ++delta.retained_segments;
                    continue;
                }
                erase_segment(erase.get(), file.first);
            }
        }
        auto id = file.first;
        for (auto data : {extraction, document}) {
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

bool assign_source_ranges(IncrementalSources& delta, bool use_prior) {
    // Leave room between paths for new files. A range always fits the entire
    // chunk budget, even when one file grows after a tiny change.
    std::int64_t left = 0;
    for (auto it = delta.next.begin(); it != delta.next.end();) {
        auto end = it;
        std::int64_t count = 0, right = 0;
        for (; end != delta.next.end(); ++end) {
            const auto old = delta.previous.find(end->first);
            if (use_prior && old != delta.previous.end()) { right = old->second.first; break; }
            ++count;
        }
        if (!right) right = left + std::min(last - left, stride * (count + 1));
        const auto step = (right - left) / (count + 1);
        if (step <= static_cast<std::int64_t>(kSourceIndexRows)) return false;
        while (it != end) {
            left += step;
            it->second.first = left;
            ++it;
        }
        if (it != delta.next.end()) {
            it->second.first = left = right;
            ++it;
        }
    }
    return true;
}

bool same_source_projection(const IncrementalSources::File& a, const IncrementalSources::File& b) {
    return a.sha256 == b.sha256 && a.content_hash == b.content_hash && a.redacted == b.redacted;
}

void remove_changed_rows(sqlite3* db, const IncrementalSources& delta) {
    auto erase = statement(db, "DELETE FROM chunks WHERE rowid>=? AND rowid<?");
    auto meta = statement(db, "DELETE FROM cache_meta WHERE id>=? AND id<?");
    for (const auto& [path, file] : delta.previous) {
        const auto found = delta.next.find(path);
        if (found != delta.next.end() && same_source_projection(found->second, file)) continue;
        for (auto* stmt : {erase.get(), meta.get()}) {
            check(sqlite3_bind_int64(stmt, 1, file.first) == SQLITE_OK &&
                  sqlite3_bind_int64(stmt, 2, file.first + static_cast<std::int64_t>(file.count)) == SQLITE_OK &&
                  sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK &&
                  static_cast<std::size_t>(sqlite3_changes(db)) == file.count);
        }
    }
}
}
