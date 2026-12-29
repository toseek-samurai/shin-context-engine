#include "context_internal.h"
#include "generated_snapshot.h"
#include "incremental_sources.h"
#include "project_files.h"
#include "simdjson/simdjson.h"
#include <mutex>

namespace shin::context {
namespace {

constexpr std::string_view kOwnerIndexSchema = "shin.document-row-index.v1";
constexpr std::size_t kMaxOwnerIndexBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxOwnerDocuments = 65536;
constexpr std::array<std::string_view, 5> kStores{"sections", "facts", "decisions", "contracts", "runbooks"};
constexpr std::array kMembers{&CandidateRows::sections, &CandidateRows::facts, &CandidateRows::decisions,
                              &CandidateRows::contracts, &CandidateRows::runbooks};
} // namespace

struct OwnerRange {
    int begin;
    int end;
    std::size_t owner;
};

struct OwnerIndex {
    std::size_t documents = 0;
    std::vector<std::string> paths;
    std::array<std::vector<OwnerRange>, kStores.size()> stores;
};

struct DocumentRowIndexCache {
    std::mutex mutex;
    std::string bytes;
    std::shared_ptr<const OwnerIndex> index;
};

std::shared_ptr<DocumentRowIndexCache> make_document_row_index_cache() {
    return std::make_shared<DocumentRowIndexCache>();
}

namespace {
using StoreCounts = std::array<int, kStores.size()>;

std::size_t store_slot(std::string_view key, std::array<bool, kStores.size()>& seen) {
    const auto match = std::find(kStores.begin(), kStores.end(), key);
    if (match == kStores.end()) throw_index_error("index-corrupt", "Unknown document row store.");
    const auto slot = static_cast<std::size_t>(match - kStores.begin());
    if (seen[slot]) throw_index_error("index-corrupt", "Duplicate document row store.");
    seen[slot] = true;
    return slot;
}

int row_offset(simdjson::ondemand::value value) {
    const auto offset = value.get_int64().value();
    if (offset < 0 || offset > std::numeric_limits<int>::max())
        throw_index_error("index-corrupt", "Document row offset is out of range.");
    return static_cast<int>(offset);
}

void append_owner(simdjson::ondemand::object owner, OwnerIndex& index, StoreCounts& next) {
    if (index.documents >= kMaxOwnerDocuments)
        throw_index_error("index-corrupt", "Document row index has too many owners.");
    std::optional<std::string_view> path;
    std::array<bool, kStores.size()> seen{};
    for (simdjson::ondemand::field field : owner) {
        const auto key = field.unescaped_key().value();
        if (key == "path") {
            if (path) throw_index_error("index-corrupt", "Duplicate document row path.");
            path = field.value().get_string().value();
            continue;
        }
        const auto store = store_slot(key, seen);
        std::array<int, 2> range{};
        std::size_t count = 0;
        for (auto number : field.value().get_array()) {
            if (count == range.size()) throw_index_error("index-corrupt", "Invalid document row range.");
            range[count++] = row_offset(number.value());
        }
        if (count != range.size() || range[0] != next[store] || range[1] <= range[0])
            throw_index_error("index-corrupt", "Document row ranges are not contiguous.");
        index.stores[store].push_back({range[0], range[1], index.documents});
        next[store] = range[1];
    }
    if (path && project_path_too_long(*path))
        throw_index_error("index-corrupt", "Document row owner path exceeds " +
                          std::to_string(kMaxProjectPathBytes) + " bytes.");
    if (!path || (!index.paths.empty() && *path <= index.paths.back()))
        throw_index_error("index-corrupt", "Document row owners are missing or unordered.");
    // Paths are the only strings retained past the parser lifetime.
    index.paths.emplace_back(*path);
    if (!profile_relative_path_valid(index.paths.back()))
        throw_index_error("index-corrupt", "Document row owner path is not canonical.");
    ++index.documents;
}

// Consume every field at its expected depth. Do not build a second, generic
// JSON tree or keep a large parser alive after the request.
OwnerIndex parse_owner_index(std::string& bytes) try {
    simdjson::ondemand::parser parser;
    // The mutable-string overload reserves padding without changing the
    // bytes used for the session's exact cache comparison.
    auto doc = parser.iterate(bytes).value();
    OwnerIndex result;
    StoreCounts next{}, totals{};
    bool schema_seen = false, owners_seen = false, totals_seen = false;
    for (simdjson::ondemand::field field : doc.get_object()) {
        const auto key = field.unescaped_key().value();
        if (key == "schema_version" && !schema_seen) {
            schema_seen = field.value().get_string().value() == kOwnerIndexSchema;
            if (!schema_seen) throw_index_error("index-corrupt", "Unknown document row index schema.");
        } else if (key == "owners" && !owners_seen) {
            owners_seen = true;
            for (auto owner : field.value().get_array())
                append_owner(owner.get_object().value(), result, next);
        } else if (key == "totals" && !totals_seen) {
            totals_seen = true;
            std::array<bool, kStores.size()> seen{};
            for (simdjson::ondemand::field entry : field.value().get_object()) {
                const auto store = store_slot(entry.unescaped_key().value(), seen);
                totals[store] = row_offset(entry.value());
            }
            if (std::find(seen.begin(), seen.end(), false) != seen.end())
                throw_index_error("index-corrupt", "Missing document row totals.");
        } else {
            throw_index_error("index-corrupt", "Unknown or duplicate document row index field.");
        }
    }
    if (!schema_seen || !owners_seen || !totals_seen || !doc.at_end())
        throw_index_error("index-corrupt", "Invalid document row index envelope.");
    if (totals != next) throw_index_error("index-corrupt", "Document row totals do not match their ranges.");
    return result;
} catch (const simdjson::simdjson_error&) {
    throw_index_error("index-corrupt", "Document row index is not valid for its schema.");
}

std::shared_ptr<const OwnerIndex> read_owner_index(const RuntimeOptions& options) {
    SHIN_BRIEF_PHASE(owners);
    const auto file = options.out_root / kGeneratedDir / "document-rows.json";
    GeneratedInput input(options, file);
    if (!input) throw_index_error("index-corrupt", "Document row index is missing.");
    std::string bytes;
    std::array<char, 8192> buffer{};
    while (input.read(buffer.data(), buffer.size()) || input.gcount() > 0) {
        const auto count = static_cast<std::size_t>(input.gcount());
        if (bytes.size() + count > kMaxOwnerIndexBytes)
            throw_index_error("index-corrupt", "Document row index exceeds its byte bound.");
        bytes.append(buffer.data(), count);
    }
    if (input.bad()) throw_index_error("index-corrupt", "Cannot read document row index.");
    const auto& cache = options.document_row_index_cache;
    if (!cache || bytes.size() > 1024 * 1024)
        return std::make_shared<const OwnerIndex>(parse_owner_index(bytes));
    std::lock_guard lock(cache->mutex);
    if (cache->index && cache->bytes == bytes) return cache->index;
    auto index = std::make_shared<const OwnerIndex>(parse_owner_index(bytes));
    cache->bytes = std::move(bytes);
    cache->index = index;
    return index;
}

std::size_t row_owner(const std::vector<OwnerRange>& ranges, int row) {
    const auto end = std::upper_bound(ranges.begin(), ranges.end(), row,
                                      [](int id, const OwnerRange& range) { return id < range.begin; });
    if (end == ranges.begin() || row >= std::prev(end)->end) {
        throw_index_error("index-corrupt", "Term posting row has no document owner.");
    }
    return std::prev(end)->owner;
}

} // namespace

std::set<std::string> whole_document_paths(const RuntimeOptions& options, const Json* manifest) {
    Json loaded;
    if (!manifest && options.generated_snapshot) manifest = &options.generated_snapshot->manifest();
    if (!manifest) {
        const auto path = options.out_root / kGeneratedDir / "manifest.json";
        loaded = parse_json_text(read_file(path), path.string());
        manifest = &loaded;
    }
    std::set<std::string> result;
    for (const auto& source : manifest->at("sources")) {
        const auto kind = source.value("kind", "");
        if (kind == "markdown" || kind == "json") result.insert(source.at("path").get<std::string>());
    }
    return result;
}

RetrievalUnitKey retrieval_unit_key(const SectionRow& row, const std::set<std::string>& documents) {
    RetrievalUnitKey key{row.path, documents.contains(row.path), row.evidence_kind,
                         row.verification_level, row.authority_level, row.status, {}};
    if (!key.whole_document) {
        key.record_key = Json::array({"section", row.document_id, row.row_type, row.anchor, row.line,
            row.start_line, row.end_line, row.chunk_index, row.level, row.heading, row.preview, row.topics,
            row.indexed_text, row.indexed_text_omitted_bytes}).dump();
    }
    return key;
}

RetrievalUnitKey retrieval_unit_key(const FactRow& row, const std::set<std::string>& documents) {
    RetrievalUnitKey key{row.path, documents.contains(row.path) && !starts_with(row.source, "source-fact:"),
                         row.evidence_kind, row.verification_level, row.authority_level, row.status, {}};
    if (!key.whole_document) {
        key.record_key = Json::array({"fact", row.id, row.record_type, row.line, row.start_line, row.end_line,
            row.title, row.summary, row.source, row.area, row.identifier_terms, row.symbol_name,
            row.span_hash, row.range_origin, row.topics}).dump();
    }
    return key;
}

std::string render_document_row_index(const GeneratedRows& rows, const FactPublicationPlan* plan) {
    std::map<std::string, Json> owners;
    Json totals = Json::object();
    const auto add = [&](std::string_view store, const std::string& path, std::size_t first, std::size_t count) {
        if (project_path_too_long(path))
            throw_index_error("index-too-large", "Cannot publish a document row owner path longer than " +
                              std::to_string(kMaxProjectPathBytes) + " bytes.");
        auto& owner = owners[path];
        owner["path"] = path;
        owner[store] = Json::array({first, first + count});
    };
    const auto append = [&](std::string_view store, const auto& records) {
        totals[store] = records.size();
        for (std::size_t first = 0, end; first < records.size(); first = end) {
            end = first + 1;
            while (end < records.size() && records[end].path == records[first].path) ++end;
            add(store, records[first].path, first, end - first);
        }
    };
    append("sections", rows.sections);
    if (plan && !plan->ranges.empty()) {
        // The same logical offsets drive the lexical merge. The remaining
        // in-memory rows contain only facts that still need encoding.
        std::size_t next = 0;
        for (const auto& range : plan->ranges) {
            const auto& segment = range.output();
            if (!segment.count || segment.first != next || segment.count > plan->published_rows - next)
                throw_index_error("fact-generation-failed", "Discontinuous fact owner ranges.");
            add("facts", range.path(), next, segment.count);
            next += segment.count;
        }
        if (next != plan->published_rows)
            throw_index_error("fact-generation-failed", "Incomplete fact owner ranges.");
        totals["facts"] = next;
    } else append("facts", rows.facts);
    append("decisions", rows.decisions);
    append("contracts", rows.contracts);
    append("runbooks", rows.runbooks);
    Json serialized = Json::array();
    for (auto& [path, owner] : owners) {
        (void)path;
        serialized.push_back(std::move(owner));
    }
    auto output = Json{{"schema_version", kOwnerIndexSchema}, {"totals", totals}, {"owners", serialized}}.dump() + "\n";
    if (owners.size() > kMaxOwnerDocuments || output.size() > kMaxOwnerIndexBytes) {
        throw_index_error("index-too-large", "Document row index exceeds its publication bounds.");
    }
    return output;
}

namespace {
template<class LoadGroup>
std::optional<std::vector<CandidateRows>> filter_document_groups(
    const RuntimeOptions& options, std::size_t group_count, LoadGroup&& load_group, int required,
    const std::set<std::string>& documents, const CandidateRows* ordinary,
    bool include_independent = false) {
    const auto lease = read_owner_index(options);
    const auto& index = *lease;
    // Groups are visited in order. Multiple matching sections, aliases
    // or stores belonging to one document count only once per group.
    struct Coverage {
        std::size_t count = 0, last_group = 0;
        bool admitted = false;
    };
    std::vector<Coverage> covered(index.documents);
    if (ordinary != nullptr) {
        for (std::size_t store = 0; store < kStores.size(); ++store) {
            if (store == 1) continue;
            for (const int row : ordinary->*kMembers[store]) {
                covered[row_owner(index.stores[store], row)].admitted = true;
            }
        }
    }
    for (std::size_t group = 0; group < group_count; ++group) {
        const auto& rows = load_group(group);
        if (!rows.from_terms_index || !rows.term_index_coverage_complete) return std::nullopt;
        for (std::size_t store = 0; store < kStores.size(); ++store) {
            if (store == 1) continue;
            for (const int row : rows.*kMembers[store]) {
                const auto owner = row_owner(index.stores[store], row);
                auto& state = covered[owner];
                if ((!state.count || state.last_group != group) && documents.contains(index.paths[owner])) {
                    state.last_group = group;
                    ++state.count;
                }
            }
        }
    }
    std::vector<CandidateRows> result(group_count);
    for (std::size_t group = 0; group < group_count; ++group) {
        const auto& rows = load_group(group);
        if (!rows.from_terms_index || !rows.term_index_coverage_complete) return std::nullopt;
        auto& selected = result[group];
        selected.term_index_coverage_complete = true;
        selected.from_terms_index = true;
        for (std::size_t store = 0; store < kStores.size(); ++store) {
            if (store == 1 && !include_independent) continue;
            for (const int row : rows.*kMembers[store]) {
                const auto owner = row_owner(index.stores[store], row);
                const auto& document = covered[owner];
                const bool independent = store == 1 || !documents.contains(index.paths[owner]);
                if ((include_independent && independent) ||
                    (!independent && !document.admitted &&
                     document.count >= static_cast<std::size_t>(required))) {
                    (selected.*kMembers[store]).insert(row);
                    ++selected.discovered_row_count;
                    if (selected.discovered_row_count > kMaxIndexedCandidateRows) {
                        selected.from_terms_index = false;
                        return result;
                    }
                }
            }
        }
    }
    return result;
}
} // namespace

std::optional<std::vector<CandidateRows>> filter_document_coverage_candidates(
    const RuntimeOptions& options, const std::vector<CandidateRows>& groups, int required,
    const std::set<std::string>& documents, const CandidateRows* ordinary,
    bool include_independent) {
    if (std::any_of(groups.begin(), groups.end(), [](const auto& group) {
            return !group.from_terms_index || !group.term_index_coverage_complete;
        })) return std::nullopt;
    return filter_document_groups(options, groups.size(),
        [&](std::size_t group) -> const CandidateRows& { return groups[group]; }, required, documents,
        ordinary, include_independent);
}

std::optional<std::vector<CandidateRows>> filter_document_coverage_postings(
    const RuntimeOptions& options, std::size_t group_count,
    const std::function<CandidateRows(std::size_t)>& load_group, int required,
    const std::set<std::string>& documents, const CandidateRows* ordinary) {
    return filter_document_groups(options, group_count, load_group, required, documents, ordinary);
}

} // namespace shin::context
