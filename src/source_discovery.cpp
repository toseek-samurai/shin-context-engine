#include "source_discovery.h"
#include "context_internal.h"
#include "project_files.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "inspection_analysis.h"
#include "source_read.h"
#include "source_routing.h"
#include "source_syntax.h"
#include "source_cache.h"
#include "source_cache_sqlite.h"
#include "incremental_index.h"
#include "source_context.h"
#include "source_implementation.h"
#include "source_query_plan.h"
#include "source_passage.h"
#include "source_postings.h"
#include "source_evidence.h"
#include "source_glossary.h"
#include "source_vocabulary.h"
#include "source_terminology.h"
#include "source_relations.h"
#include "generation_admission.h"

#include <bit>
#include <iterator>
#include <sqlite3.h>
#include <limits>
#include <mutex>

namespace shin::context {
Json source_discovery_scope(const Profile& profile) {
    Json result = {{"schema_version", "shin.source-scope.v1"},
        {"selection", profile.automatic_project_files ? "automatic-project-text" : "profile-roots-and-extension-allowlist"},
        {"representation", "syntax-or-bounded-text-fallback"},
        {"whole_project_coverage", false}, {"compiler_semantics", false},
        {"max_files", profile.source_fact_max_files}, {"max_file_bytes", profile.source_fact_max_file_bytes},
        {"notice", profile.automatic_project_files
            ? "Source search covers eligible project text, including files without extensions. Project exclusions, safety checks and resource limits apply."
            : "Source search covers selected profile roots and extensions; exclusions, safety checks and limits still apply. Other files require a direct reader. Text fallback does not evaluate CSS cascade or render templates."}};
    const auto bounded = [&](const auto& values, const char* key, std::size_t count, std::size_t bytes) {
        Json items = Json::array();
        std::size_t used = 2;
        for (const auto& value : values) {
            if (items.size() == count || value.size() > 256) continue;
            const auto encoded = Json(value).dump().size() + 1;
            if (encoded > bytes - used) continue;
            used += encoded;
            items.push_back(value);
        }
        result[key] = std::move(items);
        result[std::string("omitted_") + key] = values.size() - result.at(key).size();
    };
    bounded(profile.source_fact_roots, "roots", 16, 1024);
    if (profile.automatic_project_files) {
        result["max_path_bytes"] = kMaxProjectPathBytes;
        result["extensions"] = Json::array();
        result["omitted_extensions"] = 0;
    } else bounded(profile.source_fact_extensions, "extensions", 64, 2048);
    return result;
}

namespace {
constexpr std::size_t kFileBytes = 1024 * 1024;
constexpr std::size_t kSourceBytes = kSourceIndexBytes;
constexpr std::size_t kRows = kSourceIndexRows;
constexpr std::size_t kSearchCacheKiB = 4096;
constexpr std::size_t kRoutePartitionBytes = 64 * 1024;
// Fold vocabulary row IDs into a small directory of possible literal writes.
// A prime bucket count also spreads sparse, power-of-two incremental IDs.
// Collisions can only ask for the original file and spelling checks.
struct WriterRows {
    static constexpr std::size_t buckets = 2039;
    std::array<std::uint32_t, buckets> bits{};
    static constexpr std::size_t slot(sqlite3_int64 id) { return static_cast<std::uint64_t>(id) % buckets; }
    void add(sqlite3_int64 id, std::uint32_t mask) { bits[slot(id)] |= mask; }
    bool may_contain(sqlite3_int64 id, std::uint32_t mask) const {
        return (bits[slot(id)] & mask) == mask;
    }
};
constexpr std::size_t kPropertySiteBytes = 8 * 1024;
constexpr std::size_t kRouteCacheBytes = kRoutePartitionBytes + 8 * 1024;
static_assert(sizeof(PropertySites) <= kPropertySiteBytes);
static_assert(kRoutePartitionBytes + sizeof(WriterRows) <= kRouteCacheBytes);
constexpr std::size_t kFileWindow = 16;
constexpr std::size_t kQueryTokens = 64;
constexpr std::size_t kExpandedTerms = 256;
constexpr std::size_t kSourceCandidates = 8;
constexpr std::size_t kOperationWindow = 160;
constexpr std::size_t kPassageWindow = 96;
constexpr std::size_t kDescriptionWindow = SourceConcepts::max_descriptions;
constexpr std::size_t kReferenceWindow = 10;
constexpr std::size_t kOperationProbes = 8;
constexpr std::size_t kGuardProbes = 4;
constexpr std::size_t kSupplementReserve = kPassageWindow / 3;
static_assert(kDescriptionWindow + kReferenceWindow + kOperationProbes <= kSupplementReserve);
std::size_t source_file_budget(const RuntimeOptions& options) {
    const auto reviewed = options.profile.source_fact_max_file_bytes > 0 ?
        static_cast<std::size_t>(options.profile.source_fact_max_file_bytes) : kFileBytes;
    return std::min<std::size_t>(reviewed, 2U * 1024U * 1024U);
}
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

void require(bool condition, const char* code) {
    if (!condition) throw CliError(code, "source-discovery", "Source discovery refused incomplete or over-budget input.",
                                   1, false, "Check the explicit source profile and discovery limits.");
}

Statement prepare(sqlite3* database, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(database, sql, -1, &raw, nullptr);
    Statement result(raw, sqlite3_finalize);
    require(source_sql_result(rc, "statement preparation") == SQLITE_OK, "source-discovery-sql");
    return result;
}

void execute(sqlite3* database, const char* sql) {
    const auto rc = sqlite3_exec(database, sql, nullptr, nullptr, nullptr);
    require(source_sql_result(rc, "SQLite execution") == SQLITE_OK, "source-discovery-sql");
}

void write_row(const Statement& statement, const char* stage) {
    require(source_sql_step(statement.get(), stage) == SQLITE_DONE && sqlite3_reset(statement.get()) == SQLITE_OK,
            "source-discovery-sql");
}

// Pay for the reader's search structures out of the existing page-cache target.
// A page is 4 KiB in the private image. This is a target, not an RSS cap.
void set_search_cache(sqlite3* db, std::size_t rows, std::size_t extra_bytes = 0) {
    constexpr std::size_t page = 4096;
    constexpr std::size_t per_page = page / sizeof(std::uint16_t);
    constexpr auto syntax_bytes = kPropertySiteBytes + SourceContextCache::budget;
    static_assert(kRows * sizeof(std::uint16_t) + SourcePostings::budget + kRouteCacheBytes +
                  syntax_bytes < kSearchCacheKiB * 1024);
    const auto reserved = (rows + per_page - 1) / per_page * (page / 1024) + (extra_bytes + syntax_bytes) / 1024;
    execute(db, ("PRAGMA main.cache_size=-" + std::to_string(kSearchCacheKiB - reserved)).c_str());
}

void bind_text(Statement& statement, int column, const std::string& value) {
    require(sqlite3_bind_text(statement.get(), column, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK,
            "source-discovery-sql");
}

std::string column_text(sqlite3_stmt* statement, int column) {
    const auto* data = sqlite3_column_text(statement, column);
    return data ? std::string(reinterpret_cast<const char*>(data), static_cast<std::size_t>(sqlite3_column_bytes(statement, column))) : "";
}

// The projection contains the path and derived search tokens as well as source
// bytes. Only the original source range may contribute passage evidence.
std::optional<std::string_view> projected_row(Statement& statement, sqlite3_int64 id) {
    require(sqlite3_reset(statement.get()) == SQLITE_OK &&
            sqlite3_bind_int64(statement.get(), 1, id) == SQLITE_OK, "source-discovery-row-binding");
    const int rc = source_sql_step(statement.get(), "source projection");
    if (rc == SQLITE_DONE) return std::nullopt;
    require(rc == SQLITE_ROW, "source-discovery-row-binding");
    const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0));
    require(bytes != nullptr, "source-discovery-row-binding");
    return std::string_view(bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement.get(), 0)));
}

std::string_view fragment_text(std::string_view indexed, const Json& row) {
    const auto& path = row.at("path").get_ref<const std::string&>();
    const auto begin = row.at("byte_start").get<std::size_t>();
    const auto end = row.at("byte_end").get<std::size_t>();
    require(indexed.starts_with(path) && indexed.size() > path.size() && indexed[path.size()] == '\n' &&
            begin < end && end - begin <= 1024 && end - begin <= indexed.size() - path.size() - 1, "source-discovery-row-binding");
    return indexed.substr(path.size() + 1, end - begin);
}

// Phrase matches are nominations, including occurrences in comments.
// Never pick the first of two potential writers or use a truncated set.
std::pair<std::string, std::string> property_writer(sqlite3* raw, const std::string& table,
        const PropertyQuestion& property, const auto& locate, std::size_t& projections) {
    auto matches = prepare(raw, ("SELECT rowid FROM " + table + " WHERE " + table + " MATCH ? LIMIT ?").c_str());
    bind_text(matches, 1, property.expression());
    require(sqlite3_bind_int(matches.get(), 2, kFileWindow + 1) == SQLITE_OK, "source-discovery-sql");
    auto body = prepare(raw, ("SELECT body FROM " + table + " WHERE rowid=?").c_str());
    std::string path, receiver;
    std::size_t inspected = 0;
    int rc;
    while ((rc = source_sql_step(matches.get(), "property writer")) == SQLITE_ROW) {
        if (++inspected > kFileWindow) break;
        const auto id = sqlite3_column_int64(matches.get(), 0);
        const Json row = locate(id);
        const auto& file = row.at("path").get_ref<const std::string&>();
        if (!file.ends_with(".java") || !source_implementation_candidate(file)) continue;
        const auto part = projected_row(body, id);
        require(part.has_value(), "source-discovery-row-binding");
        ++projections;
        const auto text = fragment_text(*part, row);
        const auto name = property.writer(text);
        const auto extra = property.writer(part->substr(file.size() + 1 + text.size()));
        if (!name || !extra || (!name->empty() && !extra->empty())) break;
        const auto spelling = name->empty() ? *extra : *name;
        if (spelling.empty()) continue;
        if (!path.empty()) break;
        path = file;
        receiver = spelling;
    }
    require(rc == SQLITE_ROW || rc == SQLITE_DONE, "source-discovery-sql");
    if (rc != SQLITE_DONE) return {};
    return {std::move(path), std::move(receiver)};
}

struct PropertySearch {
    PropertyQuestion question;
    const std::map<std::string, std::string>& sources;
    SourceQueryPlan::Graph graph;
    std::unique_ptr<PropertySites>& sites;
    std::size_t projections = 0;

    PropertySites& syntax() {
        if (!sites) sites = std::make_unique<PropertySites>();
        return *sites;
    }

    Json passages(sqlite3* raw, const std::string& table, const auto& locate,
                  const PropertyQuestion::Read& read, SourcePreference& preference) {
        const auto [path, receiver] = property_writer(raw, table, question, locate, projections);
        const auto canonical = sources.find(path);
        if (path.empty() || canonical == sources.end()) return Json::array();
        auto rows = question.passages(syntax(), canonical->first, receiver, sources, graph(), read, kSourceCandidates - 1);
        if (!rows.empty()) {
            preference.passages = nullptr;
            preference.owner_index = nullptr;
            preference.terminology.reset();
        }
        return rows;
    }
};

struct PassageHit {
    SourcePassageMatch match;
    sqlite3_int64 id;
    Json row;
    bool split_header = false;
    BehaviorMask behavioral = 0;
    int end_line = 0;
};

// A large function's signature can be the final lines of a partition. Slide
// within the verified index, never across files or noncontiguous rows.
// Returned spans still pass normal source verification and readback.
enum class PassageKind { declaration, detail };
bool align_passage(PassageHit& hit, Statement& projection, const auto& locate,
                   PassageKind kind = PassageKind::declaration,
                   std::size_t stop = std::numeric_limits<std::size_t>::max()) {
    if (!hit.match.header) return true;
    auto& row = hit.row;
    const auto offset = *hit.match.header;
    row["range_origin"] = kind == PassageKind::detail ? "implementation-detail" : "implementation-window";
    if (!offset && kind == PassageKind::declaration && !hit.split_header && !hit.behavioral &&
        row.at("byte_end") <= stop) return true;
    const auto indexed = projected_row(projection, hit.id);
    require(indexed.has_value(), "source-discovery-row-binding");
    const auto original = fragment_text(*indexed, row);
    require(offset < original.size() && (!offset || original[offset-1] == '\n') && row.at("span_hash") == fnv1a64(original),
            "source-discovery-row-binding");
    const auto start = row.at("byte_start").get<std::size_t>() + offset;
    const auto first = row.at("start_line").get<std::size_t>() +
        static_cast<std::size_t>(std::count(original.begin(), original.begin() + offset, '\n'));
    std::string window(original.substr(offset));
    if (hit.id < std::numeric_limits<sqlite3_int64>::max() && row.at("byte_end") < stop) {
        const auto following = projected_row(projection, hit.id + 1);
        if (following && following->starts_with(row.at("path").get<std::string>() + "\n")) {
            const Json next = locate(hit.id + 1);
            require(next.at("path") == row.at("path") && next.at("source_content_hash") == row.at("source_content_hash") &&
                    next.at("byte_start") == row.at("byte_end"), "source-discovery-row-binding");
            const auto text = fragment_text(*following, next);
            require(next.at("span_hash") == fnv1a64(text), "source-discovery-row-binding");
            window.append(text);
        }
    }
    require(stop > start, "source-discovery-row-binding");
    const auto limit = std::min<std::size_t>(1024, stop - start);
    if (window.size() > limit) {
        const auto newline = window.rfind('\n', limit - 1);
        if (newline == window.npos) return !hit.behavioral;
        window.resize(newline + 1);
    }
    if (hit.behavioral) {
        // A clue may have come from a later statement in this declaration.
        // Do not claim it when clipping or overlap removed its evidence.
        if (hit.end_line < 1 || first > static_cast<std::size_t>(hit.end_line)) return false;
        auto line = first;
        for (std::size_t i = 0; i < window.size(); ++i) {
            if (window[i] == '\n' && line++ == static_cast<std::size_t>(hit.end_line)) {
                window.resize(i + 1);
                break;
            }
        }
        if ((source_behavior(behavior_code(window)) & hit.behavioral) != hit.behavioral) return false;
    }
    row["byte_start"] = start;
    row["byte_end"] = start + window.size();
    row["start_line"] = first;
    row["end_line"] = first + static_cast<std::size_t>(std::count(window.begin(), window.end() - 1, '\n'));
    row["span_hash"] = fnv1a64(window);
    return true;
}

Json promote_passages(std::vector<PassageHit>& hits, Json ranked, Statement& projection, const auto& locate) {
    std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
        return a.match.strength > b.match.strength;
    });
    // At most two files can lead on name evidence, or one on a diagnostic.
    // Keep BM25 order for ties and for all remaining slots.
    std::set<std::string> promoted;
    Json preferred = Json::array();
    for (auto& hit : hits) {
        const auto& path = hit.row.at("path").get_ref<const std::string&>();
        if (!promoted.insert(path).second) continue;
        auto prior = std::find(ranked.begin(), ranked.end(), hit.row);
        if (prior == ranked.end()) prior = std::find_if(ranked.begin(), ranked.end(), [&](const auto& row) {
            return row.at("path") == path;
        });
        if (prior != ranked.end()) ranked.erase(prior);
        align_passage(hit, projection, locate);
        preferred.push_back(std::move(hit.row));
        if (preferred.size() == 2 || !hit.match.header) break;
    }
    for (auto& row : ranked) {
        if (preferred.size() >= kSourceCandidates) break;
        const auto overlap = std::any_of(preferred.begin(), preferred.end(), [&](const auto& selected) {
            return selected.at("path") == row.at("path") && selected.at("byte_start") < row.at("byte_end") &&
                   row.at("byte_start") < selected.at("byte_end");
        });
        if (!overlap) preferred.push_back(std::move(row));
    }
    return preferred;
}

struct InspectedPassage {
    std::string path, text;
    std::size_t begin;
};
using InspectedPassages = std::map<sqlite3_int64, InspectedPassage>;

// Reserve at most one position for an executable statement that the
// lexical pass already inspected. Keep the primary result and the existing
// per-file ceiling. A match never establishes a symbol or a graph edge.
void include_statement(const SourcePassageQuery& query, const InspectedPassages& inspected,
                       Statement& projection, const auto& locate, Json& ranked) {
    if ((!query.seeks_statement() && !query.seeks_predicate()) || ranked.empty()) return;
    unsigned best = 0;
    auto choice = inspected.end();
    // Zero tests and limit assignments are common across unrelated
    // implementations. Only refine the independently selected file.
    const bool local = query.local_condition();
    const auto& first = ranked.front().at("path").get_ref<const std::string&>();
    bool tied = false;
    const auto start = query.seeks_statement() ? inspected.begin() : inspected.end();
    for (auto it = start; it != inspected.end(); ++it) {
        const auto& part = it->second;
        if (local && part.path != first) continue;
        std::string_view preceding;
        if (local && it != inspected.begin()) {
            const auto& prev = std::prev(it)->second;
            if (prev.path == part.path && prev.begin + prev.text.size() == part.begin)
                preceding = prev.text;
        }
        const auto score = query.statement_score(part.text, part.path, preceding);
        if (score > best) {
            best = score;
            choice = it;
            tied = false;
        } else if (score && score == best && part.path != choice->second.path) {
            tied = true;
        }
    }
    SourcePassageQuery::Predicate winner;
    if (choice == inspected.end() && query.seeks_predicate()) {
        for (auto it = inspected.begin(); it != inspected.end(); ++it) {
            const auto& part = it->second;
            if (!source_program_path(part.path)) continue;
            const auto score = query.predicate_score(part.text, part.path);
            if (score.strength > winner.strength) {
                choice = it;
                winner = score;
                tied = false;
            } else if (score.strength == winner.strength && choice != inspected.end()) {
                tied = true;
            }
        }
    }
    if (choice == inspected.end() || tied) return;
    const auto& part = choice->second;
    const auto lexical = [](const Json& row) {
        const auto& origin = row.at("range_origin");
        return origin == "syntax-partition" || origin == "bounded-text-fallback";
    };
    std::size_t count = 0, last = 0, trim = 0, stop = part.begin + part.text.size();
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        auto& row = ranked[i];
        if (row.at("path") != part.path) continue;
        ++count;
        last = i;
        const auto begin = row.at("byte_start").get<std::size_t>();
        const auto end = row.at("byte_end").get<std::size_t>();
        if (begin < part.begin + part.text.size() && part.begin < end) {
            // A declaration window may overlap this partition but end
            // before the predicate. Keep the header and only the new lines.
            if (!best && end <= part.begin + winner.offset) {
                trim = std::max(trim, end - part.begin);
                continue;
            }
            if (!best && begin > part.begin + winner.offset) {
                stop = std::min(stop, begin);
                continue;
            }
            // An existing full lexical match also deserves delivery priority.
            // Preserve the candidate order, range and any more specific origin.
            if (i && begin == part.begin && end == part.begin + part.text.size() && lexical(row))
                row["range_origin"] = "implementation-detail";
            return;
        }
    }
    PassageHit hit{{1, trim}, choice->first, locate(choice->first)};
    if (trim || stop < part.begin + part.text.size()) {
        if ((trim && part.text[trim - 1] != '\n') ||
            (stop < part.begin + part.text.size() && part.text[stop - part.begin - 1] != '\n')) return;
        if (!align_passage(hit, projection, locate, PassageKind::detail, stop)) return;
    }
    hit.row["range_origin"] = "implementation-detail";
    if (!best && count == 1 && ranked.size() == kSourceCandidates && last && lexical(ranked[last])) {
        // Refine the existing secondary file in place. Spending a second
        // slot on it would evict the only locator for another file.
        ranked.erase(ranked.begin() + last);
    } else if (count >= 2) {
        if (!best && ranked[last].at("range_origin") != "implementation-detail") return;
        ranked.erase(ranked.begin() + last);
    }
    const auto slot = best ? 1u : std::min<std::size_t>(3, ranked.size());
    ranked.insert(ranked.begin() + slot, std::move(hit.row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

// A rare operand pair may score below frequent individual words. Intersect
// their postings once, within the original projection budget. An incomplete
// set must not choose a winner by row order.
InspectedPassages probe_guards(sqlite3* db, const std::string& table, const SourcePassageQuery& query,
        const InspectedPassages& inspected, Statement& projection, const auto& locate, std::size_t& probes) {
    if (!query.has_guard_lookup() || !query.seeks_guard()) return {};
    auto expression = query.guard_lookup({});
    if (!expression) return {};
    if (expression->empty()) {
        for (const auto& [id, part] : inspected) {
            const auto candidate = query.guard_lookup(part.text);
            if (!candidate) return {};
            if (candidate->empty()) continue;
            if (!expression->empty() && expression != candidate) return {};
            expression = candidate;
        }
    }
    if (expression->empty()) return {};
    auto search = prepare(db, ("SELECT rowid FROM " + table + " WHERE " + table + " MATCH ? LIMIT ?").c_str());
    bind_text(search, 1, *expression);
    require(sqlite3_bind_int(search.get(), 2, kGuardProbes + 1) == SQLITE_OK, "source-discovery-sql");
    std::array<sqlite3_int64, kGuardProbes> ids{};
    std::size_t count = 0;
    for (;;) {
        const int rc = source_sql_step(search.get(), "source conditions");
        if (rc == SQLITE_DONE) break;
        require(rc == SQLITE_ROW, "source-discovery-sql");
        if (count == ids.size()) return {};
        ids[count++] = sqlite3_column_int64(search.get(), 0);
    }
    InspectedPassages extra;
    for (auto id : std::span(ids).first(count)) {
        if (auto cached = inspected.find(id); cached != inspected.end()) {
            extra.insert(*cached);
            continue;
        }
        const Json row = locate(id);
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!source_implementation_candidate(path) || !source_program_path(path)) continue;
        const auto indexed = projected_row(projection, id);
        require(indexed.has_value(), "source-discovery-row-binding");
        ++probes;
        const auto text = fragment_text(*indexed, row);
        require(row.at("span_hash") == fnv1a64(text), "source-discovery-row-binding");
        extra.emplace(id, InspectedPassage{path, std::string(text), row.at("byte_start").get<std::size_t>()});
    }
    return extra;
}

// A visible guard competes too, so a weaker one cannot be promoted just
// because it fell outside the chosen window.
std::optional<GuardHint> inspected_guard(const SourcePassageQuery& query,
        const InspectedPassages& inspected, const InspectedPassages& extra, const auto& locate, Json& ranked,
        BranchProbes& branches) {
    if (!query.seeks_guard()) return {};
    SourcePassageQuery::Predicate winner;
    const InspectedPassages::value_type* choice = nullptr;
    const auto consider = [&](const InspectedPassages::value_type& entry, bool focused) {
        const auto& part = entry.second;
        if (part.text.find("if") == std::string::npos || !source_program_path(part.path)) return;
        const bool selected = std::any_of(ranked.begin(), ranked.end(), [&](const auto& row) {
            return row.at("path") == part.path;
        });
        if (!selected && !focused) return;
        auto score = query.predicate_score(part.text, part.path, SourcePassageQuery::PredicateScope::guard,
            selected && source_implementation_candidate(part.path) ? &branches : nullptr, part.begin);
        if (score.parameter_pair && (!focused || !selected)) return;
        if (!focused) score.specific = false;
        if (focused && !score.specific && (!selected || !inspected.contains(entry.first))) return;
        if (score.priority() > winner.priority()) {
            choice = &entry;
            winner = score;
        } else if (choice && score.priority() == winner.priority()) winner.tied = true;
    };
    for (const auto& entry : inspected) if (!extra.contains(entry.first)) consider(entry, false);
    for (const auto& entry : extra) consider(entry, true);
    if (!choice || winner.tied) return {};
    const auto& part = choice->second;
    const auto anchor = part.begin + winner.offset;
    for (auto& row : ranked) {
        if (row.at("path") != part.path || row.at("byte_start") > anchor || anchor >= row.at("byte_end")) continue;
        // A locator in the shortlist can still lose its text to the
        // compact view. Prioritize a complete, independently chosen
        // condition without displacing any file or changing its bytes.
        const auto end = std::min(part.text.size(), part.text.find('\n', winner.offset));
        const auto& origin = row.at("range_origin");
        if (&row != &ranked.front() && (winner.specific || (winner.strength[0] >= 2 && winner.strength[1])) &&
            row.at("byte_end") >= part.begin + end &&
            (origin == "syntax-partition" || origin == "bounded-text-fallback"))
            row["range_origin"] = "implementation-detail";
        return {};
    }
    auto row = locate(choice->first);
    require(row.at("path") == part.path && row.at("byte_start") == part.begin &&
            row.at("byte_end") == part.begin + part.text.size() && row.at("span_hash") == fnv1a64(part.text),
            "source-discovery-row-binding");
    if (winner.specific && !winner.parameter_pair) {
        const auto selected = [&](const Json& item) { return item.at("path") == part.path; };
        const bool present = std::any_of(ranked.begin(), ranked.end(), selected);
        for (std::size_t i = ranked.size(); i > 1; --i) {
            auto& prior = ranked[i-1];
            if (prior.at("range_origin") != "syntax-partition" &&
                prior.at("range_origin") != "bounded-text-fallback" &&
                !(present && prior.at("range_origin") == "implementation-detail" && !prior.contains("target_symbol")))
                continue;
            if (present ? !selected(prior) : std::count_if(ranked.begin(), ranked.end(), [&](const Json& other) {
                    return other.at("path") == prior.at("path");
                }) < 2) continue;
            if (std::any_of(ranked.begin(), ranked.end(), [&](const Json& other) {
                    return &other != &prior && selected(other) && other.at("byte_start") < row.at("byte_end") &&
                           row.at("byte_start") < other.at("byte_end");
                })) break;
            row["range_origin"] = "implementation-detail";
            prior = std::move(row);
            return {};
        }
        if (!present) return {};
    }
    return GuardHint{part.path, row.at("source_content_hash"), row.at("span_hash"), part.begin,
                     part.begin + part.text.size(), anchor};
}

// Prefer a matching entry to generic code consuming the table. The file
// must already lead on independent evidence. Keep the original as context.
void focus_entry(const SourcePassageQuery& query, const InspectedPassages& inspected,
                 Statement& projection, const auto& locate, Json& ranked) {
    if (ranked.empty() || ranked.front().at("range_origin") != "syntax-partition") return;
    const auto& path = ranked.front().at("path").get_ref<const std::string&>();
    if (std::count_if(ranked.begin(), ranked.end(), [&](const Json& row) { return row.at("path") == path; }) != 1)
        return;
    sqlite3_int64 choice = 0;
    std::size_t anchor = 0;
    for (const auto& [id, part] : inspected) {
        if (part.path != path) continue;
        if (const auto key = query.entry_key(part.text)) {
            if (choice) return;
            choice = id;
            anchor = *key;
        }
    }
    if (!choice) return;
    const auto& part = inspected.at(choice);
    const auto end = part.text.find('\n', anchor);
    if (end == part.text.npos) return;
    auto row = locate(choice);
    if (row.at("range_origin") != "syntax-partition") return;
    // An initializer may be in the current row or across the preceding
    // split. Never borrow an assignment from a completed statement.
    const auto initializer = [](std::string_view prefix) -> std::optional<std::size_t> {
        const auto code = source_code_only(prefix);
        const auto at = code.rfind('=');
        if (at == code.npos || code.size() - at > 512 || code.find(';', at) != code.npos ||
            code.find_first_of("([{", at) == code.npos) return {};
        return code.rfind('\n', at) + 1;
    };
    const auto before = std::string_view(part.text).substr(0, anchor);
    auto start = initializer(before);
    if (!start && choice > 1 && part.begin && anchor < 512 && before.find(';') == before.npos) {
        const auto index = projected_row(projection, choice - 1);
        if (index && index->starts_with(path + "\n")) {
            auto prior = locate(choice - 1);
            const auto prefix = fragment_text(*index, prior);
            if (auto prior_start = initializer(prefix)) {
                start = prior_start;
                row = std::move(prior);
                --choice;
            }
        }
    }
    PassageHit hit{{1, start.value_or(part.text.rfind('\n', anchor) + 1)}, choice, std::move(row)};
    if (!align_passage(hit, projection, locate, PassageKind::detail) ||
        hit.row.at("byte_start") > part.begin + anchor || hit.row.at("byte_end") <= part.begin + end ||
        (hit.row.at("byte_start") < ranked.front().at("byte_end") &&
         hit.row.at("byte_end") > ranked.front().at("byte_start"))) return;
    ranked.insert(ranked.begin(), std::move(hit.row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

// A good declaration match can identify an owner without explaining the
// operation. Spend at most one of the same eight slots on new code evidence.
void complement_passage(const SourcePassageQuery& query, const InspectedPassages& inspected,
                        Statement& projection, const auto& locate, Json& ranked) {
    SourcePassageQuery::Detail best;
    sqlite3_int64 choice = 0;
    std::size_t owner = 0;
    for (std::size_t i = 0; i < ranked.size() && i < 2; ++i) {
        const auto& first = ranked[i];
        if (i > 0 && (choice || first.at("range_origin") != "implementation-window")) break;
        const auto& path = first.at("path").get_ref<const std::string&>();
        const auto begin = first.at("byte_start").get<std::size_t>();
        const auto end = first.at("byte_end").get<std::size_t>();
        SourceConcepts::Support seen;
        for (const auto& [id, part] : inspected) {
            if (path != part.path || end <= part.begin || part.begin + part.text.size() <= begin) continue;
            const auto offset = std::max(begin, part.begin) - part.begin;
            const auto terms = query.terms(std::string_view(part.text).substr(offset, end - part.begin - offset));
            seen.groups |= terms.groups;
            seen.exact |= terms.exact;
        }
        if (!seen.groups) continue;
        for (auto it = inspected.begin(); it != inspected.end(); ++it) {
            const auto& [id, part] = *it;
            if (part.path != path || (part.begin < end && part.begin + part.text.size() > begin)) continue;
            const auto following = std::next(it);
            std::string_view neighbor;
            if (following != inspected.end() && following->first - id == 1 && following->second.path == path &&
                following->second.begin == part.begin + part.text.size() && following->second.begin != begin)
                neighbor = following->second.text;
            const auto detail = query.detail(part.text, neighbor, seen);
            if (detail.strength <= best.strength) continue;
            best = detail;
            choice = id;
            owner = i;
        }
    }
    if (!choice) return;
    PassageHit hit{{static_cast<unsigned>(best.strength), best.offset}, choice, locate(choice)};
    const auto& primary = ranked[owner];
    const auto stop = hit.row.at("byte_end") <= primary.at("byte_start")
        ? primary.at("byte_start").get<std::size_t>() : std::numeric_limits<std::size_t>::max();
    align_passage(hit, projection, locate, PassageKind::detail, stop);
    if (hit.row.at("byte_start") < primary.at("byte_end") && hit.row.at("byte_end") > primary.at("byte_start")) return;
    const auto same = std::find_if(ranked.begin() + owner + 1, ranked.end(), [&](const Json& row) {
        return row.at("path") == primary.at("path");
    });
    if (same != ranked.end()) ranked.erase(same);
    const auto position = std::min<std::size_t>(ranked.size(), 2);
    ranked.insert(ranked.begin() + position, std::move(hit.row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

struct DescriptionWindow {
    SourceVocabulary vocabulary;
    std::set<sqlite3_int64> inspected;

    void consider(const SourcePassageQuery& query, sqlite3_int64 id, const Json& row, Statement& projection) {
        if (inspected.size() == kDescriptionWindow || inspected.contains(id)) return;
        const auto& path = row.at("path").get_ref<const std::string&>();
        const bool documentation = source_documentation_path(path);
        if (!documentation && !test_source_path(path)) return;
        const auto indexed = projected_row(projection, id);
        require(indexed.has_value(), "source-discovery-row-binding");
        inspected.insert(id);
        vocabulary.observe(query, fragment_text(*indexed, row), documentation ?
            SourceVocabulary::Origin::documentation : SourceVocabulary::Origin::test, path, row.at("start_line").get<int>());
    }
};

// A typed binding or a destructured parameter may have no simple header.
// Reparse only the exact, complete declaration in the verified window. An
// identifier use, a forward export or a partial tree cannot prove ownership.
std::optional<std::size_t> script_binding(std::string_view text, int first,
                                          const SourceVocabulary::Target& target) {
    if (target.line < first || target.end_line < target.line || target.behavioral) return {};
    std::size_t start = 0;
    for (int line = first; line < target.line; ++line) {
        const auto newline = text.find('\n', start);
        if (newline == text.npos) return {};
        start = newline + 1;
    }
    const auto body = text.substr(start, 1024);
    std::size_t end = 0;
    for (int i = 0; i <= target.end_line - target.line; ++i) {
        if (end >= body.size()) return {};
        const auto newline = body.find('\n', end);
        if (newline == body.npos && start + body.size() < text.size()) return {};
        end = newline == body.npos ? body.size() : newline + 1;
    }
    const auto parsed = inspect_source_syntax(body.substr(0, end), target.path);
    if (!parsed.complete || parsed.language != "ts") return {};
    for (const auto& binding : parsed.relations) {
        if (binding.domain == SyntaxRelationDomain::script_export && binding.definition &&
            binding.name == target.name && binding.line == 1 && binding.end_line == target.end_line - target.line + 1)
            return start;
    }
    return {};
}

// A resolved call restricts the search to an admitted file and declaration
// line. The graph is only a locator. Verify the actual declaration header even
// when the same spelling occurs in another module or a restored cache.
std::optional<PassageHit> bound_implementation(sqlite3* db, const std::string& table,
        const SourcePreference& preference, const SourceVocabulary& vocabulary,
        std::span<const SourceConcepts::File> files, Statement& projection,
        const auto& locate, std::size_t& opened, const std::optional<SourceVocabulary::Target>& target) {
    if (!target || target->name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")
                       != target->name.npos) return {};
    const auto file = std::find_if(files.begin(), files.end(), [&](const auto& item) {
        return *item.path == target->path;
    });
    if (file == files.end()) return {};
    const auto following_file = file + 1;
    const auto stop = following_file == files.end() ? std::numeric_limits<sqlite3_int64>::max() : following_file->first;
    auto search = prepare(db, ("SELECT rowid FROM " + table + " WHERE " + table +
        " MATCH ? AND rowid>=? AND rowid<? ORDER BY rowid LIMIT 64").c_str());
    bind_text(search, 1, "\"" + target->name + "\"");
    require(sqlite3_bind_int64(search.get(), 2, file->first) == SQLITE_OK &&
            sqlite3_bind_int64(search.get(), 3, stop) == SQLITE_OK, "source-discovery-sql");
    int rc;
    std::optional<PassageHit> local;
    while ((rc = source_sql_step(search.get(), "source declaration")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(search.get(), 0);
        Json row = locate(id);
        require(row.at("path") == target->path, "source-discovery-row-binding");
        const int first = row.at("start_line").get<int>();
        if (target->line && first > target->line) return {};
        if (row.at("end_line").get<int>() < target->line) continue;
        if (opened >= kReferenceWindow) return {};
        const auto indexed = projected_row(projection, id);
        require(indexed.has_value(), "source-discovery-row-binding");
        auto text = fragment_text(*indexed, row);
        ++opened;
        if (text.find(target->name) == text.npos) continue;
        auto match = preference.passages->reference(text, target->name, 6, false, {});
        // A declaration may straddle two partitions. Only a contiguous,
        // verified continuation can distinguish a header from a prototype.
        std::string joined;
        const bool from_glossary = target->line && preference.terminology == target;
        const bool bound_range = target->line && target->end_line >= target->line && !target->behavioral;
        const bool spans = bound_range && target->end_line > row.at("end_line").get<int>();
        const bool python = from_glossary && target->path.ends_with(".py") && !target->behavioral;
        std::size_t line_start = 0;
        if (python || (!match.header && (from_glossary || spans))) {
            for (int line = first; line < target->line; ++line) {
                const auto newline = text.find('\n', line_start);
                if (newline == text.npos) return {};
                line_start = newline + 1;
            }
            if (line_start >= text.size()) return {};
        }
        if (!match.header && (from_glossary || spans || text.ends_with(')')) && opened < kReferenceWindow && id < stop - 1) {
            require(row.at("span_hash") == fnv1a64(text), "source-discovery-row-binding");
            joined = text;
            if (const auto next = projected_row(projection, id + 1)) {
                ++opened;
                const auto following = locate(id + 1);
                require(following.at("path") == target->path &&
                        following.at("source_content_hash") == row.at("source_content_hash") &&
                        following.at("byte_start") == row.at("byte_end"), "source-discovery-row-binding");
                const auto body = fragment_text(*next, following);
                require(following.at("span_hash") == fnv1a64(body), "source-discovery-row-binding");
                if (from_glossary || spans) joined.append(body);
                else {
                    const auto brace = body.find_first_not_of(" \t\r\n");
                    if (brace != body.npos && body[brace] == '{') joined.append(body.substr(0, brace + 1));
                }
            }
            text = joined;
            if (from_glossary || spans) text = text.substr(0, line_start + 1024);
            match = preference.passages->reference(text, target->name, 6, false, {});
            if (match.header && !from_glossary && text.size() - *match.header >= 1024) return {};
        }
        // A decorator can own the first line, and a typed Python signature
        // can contain nested calls. Only accept the exact indexed name at
        // the observed start, within the same checked window.
        if (python) {
            const auto lead = python_lead(text.substr(line_start, 1024), target->name);
            if (lead.name_end) match = {6, line_start};
        }
        if (!match.header && bound_range) match.header = script_binding(text, first, *target);
        if (!target->line) {
            if (!match.header) continue;
            if (local || row.at("range_origin") != "syntax-partition") return {};
            // Reject overloaded names even within the same projection.
            const auto end = text.find('\n', *match.header);
            if (end != text.npos && preference.passages->reference(text.substr(end + 1), target->name, 6, false, {}).header)
                return {};
            local = PassageHit{match, id, std::move(row), !joined.empty()};
            continue;
        }
        if (!match.header || first + std::count(text.begin(), text.begin() + *match.header, '\n') != target->line)
            return {};
        // Preserve the local producer shown alongside a previously matched
        // assertion, but verify the subject's own location before widening.
        if (target->behavioral)
            return PassageHit{match, id, std::move(row), !joined.empty(), target->behavioral, target->end_line};
        for (const auto& clue : vocabulary.clues()) {
            if (clue.name != target->name || clue.setup.empty()) continue;
            auto expanded = preference.passages->reference(text, target->name, clue.strength, false, clue.setup);
            if (expanded.header && *expanded.header < *match.header)
                return PassageHit{expanded, id, std::move(row), !joined.empty()};
        }
        return PassageHit{match, id, std::move(row), !joined.empty()};
    }
    require(rc == SQLITE_DONE, "source-discovery-sql");
    return local;
}

std::optional<PassageHit> referenced_implementation(sqlite3* db, const std::string& table,
        const SourcePassageQuery& query, const SourceVocabulary& vocabulary, const InspectedPassages& inspected,
        Statement& projection, const auto& locate, std::size_t& opened) {
    if (vocabulary.clues().empty()) return {};
    auto search = prepare(db, ("SELECT rowid FROM " + table + " WHERE " + table +
        " MATCH ? ORDER BY rowid LIMIT 65").c_str());
    // First collect row IDs only. If too many would need projection, the
    // entire declaration-only probe must fit. Never pick a partial winner.
    const auto candidates = [&](const std::string& expression) {
        std::vector<sqlite3_int64> ids;
        require(sqlite3_reset(search.get()) == SQLITE_OK, "source-discovery-sql");
        bind_text(search, 1, expression);
        int rc;
        while ((rc = source_sql_step(search.get(), "source vocabulary")) == SQLITE_ROW)
            ids.push_back(sqlite3_column_int64(search.get(), 0));
        require(rc == SQLITE_DONE, "source-discovery-sql");
        return ids;
    };
    std::map<sqlite3_int64, Json> metadata;
    const auto eligible = [&](sqlite3_int64 id) -> const Json* {
        auto [entry, inserted] = metadata.try_emplace(id);
        if (inserted) entry->second = locate(id);
        const auto& path = entry->second.at("path").get_ref<const std::string&>();
        return source_implementation_candidate(path) ? &entry->second : nullptr;
    };
    auto ids = candidates(vocabulary.expression(false));
    const auto fits = [&] {
        if (ids.size() > 64) return false;
        if (ids.size() + opened <= kReferenceWindow) return true;
        std::size_t needed = 0;
        for (const auto id : ids)
            if (!inspected.contains(id) && eligible(id) && ++needed + opened > kReferenceWindow) return false;
        return true;
    };
    const bool narrow = !fits();
    if (narrow) {
        ids = candidates(vocabulary.declaration_expression());
        if (!fits()) return {};
    }
    std::optional<PassageHit> best;
    bool tied = false;
    for (const auto id : ids) {
        const auto* candidate = eligible(id);
        if (!candidate) continue;
        const Json& row = *candidate;
        const auto& path = row.at("path").get_ref<const std::string&>();
        const auto found = inspected.find(id);
        std::string_view text;
        if (found != inspected.end()) text = found->second.text;
        else {
            if (opened == kReferenceWindow) return {};
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            // A discarded reference must not become fresh evidence for
            // the ordinary lexical or alias rankings.
            text = fragment_text(*indexed, row);
            ++opened;
        }
        for (const auto& clue : vocabulary.clues()) {
            if (narrow && clue.strength < vocabulary.clues().front().strength) break;
            if (text.find(clue.name) == text.npos) continue;
            const auto match = query.reference(text, clue.name, clue.strength, !narrow && clue.documented, clue.setup);
            if (!match.strength) continue;
            if (!best || match.strength > best->match.strength) {
                best = PassageHit{match, id, row};
                tied = false;
            } else if (best->match.strength == match.strength && best->row.at("path") != path) {
                tied = true;
            }
        }
    }
    if (tied) return {};
    return best;
}

void add_reference(PassageHit& hit, Statement& projection, const auto& locate, Json& ranked) {
    const auto begin = hit.row.at("byte_start").get<std::size_t>();
    const auto end = hit.row.at("byte_end").get<std::size_t>();
    if (hit.match.header) {
        // A selected excerpt may already show the statements below this
        // header. Keep both ranges by ending at the preceding whole line.
        // A split signature still needs its original verified continuation.
        auto stop = std::numeric_limits<std::size_t>::max();
        if (!hit.split_header) {
            const auto header = begin + *hit.match.header;
            for (const auto& row : ranked) {
                if (row.at("path") != hit.row.at("path")) continue;
                const auto at = row.at("byte_start").get<std::size_t>();
                if (at > header) stop = std::min(stop, at);
            }
        }
        if (!align_passage(hit, projection, locate, PassageKind::declaration, stop)) return;
        hit.row["range_origin"] = "referenced-definition";
    } else hit.row["range_origin"] = "documented-key";
    std::size_t prior = 0;
    Json* incomplete = nullptr;
    const auto pos = std::min<std::size_t>(3, ranked.size());
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        auto& row = ranked[i];
        if (row.at("path") != hit.row.at("path")) continue;
        ++prior;
        // Keep any lexical evidence that already contains the complete
        // verified window, including the neighboring lines it selected.
        if (hit.behavioral && row.at("byte_start") <= hit.row.at("byte_start") &&
            row.at("byte_end") >= hit.row.at("byte_end")) {
            if (i > pos) std::rotate(ranked.begin() + pos, ranked.begin() + i, ranked.begin() + i + 1);
            return;
        }
        // The lexical result may end midway through the signature. Replace
        // that exact partition in place, never an independently chosen span.
        if (hit.split_header && row.at("byte_start") == begin && row.at("byte_end") == end &&
            row.at("range_origin") == "syntax-partition" && hit.row.at("byte_end") > end)
            incomplete = &row;
        else if (row.at("byte_start") < hit.row.at("byte_end") && row.at("byte_end") > hit.row.at("byte_start")) return;
    }
    if (incomplete) { *incomplete = std::move(hit.row); return; }
    if (prior >= 2) return;
    ranked.insert(ranked.begin() + pos, std::move(hit.row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

Statement operation_shortlist(sqlite3* db, const std::string& table, const std::string& expression) {
    auto search = prepare(db, ("SELECT rowid,bm25(" + table + ") FROM " + table +
        " WHERE " + table + " MATCH ? ORDER BY 2,rowid LIMIT 32").c_str());
    bind_text(search, 1, expression);
    return search;
}

struct AssociationCandidate {
    sqlite3_int64 id;
    Json row;
    SourcePassageQuery::AssociationHit hit;
};

std::optional<PassageHit> select_association(const std::vector<AssociationCandidate>& associated,
                                              Statement& projection, const auto& locate) {
    std::optional<PassageHit> best;
    bool tied = false;
    std::size_t stop = 0;
    for (const auto& candidate : associated) {
        const auto& match = candidate.hit;
        unsigned corroboration = 0;
        bool adjacent = false;
        for (const auto& peer : associated) {
            if (candidate.id == peer.id || std::popcount(match.topics & peer.hit.topics) < 2) continue;
            if (candidate.id < peer.id && peer.id - candidate.id == 1 && match.tail && peer.hit.head_evidence &&
                candidate.row.at("path") == peer.row.at("path") && candidate.row.at("byte_end") == peer.row.at("byte_start") &&
                match.topics == peer.hit.topics && (match.diagnostic.empty() || match.diagnostic == peer.hit.diagnostic)) {
                adjacent = true;
                corroboration = std::max(corroboration, 10U);
            }
            if (!match.diagnostic.empty() && match.diagnostic == peer.hit.diagnostic)
                corroboration = std::max(corroboration, 12U);
            if (!match.declaration.empty() &&
                std::find(peer.hit.calls.begin(), peer.hit.calls.end(), match.declaration) != peer.hit.calls.end())
                corroboration = std::max(corroboration, 16U);
        }
        if (!corroboration && !match.supported) continue;
        const auto score = match.strength + corroboration;
        if (!best || score > best->match.strength) {
            auto start = adjacent ? std::optional(match.tail) : std::nullopt;
            stop = std::numeric_limits<std::size_t>::max();
            if (match.end) {
                start = match.begin;
                stop = candidate.row.at("byte_start").get<std::size_t>() + match.end;
            }
            best = PassageHit{{score, start}, candidate.id, candidate.row};
            tied = false;
        } else if (score == best->match.strength && candidate.row.at("path") != best->row.at("path")) tied = true;
    }
    if (tied) return {};
    if (best && best->match.header) align_passage(*best, projection, locate, PassageKind::detail, stop);
    return best;
}

// Intersect a lexical nomination with the declaration that owns the
// evidence. An adjacent partition may supply the signature but never
// a different file, generation or another operation's evidence.
SourcePassageQuery::OperationHit scoped_operation_hit(
        const SourcePassageQuery& query, const std::vector<SourceTerminology::Range>& ranges,
        std::string_view text, const std::string& path, int first, std::size_t prefix, bool& tied) {
    const auto offsets = source_line_offsets(text);
    SourcePassageQuery::OperationHit best;
    int through = 0;
    for (auto it = ranges.begin(); it != ranges.end(); ++it) {
        const auto& range = *it;
        const auto next = std::next(it);
        const auto known_through = std::max(range.first, range.last);
        const bool ambiguous = through >= range.first || (next != ranges.end() && next->first <= known_through);
        through = std::max(through, known_through);
        if (ambiguous || range.first < first) continue;
        const auto start = static_cast<std::size_t>(range.first - first);
        if (start + 1 >= offsets.size()) break;
        const auto begin = offsets[start];
        const auto limit = range.last ? static_cast<std::size_t>(range.last - first + 1) :
            next == ranges.end() ? offsets.size() - 1 : static_cast<std::size_t>(next->first - first);
        auto end = offsets[std::min(offsets.size() - 1, limit)];
        if (end - begin > 1024) end = text.rfind('\n', begin + 1023) + 1;
        if (end <= begin || end <= prefix) continue;
        const auto part = text.substr(begin, end - begin);
        auto hit = query.operation_match(part, path, range.name, !range.last);
        if (!hit.strength) continue;
        if (hit.end) {
            end = begin + hit.end;
            if (end <= prefix) continue;
        }
        hit.strength += query.operation_owner(range.name);
        if (hit.strength > best.strength) {
            best = {hit.strength, begin, end};
            tied = false;
        } else if (hit.strength == best.strength && begin != best.begin) tied = true;
    }
    return best;
}

std::optional<PassageHit> probe_operation(sqlite3* db, const std::string& table, const SourceTerminology* owners,
        const SourcePassageQuery& query, const InspectedPassages& inspected, Statement& projection,
        const auto& locate, std::span<const SourceConcepts::File> partitions, std::size_t& opened) {
    std::vector<AssociationCandidate> associated;
    const bool association = !query.has_operation();
    std::vector<unsigned char> labels;
    const auto expression = association ? query.association_expression(labels) : query.operation_expression();
    if (expression.empty()) return {};
    auto search = association
        ? prepare(db, ("SELECT rowid,shin_pairs(" + table + ",?2),bm25(" + table + ") FROM " + table +
            " WHERE " + table + " MATCH ?1 ORDER BY 2 DESC,3,rowid LIMIT 32").c_str())
        : operation_shortlist(db, table, expression);
    if (association) {
        bind_text(search, 1, expression);
        require(sqlite3_bind_blob(search.get(), 2, labels.data(), static_cast<int>(labels.size()), SQLITE_TRANSIENT) == SQLITE_OK,
                "source-discovery-sql");
    }
    std::optional<PassageHit> best;
    bool tied = false;
    std::size_t extra = 0;
    int rc;
    while ((rc = source_sql_step(search.get(), "source operations")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(search.get(), 0);
        Json row = locate(id);
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!source_implementation_candidate(path)) continue;
        const bool fallback = row.at("range_origin") != "syntax-partition";
        if (association || query.scoped_operation()) {
            if (!source_program_path(path)) continue;
        } else if (fallback) continue;
        const int first = row.at("start_line").get<int>();
        std::vector<SourceTerminology::Range> ranges;
        if (query.scoped_operation()) {
            if (!owners) continue;
            ranges = owners->overlapping(path, first, row.at("end_line").get<int>(), query.accepts_declaration_starts());
            if (std::none_of(ranges.begin(), ranges.end(), [&](const auto& r) {
                    return query.eligible_owner(r.name, r.traits);
                }))
                continue;
        }
        const auto cached = inspected.find(id);
        std::string_view text;
        if (cached != inspected.end()) text = cached->second.text;
        else {
            if (extra >= kOperationProbes) continue;
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            text = fragment_text(*indexed, row);
            ++extra;
            ++opened;
        }
        if (association) {
            auto evidence = query.association_match(text, fallback);
            if (evidence.strength) associated.push_back({id, std::move(row), std::move(evidence)});
            continue;
        }
        std::string joined;
        std::size_t prefix = 0;
        auto last_partition = id;
        bool local_tie = false;
        SourcePassageQuery::OperationHit hit;
        if (query.scoped_operation()) {
            if (ranges.front().first <= first && id > 1 && row.at("byte_start") != 0 &&
                (ranges.front().first == first || query.operation_owner(ranges.front().name)) &&
                (ranges.front().first < first || !mentions_identifier(text.substr(0, text.find('\n')), ranges.front().name))) {
                if (extra >= kOperationProbes) continue;
                ++extra;
                ++opened;
                // Resetting the SQLite projection invalidates its current view.
                require(row.at("span_hash") == fnv1a64(text), "source-discovery-row-binding");
                joined.assign(text);
                const auto before = locate(id - 1);
                const auto prior = projected_row(projection, id - 1);
                require(prior.has_value() && before.at("path") == path &&
                        before.at("source_content_hash") == row.at("source_content_hash") &&
                        before.at("byte_end") == row.at("byte_start"), "source-discovery-row-binding");
                const auto leading = fragment_text(*prior, before);
                require(before.at("span_hash") == fnv1a64(leading), "source-discovery-row-binding");
                prefix = leading.size();
                joined.insert(0, leading);
                text = joined;
                row["byte_start"] = before.at("byte_start");
                row["start_line"] = before.at("start_line");
                row["span_hash"] = fnv1a64(text);
            }
            hit = scoped_operation_hit(query, ranges, text, path, row.at("start_line").get<int>(), prefix, local_tie);
            // The searchable terms can all be in the signature or setup.
            // Complete a split owner only if its first part did not already
            // prove the operation. Never combine more than two partitions.
            const auto& tail = ranges.back();
            const bool open_start = !tail.last && query.requests_properties() && query.eligible_owner(tail.name);
            if (!hit.strength && joined.empty() && extra < kOperationProbes &&
                tail.first >= first && (open_start || tail.last > row.at("end_line").get<int>()) &&
                (query.operation_owner(tail.name) || query.requests_properties())) {
                if (open_start) {
                    const auto boundary = std::upper_bound(partitions.begin(), partitions.end(), id,
                        [](auto value, const auto& file) { return value < file.first; });
                    if (boundary != partitions.end() && boundary->first == id + 1) continue;
                }
                require(row.at("span_hash") == fnv1a64(text), "source-discovery-row-binding");
                joined.assign(text);
                prefix = joined.size();
                const auto next = projected_row(projection, id + 1);
                ++extra;
                ++opened;
                // A glossary start alone makes no promise of a continuation.
                if (open_start && !next) continue;
                const auto following = locate(id + 1);
                require(next.has_value() && following.at("path") == path &&
                        following.at("source_content_hash") == row.at("source_content_hash") &&
                        following.at("byte_start") == row.at("byte_end"), "source-discovery-row-binding");
                const auto rest = fragment_text(*next, following);
                require(following.at("span_hash") == fnv1a64(rest), "source-discovery-row-binding");
                joined.append(rest);
                text = joined;
                row["span_hash"] = fnv1a64(text);
                last_partition = id + 1;
                hit = scoped_operation_hit(query, ranges, text, path, first, prefix, local_tie);
            }
        } else hit = query.operation_match(text, path);
        if (!hit.strength) continue;
        const auto strength = hit.strength;
        if (!best || strength > best->match.strength) {
            if (hit.end) {
                require(hit.begin < hit.end && hit.end <= text.size() && (!hit.begin || text[hit.begin - 1] == '\n') &&
                        text[hit.end - 1] == '\n' && fnv1a64(text) == row.at("span_hash").get<std::string>(),
                        "source-discovery-row-binding");
                const auto excerpt = text.substr(hit.begin, hit.end - hit.begin);
                const auto start = row.at("byte_start").get<std::size_t>();
                const auto line = row.at("start_line").get<std::size_t>() +
                    static_cast<std::size_t>(std::count(text.begin(), text.begin() + hit.begin, '\n'));
                row["byte_start"] = start + hit.begin;
                row["byte_end"] = start + hit.end;
                row["start_line"] = line;
                row["end_line"] = line + std::count(excerpt.begin(), excerpt.end() - 1, '\n');
                row["span_hash"] = fnv1a64(excerpt);
                row["range_origin"] = "implementation-detail";
            }
            best = PassageHit{{strength, std::nullopt}, last_partition, std::move(row), !joined.empty() && hit.begin < prefix};
            tied = local_tie;
        } else if (strength == best->match.strength &&
                   (local_tie || best->row.at("path") != path || (query.scoped_operation() &&
                    best->row.at("byte_start") != row.at("byte_start").get<std::size_t>() + hit.begin))) tied = true;
    }
    require(rc == SQLITE_DONE, "source-discovery-sql");
    if (association) return select_association(associated, projection, locate);
    if (tied) return {};
    return best;
}

// Check a local explanation during the normal vocabulary pass. A strong
// comment can describe the code beside it even if there is no named callee.
std::optional<PassageHit> collect_vocabulary(const SourcePassageQuery& query, SourceVocabulary& vocabulary,
        const InspectedPassages& inspected, const auto& locate, bool check_comments) {
    std::optional<PassageHit> best;
    bool tied = false;
    for (const auto& [id, part] : inspected) {
        if (part.text.find("//") == part.text.npos && part.text.find("# ") == part.text.npos) continue;
        if (!vocabulary.observe(query, part.text, SourceVocabulary::Origin::implementation) || !check_comments) continue;
        const auto score = query.explanation_score(part.text);
        if (!score || (best && score < best->match.strength)) continue;
        Json row = locate(id);
        if (row.at("range_origin") != "syntax-partition") continue;
        if (best && score == best->match.strength) {
            if (best->row.at("path") != part.path) tied = true;
        } else {
            best = PassageHit{{score, std::nullopt}, id, std::move(row)};
            tied = false;
        }
    }
    if (tied) return {};
    return best;
}

void add_operation(PassageHit& hit, Json& ranked, const auto& locate) {
    auto& row = hit.row;
    std::size_t count = 0;
    const auto position = std::min<std::size_t>(3, ranked.size());
    Json* partial = nullptr;
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        auto& other = ranked[i];
        if (other.at("path") != row.at("path")) continue;
        if (other.at("byte_start") < row.at("byte_end") && other.at("byte_end") > row.at("byte_start")) {
            // A partition may also include unrelated neighbors. In a
            // supplementary slot, deliver just the verified operation so
            // those neighbors cannot crowd it out of the client view.
            if (!hit.split_header && i >= position && row.at("range_origin") == "implementation-detail" &&
                other.at("range_origin") == "syntax-partition" &&
                other.at("byte_start") <= row.at("byte_start") && other.at("byte_end") >= row.at("byte_end")) {
                const auto original = locate(hit.id);
                if (original.at("byte_start") == other.at("byte_start") &&
                    original.at("byte_end") == other.at("byte_end") &&
                    original.at("span_hash") == other.at("span_hash")) other = std::move(row);
            }
            // A matching lexical partition may contain only the signature
            // or only its body. Replace only that exact partition in place.
            if (hit.split_header && other.at("range_origin") == "syntax-partition") {
                const auto original = locate(hit.id - (other.at("byte_start") <= row.at("byte_start") ? 1 : 0));
                if (original.at("byte_start") == other.at("byte_start") &&
                    original.at("byte_end") == other.at("byte_end")) {
                    if (partial) return;
                    partial = &other;
                    continue;
                }
            }
            if (i > position) std::rotate(ranked.begin() + position, ranked.begin() + i, ranked.begin() + i + 1);
            return;
        }
        if (++count >= 2) return;
    }
    if (partial) { *partial = std::move(row); return; }
    ranked.insert(ranked.begin() + position, std::move(row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

Json supplement_passages(const SourcePassageQuery& query, SourceConcepts::Ranking& ranking,
                         const InspectedPassages& inspected, Statement& projection, const auto& locate,
                         bool distinct_paths_first, bool named_lead, std::size_t extra_projections, Json ranked) {
    // Alias hints never launch an extra search or open another file. A
    // candidate still needs an original term in its own code.
    std::map<std::string_view, PassageAliases> vocabulary;
    for (const auto& [id, part] : inspected) {
        if (part.text.find("using") != std::string::npos || part.text.find("type") != std::string::npos ||
            part.text.find("import") != std::string::npos) vocabulary[part.path].observe(part.text);
    }
    for (const auto& [id, part] : inspected) {
        const auto file = vocabulary.find(part.path);
        if (file == vocabulary.end() || file->second.empty()) continue;
        if (std::none_of(ranking.rows.begin(), ranking.rows.end(), [&](const auto& row) { return row.id == id; }))
            ranking.rows.push_back({id, 0});
    }
    std::vector<PassageHit> alternatives;
    require(inspected.size() + extra_projections <= kPassageWindow, "source-discovery-passage-budget");
    auto available = kPassageWindow - inspected.size() - extra_projections;
    for (const auto& [id, nearby] : ranking.rows) {
        const auto cached = inspected.find(id);
        if (cached == inspected.end() && !available) continue;
        Json row;
        std::string_view text, path;
        if (cached != inspected.end()) {
            text = cached->second.text;
            path = cached->second.path;
        } else {
            row = locate(id);
            path = row.at("path").get_ref<const std::string&>();
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            text = fragment_text(*indexed, row);
            --available;
        }
        const auto aliases = vocabulary.find(path);
        const auto evidence = query.support(text, path, ranking,
            aliases == vocabulary.end() || aliases->second.empty() ? nullptr : &aliases->second, named_lead);
        if (!evidence.score) continue;
        if (cached != inspected.end()) row = locate(id);
        alternatives.push_back({{static_cast<unsigned>(evidence.score + nearby), evidence.header}, id, std::move(row)});
    }
    if (alternatives.empty()) return ranked;
    std::stable_sort(alternatives.begin(), alternatives.end(), [](const auto& a, const auto& b) {
        return a.match.strength > b.match.strength;
    });

    // Keep the first lexical excerpt intact. Further leading files can only
    // change excerpt for the strongest corroborated declaration. Offer up to
    // four alternatives and keep the two-per-file limit when filling gaps.
    const auto path_of = [](const Json& row) -> const std::string& { return row.at("path").get_ref<const std::string&>(); };
    std::size_t prefix = std::min<std::size_t>(1, ranked.size());
    if (ranked.size() > 1 && source_implementation_candidate(path_of(ranked[0]))) ++prefix;
    while (prefix < kSourceCandidates / 2 && prefix < ranked.size() &&
           source_implementation_candidate(path_of(ranked[prefix]))) ++prefix;
    std::set<std::string> used;
    for (std::size_t i = 0; i < prefix; ++i) used.insert(path_of(ranked[i]));
    Json selected = Json::array();
    const auto append = [&](const Json& row) {
        if (selected.size() == kSourceCandidates) return;
        std::size_t count = 0;
        for (const auto& prior : selected) {
            if (path_of(prior) != path_of(row)) continue;
            if (++count == 2 || (prior.at("byte_start") < row.at("byte_end") &&
                row.at("byte_start") < prior.at("byte_end"))) return;
        }
        selected.push_back(row);
    };
    std::size_t aligned = 0;
    const auto append_alternative = [&](PassageHit& hit) {
        if (hit.match.header && aligned < 2) {
            align_passage(hit, projection, locate);
            ++aligned;
        }
        append(hit.row);
    };
    auto& best = alternatives.front();
    bool offered = false;
    for (std::size_t i = 0; i < prefix; ++i) {
        const auto& row = ranked[i];
        // Two leading rows can belong to the same file. The header offset
        // belongs to the original partition and can only be applied once.
        if (i && !offered && row.at("range_origin") != "implementation-window" && best.match.header &&
            path_of(best.row) == path_of(row) && path_of(best.row) != path_of(ranked[0])) {
            append_alternative(best);
            offered = true;
        } else append(row);
    }
    for (auto& alternative : alternatives) {
        if (!used.insert(path_of(alternative.row)).second) continue;
        append_alternative(alternative);
        if (selected.size() >= prefix + kSourceCandidates / 2) break;
    }
    if (distinct_paths_first) {
        for (std::size_t i = prefix; i < ranked.size(); ++i)
            if (used.insert(path_of(ranked[i])).second) append(ranked[i]);
    }
    for (std::size_t i = prefix; i < ranked.size(); ++i) append(ranked[i]);
    return selected;
}

// Bind a description split from its declaration by the partitioner.
// The next row must be part of the same snapshot and begin with a single
// known declaration. Preserve the entire original lexical hit and its rank.
struct DocumentedBoundary {
    sqlite3_int64 id;
    std::string_view name;
    std::string text;

    void join(Json& ranked, Statement& projection, const auto& locate) {
        const Json span = locate(id);
        for (auto& row : ranked) {
            if (row.at("path") != span.at("path") || row.at("byte_start") != span.at("byte_start") ||
                row.at("byte_end") != span.at("byte_end") || row.at("range_origin") != span.at("range_origin")) continue;
            if (std::any_of(ranked.begin(), ranked.end(), [&](const Json& r) {
                return r.at("path") == row.at("path") && r.at("byte_start") >= row.at("byte_end");
            })) return;
            const auto indexed = projected_row(projection, id + 1);
            if (!indexed || !indexed->starts_with(row.at("path").get<std::string>() + "\n")) return;
            const Json next = locate(id + 1);
            const int last = row.at("end_line").get<int>();
            require(next.at("path") == row.at("path") && next.at("source_content_hash") == row.at("source_content_hash") &&
                    next.at("byte_start") == row.at("byte_end") && row.at("span_hash") == fnv1a64(text) &&
                    next.at("start_line") == last + text.ends_with('\n'),
                    "source-discovery-row-binding");
            const auto body = fragment_text(*indexed, next);
            require(next.at("span_hash") == fnv1a64(body), "source-discovery-row-binding");
            // A syntax chunk may own either side of a line break.
            std::size_t gap = 0;
            if (!text.ends_with('\n')) {
                if (body.starts_with("\r\n")) gap = 2;
                else if (body.starts_with('\n')) gap = 1;
                else return;
            }
            const auto eol = body.find('\n', gap);
            if (eol == body.npos || text.size() + eol + 1 > 1024) return;
            const auto header = body.substr(0, eol + 1);
            if (!mentions_identifier(source_code_only(header), name)) return;
            row["byte_end"] = row.at("byte_end").get<std::size_t>() + header.size();
            row["end_line"] = last + 1;
            text.append(header);
            row["span_hash"] = fnv1a64(text);
            row["range_origin"] = "implementation-window";
            return;
        }
    }
};

std::optional<SourcePostings::Window> resident_prefix(
        sqlite3* db, SourceTokenCounts counts, SourcePostings& postings, std::span<const SourcePostings::Term> terms,
        std::size_t limit, SteadyClock::time_point deadline, std::size_t reserved_bytes = 0) {
    if (postings.allocated()) return postings.first_page(db, counts, terms, limit, deadline);
    // A timeout during the initial scan or cache adjustment must not
    // leave a resident allocation outside the page-cache budget.
    SourcePostings pending;
    auto result = pending.first_page(db, counts, terms, limit, deadline);
    if (pending.allocated()) {
        set_search_cache(db, counts.lengths.size(), SourcePostings::budget + reserved_bytes);
        postings = std::move(pending);
    }
    return result;
}

// Use only ranked locators. A second program match can be the calculation
// behind a write, even when both occur in the same file. Preserve the best
// documentation and never displace a non-document or a bound declaration.
bool program_match(const std::string& path) {
    return source_program_path(path) && source_implementation_candidate(path);
}

constexpr std::size_t code_slots = 2;

bool prose_saturated(const Json& ranked, bool separate) {
    std::size_t other = 0;
    for (const auto& row : ranked)
        if ((separate ? program_match(row.at("path").get_ref<const std::string&>()) :
             !source_documentation_path(row.at("path").get_ref<const std::string&>())) && ++other == code_slots)
            return false;
    return true;
}

void balance_code_matches(Json& ranked, std::vector<Json>& extra, bool separate) {
    if (extra.empty() || ranked.size() != kSourceCandidates || !prose_saturated(ranked, separate)) return;
    const auto program = [&](const Json& r) {
        const auto& path = r.at("path").get_ref<const std::string&>();
        return separate ? program_match(path) : !source_documentation_path(path);
    };
    auto cursor = std::stable_partition(ranked.begin(), ranked.end(), program);
    for (auto& row : extra) {
        std::move_backward(cursor, ranked.end() - 1, ranked.end());
        *cursor++ = std::move(row);
    }
}

// A secondary constraint can be swamped by frequent application names.
// Match it independently in the same indexed directory as a selected
// implementation. This nominates a passage, never a verified call edge.
void include_size_guard(sqlite3* db, const std::string& table, Statement& projection,
                        const auto& locate, Json& ranked) {
    if (ranked.empty()) return;
    std::set<std::string> owners, folders;
    for (const auto& row : ranked) {
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!program_match(path)) continue;
        owners.insert(path);
        const auto slash = path.rfind('/');
        if (slash != path.npos) folders.insert(path.substr(0, slash));
    }
    if (folders.empty()) return;
    auto matches = operation_shortlist(db, table,
        R"fts("limit" AND ("size" OR "length" OR "byte" OR "buffer"))fts");
    Json choice;
    std::string operand;
    std::size_t opened = 0;
    int rc;
    while ((rc = source_sql_step(matches.get(), "size constraint")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(matches.get(), 0);
        Json row = locate(id);
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!program_match(path) || path.rfind('/') == path.npos ||
            !folders.contains(path.substr(0, path.rfind('/')))) continue;
        // Inspect from the start of the file so a partition inside a block
        // comment cannot impersonate a guard.
        if (row.at("byte_start") != 0) continue;
        if (++opened > kGuardProbes) return;
        const auto body = projected_row(projection, id);
        require(body.has_value(), "source-discovery-row-binding");
        const auto observed = size_guard_operand(fragment_text(*body, row));
        if (observed.empty()) continue;
        operand = observed;
        if (owners.contains(path) || !choice.is_null()) return;
        row["bm25"] = sqlite3_column_double(matches.get(), 1);
        choice = std::move(row);
    }
    require(rc == SQLITE_DONE, "source-discovery-sql");
    if (choice.is_null()) return;
    // Directory proximity alone is not evidence. A selected implementation
    // in that directory must also spell a member access on this owner.
    const auto& path = choice.at("path").get_ref<const std::string&>();
    const auto folder = path.substr(0, path.rfind('/') + 1);
    const auto stem = path.substr(folder.size(), path.rfind('.') - folder.size());
    if (stem.size() < 3 || stem.size() > 80 || stem.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != stem.npos) return;
    auto uses = operation_shortlist(db, table, "\"" + stem + "\"");
    bool supported = false;
    while ((rc = source_sql_step(uses.get(), "size constraint owner")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(uses.get(), 0);
        const Json row = locate(id);
        const auto& other = row.at("path").get_ref<const std::string&>();
        if (!owners.contains(other) || other.substr(0, other.rfind('/') + 1) != folder) continue;
        if (++opened > kGuardProbes) return;
        const auto body = projected_row(projection, id);
        require(body.has_value(), "source-discovery-row-binding");
        const auto code = source_code_only(fragment_text(*body, row));
        if (mentions_identifier(code, stem + "." + operand)) {
            supported = true;
            break;
        }
    }
    require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    if (!supported) return;
    const auto at = std::min<std::size_t>(ranked.size(), 1 + code_slots);
    ranked.insert(ranked.begin() + static_cast<Json::difference_type>(at), std::move(choice));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
}

Json rank_source_fragments(sqlite3* db, const std::string& table, const std::string& expression,
                           bool distinct_paths_first, const auto& locate, bool workspace_configuration,
                           const SourceOperationQuery* operation, SourcePreference& preference, Json ranked,
                           std::span<const SourceConcepts::File> partitions, DescriptionWindow descriptions = {},
                           SourceTokenCounts counts = {}, SourcePostings* postings = nullptr,
                           std::span<const SourcePostings::Term> terms = {}, SteadyClock::time_point deadline = {},
                           std::size_t prior_projections = 0) {
    // Temporary route fragments are replaced on each query and must never
    // share lengths with chunks, even when their row IDs happen to match.
    Statement search(nullptr, sqlite3_finalize);
    const auto* passages = preference.passages;
    const bool broaden = passages && passages->concepts().active();
    const bool constrained = passages && passages->has_constraint();
    const bool short_description = !broaden && preference.terminology.has_value();
    const bool probe_fields = passages && !broaden && !short_description && !constrained &&
                              !preference.actions.field_expression().empty();
    const auto reserved = constrained ? kReferenceWindow + (passages->has_operation() ? kOperationProbes : 0) :
                          short_description ? kReferenceWindow : probe_fields ? kOperationProbes : 0;
    std::optional<DocumentedBoundary> boundary;
    InspectedPassages inspected_rows, guard_rows;
    std::vector<std::pair<sqlite3_int64, Json>> prose;
    std::vector<PassageHit> hits;
    SourceActions::Scores best_actions{};
    std::array<Json, 2> action_rows;
    Json family_match;
    bool ambiguous_family = false;
    const auto consider_actions = [&](const Json& candidate, std::string_view text) {
        const auto& path = candidate.at("path").get_ref<const std::string&>();
        if (!program_match(path)) return;
        const auto scores = preference.actions.passage(*passages, path, text);
        for (std::size_t i = 0; i < scores.size(); ++i)
            if (scores[i] > best_actions[i]) {
                best_actions[i] = scores[i];
                action_rows[i] = candidate;
            }
    };
    // An ambiguous or unconfirmed property query resumes ordinary search.
    // Charge each projected body, even if it appears in both shortlists.
    static_assert(kFileWindow + kSupplementReserve < kPassageWindow);
    require(prior_projections <= kFileWindow, "source-discovery-passage-budget");
    const bool guard_slot = preference.size_guard && passages && ranked.empty() && !operation;
    if (guard_slot) prior_projections += kGuardProbes;
    const auto available = kPassageWindow - prior_projections;
    const auto window = passages || preference.condition ? available : kOperationWindow;
    // Access bodies by row ID so sorting FTS hits never buffers source text.
    // Reuse verified lexical projections if the two shortlists overlap.
    auto projection = operation || passages || preference.condition || preference.test_terms
        ? prepare(db, ("SELECT body FROM " + table + " WHERE rowid=?").c_str())
        : Statement(nullptr, sqlite3_finalize);
    std::map<std::string, std::size_t> per_path;
    std::map<std::string, Json> operation_fragments;
    // A verified declaration replaces lexical excerpts from the same owner.
    for (const auto& row : ranked) per_path[row.at("path").get<std::string>()] = 2;
    // Look beyond the first eight locators for an explicitly requested file
    // type. This metadata-only pass does not enlarge the verification budget.
    const auto shortlist = preference.prefers_files() ? kSourceCandidates * 4 : kSourceCandidates;
    std::vector<Json> deferred;
    std::vector<Json> extra_code;
    // A second hit in the same owner can still be essential. Hold it as
    // the fallback when no independent implementation fits this window.
    std::optional<Json> same_owner;
    const auto admit_code = [&](const Json& row, std::size_t occurrence) {
        if (!preference.separate_owners || occurrence == 1) extra_code.push_back(row);
        else if (!same_owner) same_owner = row;
    };
    std::map<std::string, int> test_scores;
    const auto generic = preference.test_terms ?
        preference.test_terms->word_bits("check verify cover exercise tests spec integration regression unit e2e browser playwright") : 0;
    bool balance = preference.balance_code && ranked.empty();
    std::size_t inspected = 0;
    std::size_t condition_rows = 0;
    // The resident window replaces only the ordered SQL prefix. If it
    // lacks distinct files, resume at exactly the same offset in FTS5.
    const int prefix = static_cast<int>(passages || operation || preference.condition ? window : 4 * kSourceCandidates);
    const bool reuse = table == "chunks" && !counts.lengths.empty();
    auto resident = reuse && postings && !workspace_configuration
        ? resident_prefix(db, counts, *postings, terms, prefix, deadline) : std::nullopt;
    const auto page = [&](int limit, int skip) {
        if (!search) {
            const auto score = reuse ? "shin_chunk_score(chunks,?4)" : "bm25(" + table + ")";
            const auto sql = "SELECT rowid," + score + " AS score FROM " + table +
                " WHERE " + table + " MATCH ?1 ORDER BY " + (workspace_configuration ? "configuration_rank," : "") +
                "score,rowid LIMIT ?2 OFFSET ?3";
            search = prepare(db, sql.c_str());
            if (reuse) bind_source_token_counts(search.get(), 4, counts);
            bind_text(search, 1, expression);
        } else require(sqlite3_reset(search.get()) == SQLITE_OK, "source-discovery-sql");
        require(sqlite3_bind_int(search.get(), 2, limit) == SQLITE_OK &&
                sqlite3_bind_int(search.get(), 3, skip) == SQLITE_OK, "source-discovery-sql");
    };
    if (!resident) page(prefix, 0);
    bool continued = false;
    while (inspected < window || ranked.size() < kSourceCandidates) {
        SourcePostings::Hit hit;
        if (resident && inspected < resident->size()) hit = (*resident)[inspected];
        else {
            const auto rc = resident ? SQLITE_DONE : source_sql_step(search.get(), "fragment ranking");
            if (rc == SQLITE_DONE) {
                if (continued || inspected < static_cast<std::size_t>(prefix) || ranked.size() >= shortlist) break;
                resident.reset();
                page(-1, prefix);
                continued = true;
                continue;
            }
            require(rc == SQLITE_ROW, "source-discovery-sql");
            hit = {sqlite3_column_double(search.get(), 1), sqlite3_column_int64(search.get(), 0)};
        }
        const auto id = hit.second;
        Json candidate = locate(id);
        const auto& path = candidate.at("path").get_ref<const std::string&>();
        candidate["bm25"] = hit.first;
        ++inspected;
        const bool selecting_paths = ranked.size() < shortlist;
        const bool check_operation = operation && (selecting_paths || per_path.contains(path)) && !operation_fragments.contains(path);
        const bool check_passage = passages && inspected <= window - reserved - boundary.has_value() && (broaden ?
            inspected_rows.size() < available - kSupplementReserve && source_implementation_candidate(path) :
            !source_documentation_path(path));
        if (broaden && !check_passage && inspected <= window &&
            prose.size() + descriptions.inspected.size() < kDescriptionWindow && !descriptions.inspected.contains(id) &&
            (source_documentation_path(path) || test_source_path(path))) prose.emplace_back(id, candidate);
        // The condition-only route keeps the first lexical hit for each
        // admitted path. Inspect its rows in place and retain offsets only.
        const bool check_condition = preference.condition && inspected <= available &&
            condition_rows < available - kSupplementReserve &&
            (selecting_paths || per_path.contains(path)) &&
            source_implementation_candidate(path) && source_program_path(path);
        if ((check_operation || check_passage || check_condition) && inspected <= window) {
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            const auto text = fragment_text(*indexed, candidate);
            if (check_operation && source_fragment_matches_operation(*operation, text)) operation_fragments.emplace(path, candidate);
            if (check_condition) {
                ++condition_rows;
                preference.condition->predicate_score(text, path, SourcePassageQuery::PredicateScope::branches_only,
                    &preference.branches, candidate.at("byte_start").get<std::size_t>());
            }
            if (check_passage) {
                // The package name can match imports in many files. Only
                // consider an actual member call in this same projection.
                if (!ambiguous_family && !preference.family_verb.empty() && program_match(path) &&
                    family_call_site(text, preference.family, preference.family_verb)) {
                    if (family_match.is_null()) family_match = candidate;
                    else ambiguous_family = true;
                }
                // Reuse these projections for both clauses.
                if (preference.actions.active()) consider_actions(candidate, text);
                if (broaden) inspected_rows.emplace(id,
                    InspectedPassage{path, std::string(text), candidate.at("byte_start").get<std::size_t>()});
                if (constrained && descriptions.inspected.size() < kDescriptionWindow && test_source_path(path)) {
                    descriptions.inspected.insert(id);
                    descriptions.vocabulary.observe(*passages, text, SourceVocabulary::Origin::test);
                }
                const auto match = passages->match(text);
                if (broaden && preference.graph && (match.header || preference.terminology))
                    descriptions.vocabulary.observe_caller(*passages, text, path, candidate.at("start_line").get<int>(),
                                                           match, preference.terminology);
                if (match.strength) hits.push_back({match, id, candidate});
                if (!boundary && !match.strength && selecting_paths && preference.owner_index &&
                    id < std::numeric_limits<sqlite3_int64>::max() && inspected < window - reserved &&
                    source_implementation_candidate(path) && passages->describes_next_line(text)) {
                    const auto line = candidate.at("end_line").get<int>() + 1;
                    const auto owners = preference.owner_index->overlapping(path, line, line, true);
                    if (owners.size() == 1 && owners[0].first == line)
                        boundary = DocumentedBoundary{id, owners[0].name, std::string(text)};
                }
            }
        }
        if (!selecting_paths) {
            if (balance && extra_code.size() < code_slots && inspected <= static_cast<std::size_t>(prefix) &&
                program_match(path)) {
                const auto occurrence = ++per_path[path];
                if (occurrence <= 2) admit_code(candidate, occurrence);
            }
            if (!operation && !passages && !preference.condition && extra_code.size() == code_slots) break;
            continue;
        }
        const auto occurrence = ++per_path[path];
        if (occurrence > 2) continue;
        if (preference.test_terms && occurrence == 1 && test_scores.size() < kSourceCandidates * 4) {
            if (const auto role = preference.file_priority(path)) {
                const auto body = projected_row(projection, id);
                require(body.has_value(), "source-discovery-row-binding");
                const auto file = std::string_view(path).substr(path.rfind('/') + 1);
                const auto title = preference.test_terms->word_bits(file.substr(0, file.rfind('.'))) & ~generic;
                const auto hit = preference.test_terms->word_bits(fragment_text(*body, candidate)) & ~generic;
                // A test path by itself is not evidence about the question.
                if (title || std::popcount(hit) >= 3)
                    test_scores.emplace(path, role * 2 + (std::popcount(title) >= 2));
            }
        }
        if (distinct_paths_first && occurrence == 2) {
            if (balance && extra_code.size() < code_slots && program_match(path))
                admit_code(candidate, occurrence);
            deferred.push_back(std::move(candidate));
        }
        else ranked.push_back(std::move(candidate));
        if (balance && ranked.size() == shortlist) balance = prose_saturated(ranked, preference.separate_owners);
        if (!operation && !passages && !preference.condition && ranked.size() == shortlist &&
            (!balance || extra_code.size() == code_slots)) break;
    }
    if (balance) {
        if (same_owner && extra_code.size() < code_slots) extra_code.push_back(std::move(*same_owner));
        balance_code_matches(ranked, extra_code, preference.separate_owners);
    }
    for (auto& candidate : deferred) {
        if (ranked.size() >= kSourceCandidates) break;
        ranked.push_back(std::move(candidate));
    }
    if (preference.prefers_files()) {
        const auto priority = [&](const Json& row) {
            const auto& path = row.at("path").get_ref<const std::string&>();
            if (!preference.test_terms) return preference.file_priority(path);
            const auto it = test_scores.find(path);
            return it == test_scores.end() ? 0 : it->second;
        };
        std::stable_sort(ranked.begin(), ranked.end(), [&](const Json& a, const Json& b) {
            return priority(a) > priority(b);
        });
        if (ranked.size() > kSourceCandidates) ranked.erase(ranked.begin() + kSourceCandidates, ranked.end());
    }
    if (!hits.empty()) ranked = promote_passages(hits, std::move(ranked), projection, locate);
    // A declaration that already covers the question needs no extra lane.
    // Reserve this work for two or more concepts beyond the matched name.
    if (broaden && (hits.empty() || passages->concepts().size() >= 2 + hits.front().match.matched_words)) {
        SourceConcepts::Ranking ranking;
        if (hits.empty()) ranking = passages->concepts().shortlist(db, table, kPassageWindow, partitions);
        else {
            // A name hit already identifies likely files. Compare code in
            // the existing projection window without another FTS query.
            ranking.weights.fill(100);
            for (const auto& [id, part] : inspected_rows) ranking.rows.push_back({id, 0});
        }
        // Coverage recovers descriptions outside the lexical window but
        // must not evict a description already selected by the literal query.
        for (const auto& [id, row] : prose) descriptions.consider(*passages, id, row, projection);
        for (const auto id : ranking.descriptions) {
            if (descriptions.inspected.size() >= kDescriptionWindow) break;
            if (!descriptions.inspected.contains(id)) descriptions.consider(*passages, id, locate(id), projection);
        }
        auto& vocabulary = descriptions.vocabulary;
        auto hint = collect_vocabulary(*passages, vocabulary, inspected_rows, locate, hits.empty());
        std::size_t probes = 0;
        auto reference = bound_implementation(db, table, preference, vocabulary, partitions, projection,
                                              locate, probes, vocabulary.target(preference));
        if (!reference)
            reference = referenced_implementation(db, table, *passages, vocabulary, inspected_rows,
                                                  projection, locate, probes);
        // Only a declaration with independent subject evidence can displace
        // a local association. A matching implementation shape alone cannot.
        if (!reference && !hint && preference.terminology &&
            (!preference.terminology->behavioral || preference.terminology->compound_subject))
            reference = bound_implementation(db, table, preference, vocabulary, partitions, projection,
                                             locate, probes, preference.terminology);
        if (!reference) {
            auto operation_hit = probe_operation(db, table, preference.owner_index, *passages, inspected_rows,
                                                 projection, locate, partitions, probes);
            if (operation_hit && (!hint || passages->has_operation() || operation_hit->match.header))
                hint = std::move(operation_hit);
        }
        if (!reference && !hint && preference.graph && vocabulary.clues().empty() && !vocabulary.has_site() &&
            probes < kReferenceWindow) {
            // Use only verified fragments already read during lexical ranking.
            // An unbound native call never outranks an independent clue.
            const auto frontier = std::span(ranking.rows).first(std::min(kSourceCandidates, ranking.rows.size()));
            for (const auto& [id, part] : inspected_rows) {
                const bool leading = std::any_of(ranked.begin(), ranked.end(), [&](const Json& row) {
                    return row.at("path") == part.path && row.at("byte_start") == part.begin;
                });
                if (leading || std::any_of(frontier.begin(), frontier.end(), [&](const auto& row) { return row.id == id; }))
                    vocabulary.observe_local(*passages, part.path, part.text);
            }
            reference = bound_implementation(db, table, preference, vocabulary, partitions, projection,
                                             locate, probes, vocabulary.local_target());
        }
        if (!reference && !hint && preference.terminology && preference.terminology->behavioral &&
            !preference.terminology->compound_subject && probes < kReferenceWindow)
            reference = bound_implementation(db, table, preference, vocabulary, partitions, projection,
                                             locate, probes, preference.terminology);
        if (preference.collect_guard && !operation &&
            inspected_rows.size() + descriptions.inspected.size() + probes + boundary.has_value() + kGuardProbes <= available)
            guard_rows = probe_guards(db, table, *passages, inspected_rows, projection, locate, probes);
        ranked = supplement_passages(*passages, ranking, inspected_rows, projection, locate,
                                     distinct_paths_first, !hits.empty(),
                                     prior_projections + descriptions.inspected.size() + probes + boundary.has_value(),
                                     std::move(ranked));
        if (!hits.empty()) complement_passage(*passages, inspected_rows, projection, locate, ranked);
        if (reference) add_reference(*reference, projection, locate, ranked);
        else if (hint) add_operation(*hint, ranked, locate);
    } else if ((broaden && (descriptions.vocabulary.has_site() || preference.terminology)) ||
               (short_description && hits.empty())) {
        std::size_t probes = 0;
        auto reference = bound_implementation(db, table, preference, descriptions.vocabulary, partitions,
                                              projection, locate, probes, descriptions.vocabulary.target(preference));
        if (!reference && preference.terminology)
            reference = bound_implementation(db, table, preference, descriptions.vocabulary, partitions, projection,
                                             locate, probes, preference.terminology);
        if (reference) add_reference(*reference, projection, locate, ranked);
    } else if (constrained && hits.empty()) {
        std::size_t probes = 0;
        auto reference = referenced_implementation(db, table, *passages, descriptions.vocabulary, inspected_rows,
                                                   projection, locate, probes);
        if (reference) add_reference(*reference, projection, locate, ranked);
        else if (auto hint = probe_operation(db, table, preference.owner_index, *passages, inspected_rows,
                                             projection, locate, partitions, probes))
            add_operation(*hint, ranked, locate);
    }
    if (boundary) boundary->join(ranked, projection, locate);
    if (broaden && !operation) {
        focus_entry(*passages, inspected_rows, projection, locate, ranked);
        include_statement(*passages, inspected_rows, projection, locate, ranked);
        if (preference.collect_guard)
            preference.guard = inspected_guard(*passages, inspected_rows, guard_rows, locate, ranked, preference.branches);
    }
    if (probe_fields) {
        auto fields = operation_shortlist(db, table, preference.actions.field_expression());
        for (std::size_t opened = 0; opened < reserved;) {
            const auto rc = source_sql_step(fields.get(), "field operations");
            if (rc == SQLITE_DONE) break;
            require(rc == SQLITE_ROW, "source-discovery-sql");
            const auto id = sqlite3_column_int64(fields.get(), 0);
            Json row = locate(id);
            if (!program_match(row.at("path").get_ref<const std::string&>())) continue;
            const auto body = projected_row(projection, id);
            require(body.has_value(), "source-discovery-row-binding");
            ++opened;
            row["bm25"] = sqlite3_column_double(fields.get(), 1);
            consider_actions(row, fragment_text(*body, row));
        }
    }
    if (best_actions[0] || best_actions[1]) {
        // Give each supported operation one owner. A second match in
        // that file is handled by the bounded verified window pass.
        for (std::size_t i = 0; i < action_rows.size(); ++i) {
            if (!best_actions[i]) continue;
            auto& row = action_rows[i];
            const auto similar = [&](const Json& item) { return item.at("path") == row.at("path"); };
            if (i && best_actions[0] && similar(ranked.front())) continue;
            // Preserve an independent second span when the lexical
            // shortlist contains fewer than eight distinct files.
            const auto overlap = [&](const Json& item) {
                return similar(item) && item.at("byte_start") < row.at("byte_end") &&
                       row.at("byte_start") < item.at("byte_end");
            };
            const auto prior = ranked.size();
            ranked.erase(std::remove_if(ranked.begin(), ranked.end(), overlap), ranked.end());
            if (ranked.size() == prior) {
                const auto old = std::find_if(ranked.begin(), ranked.end(), similar);
                if (old != ranked.end()) ranked.erase(old);
            }
            const bool keep_first = i && !ranked.empty() && (best_actions[0] || preference.actions.selects());
            ranked.insert(ranked.begin() + keep_first, std::move(row));
            if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
        }
    }
    if (!ambiguous_family && !family_match.is_null()) {
        // Keep the selected owners. Prefer the invocation over another
        // excerpt from the very same file, ahead of incidental prose.
        auto site = ranked.end();
        for (auto it = ranked.begin(); it != ranked.end(); ++it) {
            if (it->at("path") != family_match.at("path")) continue;
            if (site == ranked.end()) site = it;
            if (it->at("byte_start") == family_match.at("byte_start")) {
                site = it;
                break;
            }
        }
        if (site != ranked.end()) {
            *site = std::move(family_match);
            const auto prose_slot = std::find_if(ranked.begin(), site, [](const Json& row) {
                return !program_match(row.at("path").get_ref<const std::string&>());
            });
            std::rotate(prose_slot, site, site + 1);
        }
    }
    if (guard_slot) include_size_guard(db, table, projection, locate, ranked);
    if (operation_fragments.empty()) return ranked;
    // Keep the lexical file shortlist. Give each file's matching operation
    // the first opportunity to fit in the source-response budget.
    Json preferred = Json::array(), remainder = Json::array();
    for (auto& candidate : ranked) {
        const auto& path = candidate.at("path").get_ref<const std::string&>();
        if (auto replacement = operation_fragments.extract(path); !replacement.empty())
            preferred.push_back(std::move(replacement.mapped()));
        else remainder.push_back(std::move(candidate));
    }
    for (auto& candidate : remainder) {
        const auto duplicate = std::any_of(preferred.begin(), preferred.end(), [&](const Json& row) {
            return row.at("path") == candidate.at("path") && row.at("byte_start") == candidate.at("byte_start");
        });
        if (!duplicate) preferred.push_back(std::move(candidate));
    }
    return preferred;
}

void validate_queries(const std::vector<std::string>& queries) {
    require(!queries.empty() && queries.size() <= 32, "source-discovery-query-limit");
    for (const auto& query : queries)
        require(!query.empty() && query.size() <= 4096 && query.find('\0') == std::string::npos,
                "source-discovery-query-limit");
}

struct FileRefinementWork {
    std::size_t bytes = 0, chunks = 0, projected = 0;
    std::map<std::string, FileMetadata> observed;
    bool allow_changed_tail = false;
    std::set<std::string> changed;

    // Only the verified-source route during refresh may lose an incidental
    // match. Keep the first hit, explicit paths and all full reads strict.
    // A completed read of different bytes says nothing about other files.
    // Permission failures, unsafe paths and races still stop the selection.
    std::optional<std::string> read(BoundSourceReader& files, const std::string& path,
                                    const std::string& hash, std::size_t limit, std::size_t position) {
        if (!changed.empty() && changed.contains(path)) return {};
        try {
            return files.read(path, hash, limit);
        } catch (const CliError& error) {
            if (!allow_changed_tail || !position || error.code() != "source-read-hash-mismatch") throw;
            changed.insert(path);
            return {};
        }
    }
};

// A key is the stable address in this reader's immutable source inventory.
// Always read and verify the file before looking up its partition.
// Only lengths and fallback flags survive the query, never source bytes.
class RoutePartitions {
    struct Entry {
        const std::string* path;
        std::size_t first, count;
    };
    static constexpr std::size_t slots = 512;
    static constexpr std::size_t capacity = (kRoutePartitionBytes - slots * sizeof(Entry) -
                                             2 * sizeof(std::size_t)) / sizeof(std::uint16_t);
    static_assert(SyntaxChunking::default_bytes <= 0x7fff && SyntaxChunking::default_chunks <= capacity);
    std::array<Entry, slots> files;
    std::array<std::uint16_t, capacity> lengths;
    std::size_t entries = 0, used = 0;
public:
    std::vector<SyntaxChunk> partition(const std::string& path, std::string_view masked, PropertySites* writers) {
        for (std::size_t i = 0; i < entries; ++i) {
            const auto& file = files[i];
            if (file.path != &path) continue;
            std::vector<SyntaxChunk> chunks;
            chunks.reserve(file.count);
            std::size_t begin = 0;
            for (auto code : std::span(lengths).subspan(file.first, file.count)) {
                const auto end = begin + (code >> 1);
                chunks.push_back({begin, end, (code & 1) != 0});
                begin = end;
            }
            require(begin == masked.size(), "source-discovery-incomplete-source");
            return chunks;
        }
        std::vector<JavaKeyWrite> sites;
        auto plan = chunk_source_syntax(masked, path, SyntaxChunking::default_bytes, SyntaxChunking::default_chunks,
                                        writers ? &sites : nullptr);
        require(plan.coverage_complete, "source-discovery-incomplete-source");
        if (writers && plan.syntax_complete) writers->remember(path, sites);
        if (!plan.chunks.empty() && (plan.syntax_complete || !plan.supported || plan.reusable_text_fallback)) {
            if (entries == slots || plan.chunks.size() > capacity - used) entries = used = 0;
            files[entries++] = {&path, used, plan.chunks.size()};
            for (const auto& chunk : plan.chunks)
                lengths[used++] = static_cast<std::uint16_t>((chunk.end - chunk.begin) * 2 + chunk.fallback);
        }
        return std::move(plan.chunks);
    }
};
static_assert(sizeof(RoutePartitions) <= kRoutePartitionBytes);

struct IndexedFragment {
    const std::string* path;
    SyntaxChunk chunk;
    std::size_t first_line, last_line;
    std::string span_hash;

    Json locator(const std::string& source_hash) const {
        return {{"path", *path}, {"source_content_hash", source_hash}, {"span_hash", span_hash},
                {"byte_start", chunk.begin}, {"byte_end", chunk.end}, {"start_line", first_line}, {"end_line", last_line},
                {"range_origin", chunk.fallback ? "bounded-text-fallback" : "syntax-partition"}};
    }
};

IndexedFragment index_fragment(const std::string& path, SyntaxChunk chunk,
                               const std::vector<std::size_t>& offsets, std::string_view text) {
    const auto line_at = [&](std::size_t offset) {
        return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), offset) - offsets.begin());
    };
    return {&path, chunk, line_at(chunk.begin), line_at(chunk.end - 1), fnv1a64(text)};
}

// Start at the declaration rather than a partition that may end at
// its signature. Only whole lines of the verified projection
// participate. Fall back to ordinary search for an oversized signature.
void append_declaration(Json& rows, const DeclarationTarget& target, const std::string& content,
                        const std::vector<std::size_t>& offsets, const std::string& hash,
                        const std::vector<std::string>& anchors) {
    if (target.line < 1 || target.end_line < target.line ||
        static_cast<std::size_t>(target.end_line) > offsets.size()) return;
    const auto first = static_cast<std::size_t>(target.line - 1);
    auto last = std::min(first + 24, static_cast<std::size_t>(target.end_line));
    const auto begin = offsets[first];
    if (target.usage == UsageKind::member_opening) {
        const auto stop = static_cast<std::size_t>(target.end_line);
        const auto end = stop < offsets.size() ? offsets[stop] : content.size();
        if (end <= begin || end - begin > MethodOpening::excerpt_bytes || stop - first > MethodOpening::member_lines)
            return;
        const auto text = std::string_view(content).substr(begin, end - begin);
        if (fnv1a64(text) != target.opening_hash)
            throw_index_error("source-read-span-mismatch", "Method opening does not match its source bytes.", false);
        const auto code = source_code_only(text);
        const auto brace = code.find('{');
        if (brace == code.npos || !mentions_identifier(std::string_view(code).substr(0, brace), target.symbol)) return;
        auto row = index_fragment(target.path, {begin, end}, offsets, text).locator(hash);
        row["range_origin"] = "named-declaration-window";
        row["target_symbol"] = target.symbol;
        rows.push_back(std::move(row));
        return;
    }
    // A Java invocation starts at its receiver. Its selector may occupy
    // the next physical line. Keep the same operation-window byte bound.
    if (target.usage == UsageKind::http_entry && last < offsets.size() &&
        last < first + 24 && offsets[last] - begin < OperationWindows::max_bytes) {
        const auto continuation = std::string_view(content).substr(offsets[last], OperationWindows::max_bytes);
        const auto start = continuation.find_first_not_of(" \t");
        if (start != continuation.npos && continuation[start] == '.') ++last;
    }
    PythonLead lead;
    std::optional<NativeLead> native;
    if (target.usage == UsageKind::python_start) {
        const auto prefix = std::string_view(content).substr(begin, 4096);
        lead = python_lead(prefix, target.symbol);
        if (!lead.name_end) return;
        const auto through = lead.statement_end ? lead.statement_end : lead.name_end;
        last = std::min(first + 24, first + 1 + static_cast<std::size_t>(
            std::count(prefix.begin(), prefix.begin() + through - 1, '\n')));
    } else if (target.usage == UsageKind::native_start) {
        const auto stop = static_cast<std::size_t>(target.end_line);
        const auto bytes = target.end_line > target.line && stop < offsets.size()
            ? offsets[stop] - begin : content.size() - begin;
        const auto prefix = std::string_view(content).substr(begin, std::min(bytes, NativeLead::max_bytes));
        if (prefix.substr(0, 640).find('{') == std::string_view::npos) return;
        native = native_definition_lead(prefix, target.path, target.symbol);
        if (!native) return;
        last = std::min({first + 24, first + static_cast<std::size_t>(native->lines), offsets.size()});
    }
    const bool dispatch = target.usage == UsageKind::http_entry || target.usage == UsageKind::dispatch_step;
    const auto budget = dispatch ? OperationWindows::max_bytes : 640;
    auto end = begin;
    for (auto line = first + 1; line <= last; ++line) {
        const auto next = line < offsets.size() ? offsets[line] : content.size();
        if (next - begin > budget) break;
        end = next;
    }
    const auto text = std::string_view(content).substr(begin, end - begin);
    if (lead.name_end > text.size() || (native && native->open >= text.size()) ||
        !mentions_identifier(text, target.symbol)) return;
    if ((target.usage == UsageKind::dependency || target.usage == UsageKind::callee) &&
        !mentions_identifier(source_code_only(text), target.symbol)) return;
    auto row = index_fragment(target.path, {begin, end}, offsets, text).locator(hash);
    if (dispatch) {
        const auto code = source_code_only(text);
        if (!mentions_identifier(code, target.symbol)) return;
        if (target.usage == UsageKind::http_entry ? !mapped_http_method(code) : rows.empty()) return;
        row["range_origin"] = "operation-window";
        rows.push_back(std::move(row));
        return;
    }
    if (target.usage == UsageKind::dependency) {
        if (rows.empty() || !call_owner_window(rows.front().at("range_origin").get_ref<const std::string&>())) return;
        row["range_origin"] = "referenced-definition";
        row["target_symbol"] = target.symbol;
        rows.push_back(std::move(row));
        return;
    }
    if (target.usage == UsageKind::definition || target.usage == UsageKind::callee ||
        target.usage == UsageKind::python_start || target.usage == UsageKind::native_start) {
        row["range_origin"] = target.path_scoped ? "path-scoped-call-owner" : "named-declaration-window";
        row["target_symbol"] = target.symbol;
        rows.push_back(std::move(row));
        // A long signature or docstring can consume the complete first
        // window. Use a second slot for code without joining disjoint bytes.
        if (lead.statement && begin + lead.statement >= end && rows.size() < kSourceCandidates) {
            const auto start = std::upper_bound(offsets.begin(), offsets.end(), begin + lead.statement) - 1;
            if (*start < end) return;
            auto finish = *start;
            for (auto it = start; it != offsets.end() && it - start < 24 &&
                 *it < begin + lead.statement_end; ++it) {
                const auto next = it + 1 == offsets.end() ? content.size() : *(it + 1);
                if (next - *start > 640) break;
                finish = next;
            }
            if (finish <= begin + lead.statement) return;
            const auto detail = std::string_view(content).substr(*start, finish - *start);
            auto body = index_fragment(target.path, {*start, finish}, offsets, detail).locator(hash);
            body["range_origin"] = "implementation-detail";
            body["target_symbol"] = target.symbol;
            rows.push_back(std::move(body));
            return;
        }
        if (anchors.empty() || rows.size() >= kSourceCandidates) return;
        // Prefer the line containing the most requested literals, even if
        // another route using the same method appears nearer the signature.
        std::size_t best = 0, match_line = first;
        const auto stop = std::min(first + kOperationWindow, static_cast<std::size_t>(target.end_line));
        for (auto line = first; line < stop; ++line) {
            const auto next = line + 1 < offsets.size() ? offsets[line + 1] : content.size();
            const auto length = next - offsets[line];
            if (length > 640) continue;
            const auto body = std::string_view(content).substr(offsets[line], length);
            std::size_t hits = 0;
            for (const auto& marker : anchors) hits += mentions_identifier(body, marker);
            if (hits > best) { match_line = line; best = hits; }
            if (best == anchors.size()) break;
        }
        if (!best || offsets[match_line] < end) return;
        const auto start = offsets[match_line];
        auto finish = start;
        for (auto line = match_line; line < stop && line < match_line + 8; ++line) {
            const auto next = line + 1 < offsets.size() ? offsets[line + 1] : content.size();
            if (next - start > 640) break;
            finish = next;
        }
        auto match = index_fragment(target.path, {start, finish}, offsets,
                                    std::string_view(content).substr(start, finish - start)).locator(hash);
        match["range_origin"] = "named-operation-window";
        match["target_symbol"] = target.symbol;
        rows.push_back(std::move(match));
        return;
    }
    const bool value = target.usage == UsageKind::function_value, call = target.usage == UsageKind::call;
    row["range_origin"] = value ? "function-value-declaration-window" :
        call ? "call-declaration-window" : "jsx-declaration-window";
    row["target_symbol"] = target.symbol;
    if (target.usage == UsageKind::shared_jsx) row["cross_file_only"] = true;
    row[value ? "function_value_files" : call ? "caller_files" : "jsx_consumer_files"] = target.consumers;
    row[value ? "function_value_sites" : call ? "call_sites" : "jsx_reference_sites"] = target.sites;
    rows.push_back(std::move(row));
}

class FragmentTransaction {
public:
    explicit FragmentTransaction(sqlite3* db) : db_(db) { execute(db_, "BEGIN"); }
    ~FragmentTransaction() { if (db_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    void discard() { execute(db_, "ROLLBACK"); db_ = nullptr; }
private:
    sqlite3* db_;
};

SourceQuery prepare_source_query(sqlite3* db, const std::string& query) {
    SourceTokenizer literal(db, SourceTokenizer::Mode::literal);
    std::set<std::string> unique;
    std::vector<std::string> tokens;
    literal.each(query, [&](std::string_view term, auto, auto) {
        if (unique.size() > kQueryTokens) return;
        tokens.emplace_back(term);
        unique.insert(tokens.back());
    });
    if (unique.size() > kQueryTokens)
        throw CliError("source-discovery-token-limit", "source-discovery",
                       "Query exceeds " + std::to_string(kQueryTokens) + " distinct search terms.",
                       1, false, "Split the question or keep the most relevant names and identifiers.");
    const std::vector<std::string> distinct(unique.begin(), unique.end());
    auto terms = source_query_terms(distinct, tokens);
    if (terms.size() > kExpandedTerms)
        throw CliError("source-discovery-token-limit", "source-discovery",
                       "Query exceeds " + std::to_string(kExpandedTerms) + " terms after expansion.",
                       1, false, "Split the question or keep the most relevant names and identifiers.");
    const bool distinct_paths_first = source_query_distinct_paths_first(distinct);
    const bool workspace_configuration = source_query_workspace_configuration(distinct);
    const auto intent = source_question_intent(tokens);
    auto incoming = (intent == QuestionIntent::callers || intent == QuestionIntent::callback)
        ? std::make_optional(std::move(tokens)) : std::nullopt;
    auto operation = distinct_paths_first && !workspace_configuration && !incoming && intent != QuestionIntent::literal
        ? source_operation_query(distinct) : std::nullopt;
    auto focus = workspace_configuration ? SourceFocus::lexical :
        source_query_focus(query, terms, incoming.has_value());
    if (test_focus(focus)) {
        operation.reset();
        // File kind is handled separately. Do not let common words in
        // fixture paths displace evidence about the subject of the test.
        const auto role = [](const std::string& term) {
            return term == "test" || term == "tests" || term == "specs" || term == "regression" ||
                   term == "unit" || term == "integration" ||
                   term == "cover" || term == "covers" || term == "verify" || term == "verifies" ||
                   term == "exercise" || term == "exercises" || term == "during";
        };
        if (std::count_if(terms.begin(), terms.end(), std::not_fn(role)) >= 2) std::erase_if(terms, role);
        // Retain general action words in short names such as "error
        // handling". A long list of subjects has more discriminating terms.
        const auto general = [](const std::string& term) {
            return term == "handling" || term == "checking" || term == "processing" || term == "verifying";
        };
        if (std::count_if(terms.begin(), terms.end(), std::not_fn(general)) >= 5) std::erase_if(terms, general);
    } else if (operation) focus = SourceFocus::lexical;
    return {std::move(terms), distinct_paths_first, std::move(incoming), workspace_configuration,
            std::move(operation), focus, intent};
}
}  // namespace

void validate_source_discovery_query_budget(const std::string& query) {
    // Native RPC has already checked the frame's size and NUL bound. Keep
    // empty-query handling with the document query parser.
    if (query.empty()) return;
    validate_queries({query});
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open_v2(":memory:", &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    Database db(raw, sqlite3_close);
    require(opened == SQLITE_OK, "source-discovery-sql");
    (void)prepare_source_query(db.get(), query);
}

struct PreloadedSourceCache {
    SteadyClock::time_point deadline;
    std::shared_ptr<sqlite3> database;
    bool cloned = false;
    std::string (*digest)(const std::string&) = nullptr;
    std::string seal;
};

struct SourceDiscoveryIndex::Impl {
    struct Opening {
        const GenerationAdmission* admission;
        const std::function<bool()>& candidate_membership;
        PreloadedSourceCache* preloaded;
        std::string_view committed_seal;
    };
    Impl(RuntimeOptions value, const fs::path& cache_directory, const Opening& opening);
    struct ReadAdmission {
        std::unique_lock<std::mutex> request;
        std::unique_ptr<shin::generated_io::IndexLock> publication;
    };
    ReadAdmission admit(const RuntimeOptions& binding, bool at_snapshot, SteadyClock::time_point started);
    std::vector<std::string> contract_paths(const Json& keys, bool& truncated);
    Json query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
               std::optional<SourceContextScope> scope = {}, bool at_snapshot = false);
    void persist_published_cache(const RuntimeOptions& destination, const fs::path& cache_directory);
    void persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits);
    void persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
                               const std::function<void()>& verify_before, const std::function<void()>& verify_after);
    void require_snapshot_binding(const RuntimeOptions& destination, const VerifiedSnapshot& snapshot) const;
    Json preparation_metrics() const;
    void build_file_routes(sqlite3* raw, const SourceIndexPlan* plan);
    void build_source_chunks(sqlite3* raw, const SourceIndexPlan* plan);
    void build_index(sqlite3* raw, const SourceIndexPlan* plan);
    bool retain_file(const SourceIndexPlan::Entry& entry);
    bool incremental = false, partitioned = false;
    SourceCache::Update cache_update;
    std::vector<std::int64_t> row_ids;
    std::vector<std::uint16_t> token_counts;
    SourcePostings postings;
    std::vector<SourceConcepts::File> partitions;
    bool known_row(std::int64_t id) const {
        return id > 0 && (partitioned ? std::binary_search(row_ids.begin(), row_ids.end(), id)
                                      : static_cast<std::size_t>(id) <= chunks);
    }
    std::size_t reused_files = 0, reused_chunks = 0;
    Json refine_file_routes(sqlite3* raw, const std::string& expression, const std::string& fragment_expression,
                            bool distinct_paths_first, bool workspace_configuration, const SourceOperationQuery* operation,
                            SourcePreference& preference, PropertySearch* property, FileRefinementWork& work, Json& coverage,
                            std::span<const SourcePostings::Term> terms, std::string_view selected_path);
    bool restore(const SourceCache& cache, const Json& binding, const Json& schema,
                 const std::map<std::string, std::string>& sources, const Opening& opening);
    void persist(SourceCache& cache, const Json& binding);
    IndexFreshness validate_current(const Opening* opening = nullptr);
    void check_time(const char* stage = "source search") const {
        if (SteadyClock::now() >= deadline) source_discovery_timeout(stage);
    }
    bool matches_profile(const Profile& other) const {
        // A stored config digest does not itself prove that the caller
        // is using the same project selection mode as this reader.
        return other.id == options.profile.id &&
               other.automatic_project_files == options.profile.automatic_project_files &&
               other.config_source == options.profile.config_source && profile_config_hash(other) == profile_hash;
    }
    void check_profile_file() const {
        if (!options.profile.config_source.empty()) {
            const auto path = fs::absolute(options.profile.config_source).lexically_normal();
            (void)read_bound_source(path.parent_path(), path.filename().generic_string(), profile_hash, kFileBytes);
        }
    }
    void check_profile() const {
        check_profile_file();
        const auto& policy = options.generated_snapshot ? options.generated_snapshot->declared_exclusions() : exclusions;
        require_project_exclusions(options.root, policy);
    }

    RuntimeOptions options;
    std::string profile_hash;
    ProjectIgnoreBinding exclusions;
    bool file_routing = false;
    std::uintmax_t selected_source_bytes = 0;
    std::string snapshot_id;
    mutable std::mutex mutex;
    SteadyClock::time_point deadline;
    std::shared_ptr<sqlite3> database;
    std::size_t chunks = 0;
    std::map<std::string, std::string> sources;
    // The immutable source map owns all paths. Size and the optional
    // prefilter share one word on 64-bit readers.
    struct RouteSize {
        const std::string* path;
        std::uint32_t bytes, java_write_keys;
    };
    std::vector<RouteSize> routed_sizes;
    std::unique_ptr<WriterRows> writer_rows;
    std::unique_ptr<PropertySites> property_sites;
    SourceContextCache context_cache;
    const RouteSize& route_info(const std::string& path) const {
        const auto size = std::lower_bound(routed_sizes.begin(), routed_sizes.end(), path,
            [](const RouteSize& entry, const std::string& name) { return *entry.path < name; });
        require(size != routed_sizes.end() && *size->path == path, "source-discovery-row-binding");
        return *size;
    }
    std::unique_ptr<RoutePartitions> route_partitions;
    SourceTerminology terminology;
    bool has_jsx = false;
    std::size_t files = 0, total_bytes = 0, fallback_chunks = 0;
    std::size_t indexed_text_bytes = 0;
    std::size_t successful_queries = 0;
    double preparation_ms = 0, read_scan_ms = 0, chunking_ms = 0, sql_index_ms = 0, persist_ms = 0;
    double freshness_ms = 0, terminology_ms = 0, routing_ms = 0;
    double restore_image_ms = 0, restore_integrity_ms = 0, restore_records_ms = 0;
    AdmissionTimings freshness_checks;
    AdmissionTimings transfer_checks;
    double transfer_ms = 0, transfer_snapshot_ms = 0;
    double transfer_load_ms = 0, transfer_bind_ms = 0;
    double transfer_before_ms = 0, transfer_after_ms = 0;
    bool invalidated = false;
    bool persisted_cache = false;
    bool cache_preloaded = false;
    bool cache_cloned = false;
    std::string cache_status = "disabled";
};

namespace {
Json database_schema(sqlite3* db) {
    auto query = prepare(db, "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY name");
    Json rows = Json::array();
    int rc;
    while ((rc = source_sql_step(query.get(), "cache schema")) == SQLITE_ROW) {
        require(rows.size() < 32, "source-cache-invalid");
        rows.push_back({column_text(query.get(), 0), column_text(query.get(), 1),
                        column_text(query.get(), 2), column_text(query.get(), 3)});
    }
    require(rc == SQLITE_DONE, "source-cache-invalid");
    return rows;
}

Json source_cache_identity(const RuntimeOptions& options) {
    return {{"root", options.root.generic_string()}, {"index", options.out_root.generic_string()},
            {"profile", options.profile.id}, {"profile_source", options.profile.config_source}};
}

Json source_cache_binding(const RuntimeOptions& options, const std::string& profile_hash,
                          const std::string& snapshot_id) {
    return {{"identity", source_cache_identity(options)}, {"profile_hash", profile_hash}, {"snapshot", snapshot_id},
            {"format", SourceCache::format}, {"engine", kProductVersion}, {"sqlite", sqlite3_libversion()}};
}

std::map<std::string, std::string> source_bindings(const Profile& profile, const Json& manifest) {
    std::map<std::string, std::string> result;
    const auto maximum_files = profile.source_fact_max_files > 0 ?
        static_cast<std::size_t>(profile.source_fact_max_files) : 10000U;
    for (const auto& source : manifest.at("source_fact_sources")) {
        if (source.at("status") != "scanned") continue;
        require(result.size() < maximum_files, "source-discovery-file-limit");
        require(result.emplace(source.at("path"), source.at("content_hash")).second,
                "source-discovery-duplicate-path");
    }
    const auto& counts = manifest.at("source_fact_counts");
    require(json_int_value(counts, "capped_files", -1) == 0 &&
            json_int_value(counts, "skipped_large_files", -1) == 0 &&
            json_int_value(counts, "scanned_files", -1) == json_int_value(counts, "candidate_files", -2) &&
            result.size() == static_cast<std::size_t>(json_int_value(counts, "scanned_files", -1)),
            "source-discovery-incomplete-source");
    return result;
}
}

void SourceDiscoveryIndex::seed_update(const RuntimeOptions& options, const fs::path& directory,
                                       const std::string& snapshot, const std::string& seal, VerifiedSnapshot* captured) {
    if (!options.incremental_sources || !options.profile.automatic_project_files || seal.size() != 64) return;
    auto& delta = *options.incremental_sources;
    SourceCache cache(directory, fnv1a64(source_cache_identity(options).dump()).substr(8), SourceCache::Open::preserve_pending);
    auto seed = std::make_shared<SourceCacheSeed>();
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2("", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    seed->db.reset(raw);
    require(opened == SQLITE_OK, "source-discovery-sql");
    const auto deadline = SteadyClock::now() + std::chrono::seconds(30);
    const auto copied = copy_source_cache(cache, raw, deadline, [&](std::size_t size, const auto& read) {
        return source_image_seal(delta.digest, size, read) == seal;
    });
    if (copied != SourceCacheCopy::copied) return;
    try {
        require(set_source_sql_limits(raw), "source-discovery-sql");
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        if (source_sql_step(header.get(), "cache header") != SQLITE_ROW) return;
        const auto saved = Json::parse(column_text(header.get(), 0));
        const auto mode = source_record_mode(raw);
        if (!mode || saved.at("binding") !=
            source_cache_binding(options, profile_config_hash(options.profile), snapshot)) return;
        seed->routed = *mode;
        load_source_records(raw, delta, options.out_root, captured);
        require(delta.previous.size() == saved.at("files"), "source-cache-records");
        delta.seed = std::move(seed);
    } catch (const Json::exception&) { delta.previous.clear(); delta.release_segments(); }
      catch (const CliError& error) {
        delta.previous.clear(); delta.release_segments();
        if (error.code() != "source-cache-records" && error.code() != "source-discovery-sql") throw;
    }
}

namespace {
void configure(sqlite3* db, SteadyClock::time_point& deadline) {
    // A detached image already contains a schema. Apply the same fences
    // before the first pragma that can cause SQLite to read it.
    require(set_source_sql_limits(db), "source-discovery-sql");
    set_sql_deadline(db, deadline);
    set_search_cache(db, 0);
    execute(db, "PRAGMA mmap_size=0; PRAGMA temp_store=FILE");
    register_source_concepts(db);
}

Database temporary_database(SteadyClock::time_point& deadline, bool initialize) {
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2("", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    Database db(raw, sqlite3_close);
    require(opened == SQLITE_OK, "source-discovery-sql");
    configure(raw, deadline);
    if (initialize) {
        execute(raw, "PRAGMA page_size=4096; PRAGMA max_page_count=65536;"
                     "CREATE VIRTUAL TABLE chunks USING fts5(body, tokenize='porter unicode61');"
                     "CREATE TABLE cache_meta(id INTEGER PRIMARY KEY, payload TEXT NOT NULL);");
        execute(raw, SourceCache::segment_schema);
    }
    return db;
}

SourceCacheCopy open_cached_reader(const SourceCache& cache, SteadyClock::time_point& deadline,
                                   std::shared_ptr<sqlite3>& db, bool& cloned,
                                   const std::function<bool(std::size_t, const SourceCache::ReadRange&)>& verify = {}) {
    if (auto image = cache.clone_for_reader(deadline)) {
        const bool verified = !verify || verify(image->size, image->read);
        if (SteadyClock::now() >= deadline) return SourceCacheCopy::expired;
        if (!verified) return SourceCacheCopy::invalid;
        if (auto connection = open_reader_image(std::move(*image))) {
            try {
                configure(connection.get(), deadline);
            } catch (const CliError& error) {
                // A malformed derived image may fail on the first pragma,
                // before the usual integrity checks. Keep deadlines distinct.
                if (error.code() == "source-discovery-sql") return SourceCacheCopy::invalid;
                throw;
            }
            db = std::move(connection);
            cloned = true;
            return SourceCacheCopy::copied;
        }
    }
    if (SteadyClock::now() >= deadline) return SourceCacheCopy::expired;
    db = temporary_database(deadline, false);
    return copy_source_cache(cache, db.get(), deadline, verify);
}

void verify_cache_integrity(sqlite3* raw, const Json& schema, SteadyClock::time_point deadline) {
    require(database_schema(raw) == schema, "source-cache-schema");
    // Connect the expected virtual table before preparing the database check.
    // The pinned SQLite calls FTS5 xIntegrity here, including the same content
    // checksum as the writer's integrity-check command. Check the whole main
    // schema: a check of the backing tables alone does not verify postings.
    (void)prepare(raw, "SELECT rowid FROM main.chunks LIMIT 0");
    auto health = prepare(raw, "PRAGMA main.quick_check(1)");
    const bool valid = source_sql_step(health.get(), "cache integrity") == SQLITE_ROW &&
        column_text(health.get(), 0) == "ok" && source_sql_step(health.get(), "cache integrity") == SQLITE_DONE;
    // A virtual-table check can report an interrupted nested scan as a row.
    if (SteadyClock::now() >= deadline) source_discovery_timeout("cache integrity");
    require(valid, "source-cache-integrity");
}
}

bool source_cache_at_least(const RuntimeOptions& options, const fs::path& directory, std::uintmax_t minimum) {
    try {
        const auto key = fnv1a64(source_cache_identity(options).dump()).substr(8);
        SourceCache cache(directory, key, SourceCache::Open::existing);
        bool large = false;
        return cache.read_image([&](std::size_t size, const auto&) { large = size >= minimum; }) && large;
    } catch (const CliError&) {
        return false;
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

std::shared_ptr<PreloadedSourceCache> preload_source_cache(
    const RuntimeOptions& options, const fs::path& directory,
    std::string (*digest)(const std::string&), SteadyClock::time_point deadline) {
    if (!options.profile.automatic_project_files || !digest || SteadyClock::now() >= deadline) return {};
    const auto key = fnv1a64(source_cache_identity(options).dump()).substr(8);
    auto prepared = std::make_shared<PreloadedSourceCache>();
    prepared->deadline = deadline;
    prepared->digest = digest;
    auto& db = prepared->database;
    {
        // Never recover pending writes or hold the private image lock while
        // waiting for the publisher's final receipt.
        SourceCache cache(directory, key, SourceCache::Open::existing);
        const auto copy = open_cached_reader(cache, prepared->deadline, db, prepared->cloned, [&](std::size_t size, const auto& read) {
            prepared->seal = source_image_seal(digest, size, read);
            return SteadyClock::now() < deadline;
        });
        if (copy != SourceCacheCopy::copied) return {};
    }
    const auto schema = temporary_database(prepared->deadline, true);
    verify_cache_integrity(db.get(), database_schema(schema.get()), prepared->deadline);
    return prepared;
}

bool SourceDiscoveryIndex::Impl::restore(const SourceCache& cache, const Json& binding, const Json& schema,
                                         const std::map<std::string, std::string>& admitted_sources, const Opening& opening) {
    const auto restore_started = SteadyClock::now();
    std::shared_ptr<sqlite3> loaded;
    bool cloned = false;
    auto* early = opening.preloaded;
    if (early && early->database && opening.admission && !opening.committed_seal.empty() &&
        early->seal == opening.committed_seal) {
        // Same bytes in the preloaded copy, the committed receipt and a new
        // pinned read. The current profile, header and every row are checked below.
        bool same = false;
        cache.read_image([&](std::size_t size, const auto& read) {
            same = source_image_seal(early->digest, size, read) == opening.committed_seal;
        });
        require(same, "source-cache-file-changed");
        loaded = std::move(early->database);
        cloned = early->cloned;
        set_sql_deadline(loaded.get(), deadline);
    }
    const bool warmed = bool(loaded);
    if (!warmed) {
        if (early) early->database.reset();
        const auto copy = open_cached_reader(cache, deadline, loaded, cloned);
        // A partial backup due to a deadline says nothing about the
        // committed image. A rebuild would spend the same expired budget.
        if (copy == SourceCacheCopy::expired) source_discovery_timeout("cache copy");
        cache_status = copy == SourceCacheCopy::missing ? "created" : "rebuilt";
        if (copy != SourceCacheCopy::copied) return false;
    }
    auto* raw = loaded.get();
    try {
        restore_image_ms = elapsed_ms_since(restore_started);
        if (!warmed) {
            const auto checking = SteadyClock::now();
            verify_cache_integrity(raw, schema, deadline);
            restore_integrity_ms = elapsed_ms_since(checking);
        }
        const auto validating = SteadyClock::now();
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        require(source_sql_step(header.get(), "cache header") == SQLITE_ROW, "source-cache-binding");
        const auto saved = Json::parse(column_text(header.get(), 0));
        require(saved.at("binding") == binding, "source-cache-binding");
        const auto mode = source_record_mode(raw);
        const bool ranged = mode.has_value();
        auto order = ranged ? source_row_order(raw, admitted_sources) : std::vector<std::int64_t>{};
        if (ranged) require(order.size() == saved.at("chunks") && *mode == file_routing, "source-cache-records");
        auto records = prepare(raw, "SELECT id,payload FROM cache_meta WHERE id>0 ORDER BY id");
        auto search_rows = prepare(raw, "SELECT rowid FROM chunks ORDER BY rowid");
        std::size_t restored = 0;
        int rc;
        while ((rc = source_sql_step(records.get(), "cache restore")) == SQLITE_ROW) {
            require(restored < kRows && (!ranged || restored < order.size()), "source-cache-records");
            const auto expected = ranged ? order[restored] : static_cast<std::int64_t>(restored + 1);
            require(sqlite3_column_int64(records.get(), 0) == expected &&
                    source_sql_step(search_rows.get(), "cache restore") == SQLITE_ROW &&
                    sqlite3_column_int64(search_rows.get(), 0) == expected, "source-cache-records");
            auto row = Json::parse(column_text(records.get(), 1));
            if (file_routing) {
                require(row.is_string() && admitted_sources.contains(row.get_ref<const std::string&>()), "source-cache-records");
                const auto& path = row.get_ref<const std::string&>();
                if (writer_rows && path.ends_with(".java"))
                    writer_rows->add(expected, route_info(path).java_write_keys);
                ++restored;
                continue;
            }
            require(row.is_object() && row.size() == 8 && row.at("path").is_string() &&
                    row.at("source_content_hash").is_string() && row.at("span_hash").is_string() &&
                    row.at("range_origin").is_string() && row.at("byte_start").is_number_unsigned() &&
                    row.at("byte_end").is_number_unsigned() && row.at("start_line").is_number_unsigned() &&
                    row.at("end_line").is_number_unsigned(), "source-cache-records");
            const auto source = admitted_sources.find(row.at("path").get<std::string>());
            require(source != admitted_sources.end() && row.at("source_content_hash") == source->second &&
                    row.at("byte_start").get<std::size_t>() < row.at("byte_end").get<std::size_t>() &&
                    row.at("byte_end").get<std::size_t>() <= source_file_budget(options) &&
                    row.at("start_line").get<std::size_t>() > 0 &&
                    row.at("end_line").get<std::size_t>() >= row.at("start_line").get<std::size_t>(), "source-cache-records");
            if (partitions.empty() || partitions.back().path != &source->first)
                partitions.push_back({expected, &source->first});
            ++restored;
        }
        require(rc == SQLITE_DONE && restored == saved.at("chunks"), "source-cache-records");
        auto count = prepare(raw, "SELECT count(*) FROM chunks");
        require(source_sql_step(count.get(), "cache restore") == SQLITE_ROW && sqlite3_column_int64(count.get(), 0) ==
                static_cast<sqlite3_int64>(restored), "source-cache-records");
        const auto saved_files = saved.at("files").get<std::size_t>();
        const auto saved_bytes = saved.at("source_bytes").get<std::size_t>();
        const auto saved_fallback = saved.at("fallback_chunks").get<std::size_t>();
        const auto saved_indexed = saved.at("indexed_text_bytes").get<std::size_t>();
        require(saved_files == admitted_sources.size() && saved_bytes <= kSourceBytes &&
                saved_fallback <= restored && saved_indexed <= SourceCache::maximum_bytes, "source-cache-records");
        execute(raw, "PRAGMA max_page_count=65536");
        files = saved_files; total_bytes = saved_bytes; fallback_chunks = saved_fallback;
        indexed_text_bytes = saved_indexed;
        chunks = restored;
        partitioned = ranged;
        row_ids = std::move(order);
        restore_records_ms = elapsed_ms_since(validating);
    } catch (const CliError& error) {
        // Rebuilding under an expired deadline cannot recover a timed-out read.
        if (error.code() == "source-discovery-timeout") throw;
        return false;
    } catch (const Json::exception&) { return false; }
    database = std::move(loaded);
    cache_preloaded = warmed;
    cache_cloned = cloned;
    cache_status = "restored";
    return true;
}

bool SourceDiscoveryIndex::Impl::retain_file(const SourceIndexPlan::Entry& entry) {
    if (!entry.unchanged()) return false;
    auto* file = entry.output;
    file->bytes = entry.prior->bytes;
    file->count = entry.prior->count;
    file->indexed = entry.prior->indexed;
    file->fallback = entry.prior->fallback;
    require(file->count <= kRows - chunks && file->bytes <= kSourceBytes - total_bytes &&
            file->indexed <= SourceCache::maximum_bytes - indexed_text_bytes, "source-discovery-byte-limit");
    total_bytes += file->bytes;
    chunks += file->count;
    indexed_text_bytes += file->indexed;
    fallback_chunks += file->fallback;
    ++reused_files;
    reused_chunks += file->count;
    return true;
}

void SourceDiscoveryIndex::Impl::build_index(sqlite3* raw, const SourceIndexPlan* plan) {
    incremental = plan && plan->incremental;
    partitions.clear();
    if (plan) {
        // Delete obsolete text and postings only in the private working copy.
        execute(raw, "PRAGMA secure_delete=ON; INSERT INTO chunks(chunks,rank) VALUES('secure-delete',1);");
    }
    execute(raw, "BEGIN");
    if (incremental) {
        execute(raw, "DELETE FROM cache_meta WHERE id=0");
        remove_changed_rows(raw, *plan);
    }
    files = sources.size();
    if (file_routing) {
        const auto route_started = SteadyClock::now();
        build_file_routes(raw, plan);
        routing_ms += elapsed_ms_since(route_started);
    } else build_source_chunks(raw, plan);
    if (plan) save_source_records(raw, *options.incremental_sources, file_routing, *plan);
    execute(raw, "COMMIT;");
    if (partitioned) {
        row_ids = source_row_order(raw, sources);
        require(row_ids.size() == chunks, "source-cache-records");
        // Compact a fresh index once. A positive FTS5 merge budget folds
        // eligible runs without forcing a rewrite of the entire base on
        // each edit. Check the private copy before committing to this layout.
        execute(raw, incremental ? "INSERT INTO chunks(chunks,rank) VALUES('merge',64)"
                                 : "INSERT INTO chunks(chunks) VALUES('optimize')");
        execute(raw, "INSERT INTO chunks(chunks) VALUES('integrity-check')");
        auto pages = prepare(raw, "PRAGMA page_count");
        require(source_sql_step(pages.get(), "index preparation") == SQLITE_ROW &&
                sqlite3_column_int64(pages.get(), 0) < 61440,
                "source-cache-space");
    }
}

void SourceDiscoveryIndex::Impl::build_source_chunks(sqlite3* raw, const SourceIndexPlan* plan) {
    std::size_t slot = 0;
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    const auto maximum_file_bytes = source_file_budget(options);
    for (const auto& [path, hash] : sources) {
        check_time("source indexing");
        const auto entry = plan ? plan->files.at(slot++) : SourceIndexPlan::Entry{};
        auto* file = entry.output;
        if (retain_file(entry)) {
            if (file->count) partitions.push_back({file->first, &path});
            continue;
        }
        const auto read_started = SteadyClock::now();
        auto content = read_bound_source(options.root, path, hash, maximum_file_bytes);
        if (file) {
            require(options.incremental_sources->digest(content) == file->sha256, "source-cache-source-mismatch");
            file->bytes = content.size();
        }
        total_bytes += content.size();
        require(total_bytes <= kSourceBytes, "source-discovery-byte-limit");
        read_scan_ms += elapsed_ms_since(read_started);
        const auto chunk_started = SteadyClock::now();
        const auto syntax = chunk_source_syntax(content, path);
        require(syntax.coverage_complete, "source-discovery-incomplete-source");
        const auto offsets = source_line_offsets(content);
        chunking_ms += elapsed_ms_since(chunk_started);
        SourceFragmentProjection projection(path, content);
        for (const auto& chunk : syntax.chunks) {
            require(chunks < kRows, "source-discovery-row-limit");
            const auto text = std::string_view(content).substr(chunk.begin, chunk.end - chunk.begin);
            const Json metadata = index_fragment(path, chunk, offsets, text).locator(hash);
            ++chunks;
            const auto id = file ? file->first + static_cast<std::int64_t>(file->count++) :
                                   static_cast<std::int64_t>(chunks);
            if (partitions.empty() || partitions.back().path != &path) partitions.push_back({id, &path});
            const auto index_started = SteadyClock::now();
            require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK,
                    "source-discovery-sql");
            bind_text(record, 2, metadata.dump());
            write_row(record, "source indexing");
            fallback_chunks += chunk.fallback;
            if (file) file->fallback += chunk.fallback;
            require(sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK,
                    "source-discovery-sql");
            const auto& projected = projection.project(text);
            indexed_text_bytes += projected.size();
            if (file) file->indexed += projected.size();
            require(indexed_text_bytes <= SourceCache::maximum_bytes, "source-discovery-byte-limit");
            bind_text(insert, 2, projected);
            write_row(insert, "source indexing");
            sql_index_ms += elapsed_ms_since(index_started);
        }
    }
}

void SourceDiscoveryIndex::Impl::build_file_routes(sqlite3* raw, const SourceIndexPlan* plan) {
    std::size_t slot = 0;
    // A rejected cache restore or incremental attempt can have visited rows.
    if (writer_rows) writer_rows->bits.fill(0);
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    GeneratedInput input(options, options.out_root / kSourceRoutingFile);
    auto source = sources.begin();
    for (std::string line; std::getline(input, line);) {
        check_time("file routing");
        const auto row = Json::parse(line);
        require(source != sources.end() && row.is_array() && row.size() == 3 && row[0] == source->first &&
                row[1] == source->second && row[2].is_string(), "source-discovery-incomplete-source");
        const auto entry = plan ? plan->files.at(slot++) : SourceIndexPlan::Entry{};
        auto* file = entry.output;
        const auto keys = writer_rows && source->first.ends_with(".java") ? route_info(source->first).java_write_keys : 0;
        if (retain_file(entry)) {
            require(file->bytes == line.size() + 1, "source-cache-source-mismatch");
            if (keys) {
                for (std::size_t i = 0; i < file->count; ++i)
                    writer_rows->add(file->first + static_cast<sqlite3_int64>(i), keys);
            }
            ++source;
            continue;
        }
        require(line.size() + 1 <= kSourceBytes - total_bytes, "source-discovery-byte-limit");
        total_bytes += line.size() + 1;
        if (file) file->bytes = line.size() + 1;
        const auto& words = row[2].get_ref<const std::string&>();
        for (std::size_t start = 0; start < words.size();) {
            constexpr std::size_t block_bytes = 8192;
            auto end = std::min(start + block_bytes, words.size());
            if (end < words.size()) end = words.rfind(' ', end);
            require(end != std::string::npos && end > start, "source-discovery-incomplete-source");
            require(chunks < kRows, "source-discovery-row-limit");
            ++chunks;
            const auto id = file ? file->first + static_cast<std::int64_t>(file->count++) :
                                   static_cast<std::int64_t>(chunks);
            if (keys) writer_rows->add(id, keys);
            require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                    sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK, "source-discovery-sql");
            bind_text(record, 2, row[0].dump());
            bind_text(insert, 2, words.substr(start, end - start));
            indexed_text_bytes += end - start;
            if (file) file->indexed += end - start;
            write_row(record, "file routing");
            write_row(insert, "file routing");
            start = end + 1;
        }
        ++source;
    }
    require(input.eof() && !input.bad() && source == sources.end(), "source-discovery-incomplete-source");
}

namespace {
// Intersect the exact key spelling with the file's literal-write filter.
// A collision cannot bring an unrelated file into the verification window.
// The key occurs once in a sorted file vocabulary even if it spans many rows.
std::vector<const std::string*> property_routes(sqlite3* raw, const std::string& key,
                                               const WriterRows& rows, const auto& path_for, const auto& route_info) {
    // Walking postings alone does not load vocabulary pages. Only possible
    // writers need a body lookup, still with the exact case and boundaries.
    auto matches = prepare(raw, "SELECT rowid FROM chunks WHERE chunks MATCH ?1 ORDER BY rowid");
    bind_text(matches, 1, "\"" + key + "\"");
    auto exact = prepare(raw, "SELECT instr(' '||body||' ',?2) FROM chunks WHERE rowid=?1");
    bind_text(exact, 2, " " + key + " ");
    const auto mask = java_write_key_bits(key);
    std::vector<const std::string*> writers;
    int rc;
    while ((rc = source_sql_step(matches.get(), "property routing")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(matches.get(), 0);
        if (!rows.may_contain(id, mask)) continue;
        const auto path = path_for(id);
        if (!path.ends_with(".java")) continue;
        const auto& file = route_info(path);
        if ((file.java_write_keys & mask) != mask || !source_implementation_candidate(path)) continue;
        require(sqlite3_reset(exact.get()) == SQLITE_OK && sqlite3_bind_int64(exact.get(), 1, id) == SQLITE_OK,
                "source-discovery-row-binding");
        const int spelling = source_sql_step(exact.get(), "property routing");
        require(spelling == SQLITE_ROW, "source-discovery-row-binding");
        if (!sqlite3_column_int(exact.get(), 0)) continue;
        // Reserve room for the chain, a rejected sibling and a lexical file.
        if (writers.size() == kFileWindow - kSourceCandidates) return {};
        writers.push_back(file.path);
    }
    require(rc == SQLITE_DONE, "source-discovery-sql");
    return writers;
}

// Only consult the vocabulary of admitted files. The chosen file still
// goes through the ordinary live binding and chunking checks.
void refine_reference_route(sqlite3* raw, const std::string& fragment_expression, const SourcePreference& preference,
                            const std::vector<IndexedFragment>& ranges, const std::map<std::string, std::string>& sources,
                            const auto& path_for, DescriptionWindow& descriptions,
                            std::vector<std::string>& selected, bool& more_files) {
    int rc;
    const auto& query = *preference.passages;
    auto top = prepare(raw, "SELECT rowid FROM route_fragments WHERE route_fragments MATCH ? "
                            "ORDER BY bm25(route_fragments),rowid LIMIT ?");
    const auto& callers = query.caller_expression();
    bind_text(top, 1, callers.empty() ? fragment_expression : fragment_expression + " OR " + callers);
    require(sqlite3_bind_int(top.get(), 2, kPassageWindow) == SQLITE_OK, "source-discovery-sql");
    auto projection = prepare(raw, "SELECT body FROM route_fragments WHERE rowid=?");
    while ((rc = source_sql_step(top.get(), "source vocabulary")) == SQLITE_ROW) {
        const auto id = sqlite3_column_int64(top.get(), 0);
        require(id > 0 && static_cast<std::size_t>(id) <= ranges.size(), "source-discovery-row-binding");
        const auto& part = ranges[static_cast<std::size_t>(id - 1)];
        const auto row = part.locator(sources.at(*part.path));
        if (!callers.empty() && source_implementation_candidate(*part.path)) {
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            const auto text = fragment_text(*indexed, row);
            descriptions.inspected.insert(id);
            descriptions.vocabulary.observe_caller(query, text, *part.path, row.at("start_line").get<int>(),
                                                   query.match(text), preference.terminology);
        } else descriptions.consider(query, id, row, projection);
        if (descriptions.inspected.size() == kDescriptionWindow) break;
    }
    require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    if (const auto target = descriptions.vocabulary.target(preference)) {
        if (!sources.contains(target->path) ||
            std::find(selected.begin(), selected.end(), target->path) != selected.end()) return;
        if (selected.size() == kFileWindow) {
            selected.back() = target->path;
            more_files = true;
        } else selected.push_back(target->path);
        return;
    }
    if (descriptions.vocabulary.clues().empty()) return;
    auto references = prepare(raw, "SELECT rowid FROM chunks WHERE chunks MATCH ? ORDER BY rowid LIMIT 33");
    bind_text(references, 1, descriptions.vocabulary.expression(true));
    std::string additional;
    std::size_t visited = 0;
    while ((rc = source_sql_step(references.get(), "source vocabulary")) == SQLITE_ROW) {
        const auto target = path_for(sqlite3_column_int64(references.get(), 0));
        if (++visited > 32) { additional.clear(); more_files = true; break; }
        if (!source_implementation_candidate(target) ||
            std::find(selected.begin(), selected.end(), target) != selected.end()) continue;
        // Choosing just the first of several unseen owners would hide
        // the ambiguity in the later declaration check.
        if (!additional.empty() && additional != target) { additional.clear(); more_files = true; break; }
        additional = target;
    }
    require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    if (additional.empty()) return;
    if (selected.size() == kFileWindow) {
        selected.back() = std::move(additional);
        more_files = true;
    } else selected.push_back(std::move(additional));
}
} // namespace

Json SourceDiscoveryIndex::Impl::refine_file_routes(sqlite3* raw, const std::string& expression,
        const std::string& fragment_expression, bool distinct_paths_first, bool workspace_configuration,
        const SourceOperationQuery* operation, SourcePreference& preference, PropertySearch* property,
        FileRefinementWork& work, Json& coverage,
        std::span<const SourcePostings::Term> terms, std::string_view selected_path) {
    auto record = prepare(raw, "SELECT payload FROM cache_meta WHERE id=?");
    std::set<std::string> seen;
    std::vector<std::string> selected;
    if (workspace_configuration) {
        // Build/workspace questions need the defining root configuration even
        // when references to workspace roots occupy the lexical file window.
        // Only already admitted files can use these slots in the same window.
        constexpr auto manifests = std::to_array<const char*>({"pnpm-workspace.yaml", "package.json", "turbo.json", "nx.json",
            "lerna.json", "rush.json", "go.work", "Cargo.toml", "settings.gradle.kts", "settings.gradle", "pom.xml", "CMakeLists.txt"});
        for (const auto* path : manifests) {
            if (!sources.contains(path)) continue;
            selected.emplace_back(path);
            seen.insert(path);
            if (selected.size() == 3) break;
        }
    }
    const auto configuration_files = selected_path.empty() ? selected.size() :
        static_cast<std::size_t>(seen.contains(std::string(selected_path)));
    for (const auto& owner : preference.declarations) {
        if (sources.contains(owner.path) && seen.insert(owner.path).second) selected.push_back(owner.path);
    }
    auto route_shortlist = preference.prefers_files() ? 2 * kFileWindow : kFileWindow;
    bool more_files = false;
    int rc;
    const auto path_for = [&](sqlite3_int64 id) {
        check_time();
        require(known_row(id), "source-discovery-row-binding");
        require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                source_sql_step(record.get(), "file routing") == SQLITE_ROW, "source-discovery-row-binding");
        auto path = Json::parse(column_text(record.get(), 0)).get<std::string>();
        require(sqlite3_reset(record.get()) == SQLITE_OK && sources.contains(path), "source-discovery-row-binding");
        return path;
    };
    // A file can span many vocabulary rows. Count distinct paths, including
    // one beyond the shortlist, before deciding whether coverage is complete.
    const auto admit = [&](sqlite3_int64 id) {
        auto path = path_for(id);
        if (!seen.insert(path).second) return;
        if (preference.balance_code && selected.size() == kFileWindow &&
            std::count_if(selected.begin(), selected.end(), [&](const auto& item) {
                return preference.separate_owners ? !program_match(item) : source_documentation_path(item);
            }) >
                static_cast<int>(kFileWindow - code_slots))
            route_shortlist = 2 * kFileWindow;
        if (selected.size() == route_shortlist) more_files = true;
        else selected.push_back(std::move(path));
    };
    constexpr auto prefix = 4 * kFileWindow + 1;
    const auto hits = resident_prefix(raw, {row_ids, token_counts}, postings, terms, prefix, deadline, kRouteCacheBytes);
    if (hits) {
        for (const auto& hit : *hits) {
            admit(hit.second);
            if (more_files) break;
        }
    }
    if (!more_files && (!hits || hits->size() == prefix)) {
        auto search = prepare(raw, "SELECT rowid FROM chunks WHERE chunks MATCH ?1 "
                                   "ORDER BY bm25(chunks),rowid LIMIT -1 OFFSET ?2");
        bind_text(search, 1, expression);
        require(sqlite3_bind_int(search.get(), 2, hits ? static_cast<int>(prefix) : 0) == SQLITE_OK, "source-discovery-sql");
        while ((rc = source_sql_step(search.get(), "file routing")) == SQLITE_ROW) {
            admit(sqlite3_column_int64(search.get(), 0));
            if (more_files) break;
        }
        require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    }
    if (selected.size() > kFileWindow) {
        if (preference.balance_code) {
            const auto end = selected.begin() + kFileWindow;
            auto slot = std::stable_partition(selected.begin(), end,
                [&](const auto& path) { return preference.separate_owners ? program_match(path) : !source_documentation_path(path); });
            for (auto it = end; it != selected.end() && slot < selected.begin() + code_slots; ++it) {
                if (!program_match(*it)) continue;
                std::move_backward(slot, end - 1, end);
                *slot++ = std::move(*it);
            }
        } else {
            std::stable_sort(selected.begin(), selected.end(), [&](const auto& a, const auto& b) {
                return preference.file_priority(a) > preference.file_priority(b);
            });
        }
        selected.resize(kFileWindow);
        more_files = true;
    }
    const auto description_path = [](const std::string& path) {
        return source_documentation_path(path) || test_source_path(path);
    };
    constexpr auto leading_files = kFileWindow * 3 / 4;
    bool added_description = false;
    if (more_files && preference.passages && preference.passages->concepts().active()) {
        // Reserve at most one quarter of a full vocabulary window for files
        // with corroborated terms. File admission and read budgets stay fixed.
        const auto ranking = preference.passages->concepts().shortlist(raw, "chunks", kPassageWindow);
        std::size_t edge = leading_files;
        if (std::none_of(selected.begin(), selected.begin() + leading_files, description_path)) {
            for (const auto id : ranking.descriptions) {
                auto path = path_for(id);
                if (!description_path(path)) continue;
                const auto old = std::find(selected.begin(), selected.end(), path);
                if (old == selected.end()) selected[edge] = std::move(path);
                else std::iter_swap(old, selected.begin() + edge);
                ++edge;
                added_description = true;
                break;
            }
        }
        const auto& callers = preference.passages->caller_expression();
        if (preference.graph && !callers.empty() && !added_description) {
            auto names = operation_shortlist(raw, "chunks", callers);
            while ((rc = source_sql_step(names.get(), "source caller routing")) == SQLITE_ROW) {
                auto path = path_for(sqlite3_column_int64(names.get(), 0));
                if (!source_implementation_candidate(path)) continue;
                const auto old = std::find(selected.begin(), selected.end(), path);
                if (old != selected.end() && old < selected.begin() + edge) break;
                if (old == selected.end()) selected[edge] = std::move(path);
                else std::iter_swap(old, selected.begin() + edge);
                ++edge;
                added_description = true;
                break;
            }
            require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
        }
        for (const auto& candidate : ranking.rows) {
            auto path = path_for(candidate.id);
            if (!source_implementation_candidate(path)) continue;
            const auto old = std::find(selected.begin(), selected.end(), path);
            if (old == selected.end()) selected[edge] = std::move(path);
            else if (old < selected.begin() + edge) continue;
            else std::iter_swap(old, selected.begin() + edge);
            if (++edge == kFileWindow) break;
        }
    }
    if (preference.passages && preference.passages->has_operation()) {
        // A vocabulary hit can earn one verification slot, never a body.
        // Decline equal leaders and let a documented symbol take precedence.
        auto candidates = operation_shortlist(raw, "chunks", preference.passages->operation_expression());
        std::string leader;
        double best = 0;
        while ((rc = source_sql_step(candidates.get(), "source operation routing")) == SQLITE_ROW) {
            const auto score = sqlite3_column_double(candidates.get(), 1);
            if (!leader.empty() && score > best) break;
            auto path = path_for(sqlite3_column_int64(candidates.get(), 0));
            if (!source_implementation_candidate(path)) continue;
            if (!leader.empty()) { leader.clear(); break; }
            leader = std::move(path);
            best = score;
        }
        require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
        if (!leader.empty() && std::find(selected.begin(), selected.end(), leader) == selected.end()) {
            if (selected.size() == kFileWindow) {
                selected.back() = std::move(leader);
                more_files = true;
            } else selected.push_back(std::move(leader));
        }
    }
    // A two-word hint can only choose among already routed files.
    if (preference.terminology && preference.passages->concepts().active() &&
        (!preference.terminology->behavioral || !preference.passages->has_operation()) &&
        sources.contains(preference.terminology->path) &&
        std::find(selected.begin(), selected.end(), preference.terminology->path) == selected.end()) {
        if (selected.size() == kFileWindow) {
            selected.back() = preference.terminology->path;
            more_files = true;
        } else selected.push_back(preference.terminology->path);
    }
    // A file-qualified selection must not read unrelated, possibly stale
    // routes just because they share an extension or a word in the question.
    // Only an existing candidate in the original window can survive.
    if (!selected_path.empty())
        std::erase_if(selected, [&](const auto& path) { return path != selected_path; });
    // A routed index only contains sorted vocabulary. Learn references
    // from verified text once the leading routes have been opened.
    // Leave one file slot for the strongest matching implementation.
    DescriptionWindow descriptions;
    const auto pivot = std::min(selected.size(), leading_files + (added_description ? 1U : 0U));
    if (pivot && pivot < selected.size() && preference.terminology && !preference.terminology->behavioral &&
        preference.graph && preference.passages && !preference.passages->caller_expression().empty()) {
        // The nominated owner can itself be the caller. Read it before the
        // last route is assigned, so its verified edge can still use a slot.
        auto owner = std::find(selected.begin() + pivot, selected.end(), preference.terminology->path);
        if (owner != selected.end()) std::iter_swap(selected.begin() + leading_files - 1, owner);
    }
    selected.reserve(kFileWindow); // the fragment locators borrow paths
    Json declarations = Json::array();
    if (!route_partitions) route_partitions = std::make_unique_for_overwrite<RoutePartitions>();
    // Only the empty schema survives a query. Rolling back the temporary
    // inserts avoids tokenizing the previous window again during DELETE.
    execute(raw, "CREATE VIRTUAL TABLE IF NOT EXISTS temp.route_fragments USING fts5(body, configuration_rank UNINDEXED, tokenize='porter unicode61')");
    FragmentTransaction transaction(raw);
    auto fragment = prepare(raw, "INSERT INTO temp.route_fragments(rowid,body,configuration_rank) VALUES (?,?,?)");
    std::vector<IndexedFragment> ranges;
    std::vector<SourceConcepts::File> parts;
    std::size_t verified_files = 0;
    bool work_limited = false;
    BoundSourceReader routed_files(options.root);
    const auto verify_next = [&](PropertySites* writers = nullptr) -> std::optional<std::string> {
        const auto& path = selected[verified_files];
        check_time();
        const auto& file = route_info(path);
        const auto bytes = file.bytes;
        if (bytes > kSourceBytes - work.bytes) { work_limited = true; return {}; }
        const auto before = source_file_metadata(options.root / path, "read-source-metadata");
        auto loaded = work.read(routed_files, path, sources.at(path),
            std::min(source_file_budget(options), kSourceBytes - work.bytes), verified_files);
        const auto [observation, inserted] = work.observed.emplace(path, before);
        if ((!inserted && observation->second != before) ||
            source_file_metadata(options.root / path, "verify-source-metadata") != before)
            throw_source_changed_during_verification("verify-source-metadata");
        if (!loaded) {
            // An omitted file still consumes its original slot and actual
            // byte cost. Never insert its text in the temporary FTS table.
            work.bytes += before.byte_count;
            return {};
        }
        auto& content = *loaded;
        require(content.size() == bytes, "source-cache-source-mismatch");
        work.bytes += bytes;
        const auto pieces = route_partitions->partition(*file.path, content, writers);
        if (pieces.size() > kRows - work.chunks) { work_limited = true; return {}; }
        work.chunks += pieces.size();
        const auto offsets = source_line_offsets(content);
        for (const auto& owner : preference.declarations)
            if (owner.path == path) append_declaration(declarations, owner, content, offsets,
                                                       sources.at(path), preference.anchors);
        if (!pieces.empty()) parts.push_back({static_cast<sqlite3_int64>(ranges.size() + 1), &path});
        SourceFragmentProjection projection(path, content);
        for (const auto& part : pieces) {
            const auto text = std::string_view(content).substr(part.begin, part.end - part.begin);
            ranges.push_back(index_fragment(path, part, offsets, text));
            require(sqlite3_bind_int64(fragment.get(), 1, static_cast<sqlite3_int64>(ranges.size())) == SQLITE_OK,
                    "source-discovery-sql");
            require(sqlite3_bind_int(fragment.get(), 3, verified_files < configuration_files ? 0 : 1) == SQLITE_OK,
                    "source-discovery-sql");
            const auto& projected = projection.project(text);
            require(projected.size() <= SourceCache::maximum_bytes - work.projected, "source-discovery-byte-limit");
            work.projected += projected.size();
            bind_text(fragment, 2, projected);
            write_row(fragment, "fragment indexing");
        }
        ++verified_files;
        return loaded;
    };
    const auto locate = [&](auto id) {
        require(id > 0 && static_cast<std::size_t>(id) <= ranges.size(), "source-discovery-row-binding");
        const auto& range = ranges[static_cast<std::size_t>(id - 1)];
        return range.locator(sources.at(*range.path));
    };
    if (property && writer_rows) {
        // Only the unverified suffix can move. Every distinct path, including
        // a rejected writer or sibling, costs one normal file slot. Reopening
        // an admitted file for syntax still verifies its complete hash.
        const auto read = [&](const std::string& path, PropertySites* sites = nullptr) -> std::optional<std::string> {
            const auto first = selected.begin() + verified_files;
            const auto found = std::find(selected.begin(), selected.end(), path);
            if (found < first) return routed_files.read(path, sources.at(path), source_file_budget(options));
            if (verified_files == kFileWindow) { work_limited = true; return {}; }
            if (found != selected.end()) std::rotate(first, found, found + 1);
            else {
                if (selected.size() == kFileWindow) { selected.pop_back(); more_files = true; }
                selected.insert(selected.begin() + verified_files, path);
            }
            return verify_next(sites);
        };
        const auto writers = property_routes(raw, property->question.key, *writer_rows, path_for,
            [&](const std::string& path) -> const RouteSize& { return route_info(path); });
        for (const auto* path : writers) if (!read(*path, &property->syntax())) break;
        if (!work_limited && !writers.empty())
            declarations = property->passages(raw, "route_fragments", locate, read, preference);
    }
    const bool read_descriptions = selected_path.empty() && preference.passages && preference.passages->concepts().active() &&
        (std::any_of(selected.begin(), selected.begin() + pivot, description_path) ||
         (preference.graph && !preference.passages->caller_expression().empty()));
    while (!work_limited && verified_files < selected.size()) {
        if (!verify_next()) {
            if (work_limited) break;
            // Only the suffix is mutable. Earlier fragment locators borrow
            // the paths before this position.
            selected.erase(selected.begin() + verified_files);
            continue;
        }
        if (!read_descriptions || verified_files != pivot || !work.changed.empty()) continue;
        refine_reference_route(raw, fragment_expression, preference, ranges, sources,
                               path_for, descriptions, selected, more_files);
    }
    coverage = {{"policy", "file-vocabulary-then-verified-fragments-v1"}, {"file_window", kFileWindow},
                {"verified_files", verified_files}, {"more_matching_files", more_files},
                {"query_work_limited", work_limited},
                {"matching_files_complete", !more_files && !work_limited && work.changed.empty()}};
    const auto match = configuration_files ? fragment_expression + " OR \"workspace\" OR \"package\" OR \"build\"" : fragment_expression;
    if (configuration_files) coverage["workspace_configuration_files"] = std::min(verified_files, configuration_files);
    auto ranked = rank_source_fragments(raw, "route_fragments", match, distinct_paths_first, locate,
        configuration_files != 0, operation, preference, std::move(declarations), parts, std::move(descriptions),
        {}, nullptr, {}, {}, property ? property->projections : 0);
    transaction.discard();
    return ranked;
}

void SourceDiscoveryIndex::Impl::persist(SourceCache& cache, const Json& binding) {
    check_time("cache preparation");
    auto insert = prepare(database.get(), "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    const Json header = {{"binding", binding}, {"files", files}, {"source_bytes", total_bytes},
                         {"indexed_text_bytes", indexed_text_bytes},
                         {"fallback_chunks", fallback_chunks}, {"chunks", chunks}};
    execute(database.get(), "BEGIN");
    require(sqlite3_bind_int64(insert.get(), 1, 0) == SQLITE_OK, "source-discovery-sql");
    bind_text(insert, 2, header.dump());
    write_row(insert, "cache preparation");
    execute(database.get(), "COMMIT;");
    if (!partitioned) execute(database.get(), "INSERT INTO chunks(chunks) VALUES('optimize');");
    execute(database.get(), "INSERT INTO chunks(chunks) VALUES('integrity-check');");
    check_time("cache serialization");
    auto* delta = partitioned ? options.incremental_sources.get() : nullptr;
    auto seal = save_source_cache(database.get(), cache, deadline, delta ? &delta->digest : nullptr,
                                  incremental && delta ? &cache_update : nullptr);
    if (delta) delta->seal = std::move(seal);
}

SourceDiscoveryIndex::Impl::Impl(RuntimeOptions value, const fs::path& cache_directory, const Opening& opening)
    : options(std::move(value)), profile_hash(profile_config_hash(options.profile)) {
    const auto started = SteadyClock::now();
    require(!opening.candidate_membership || (!opening.admission && cache_directory.empty() && options.generation_admission),
            "source-discovery-invalid-binding");
    require(options.root.is_absolute() && options.out_root.is_absolute() &&
            options.root.lexically_normal() == options.root && options.out_root.lexically_normal() == options.out_root &&
            (options.profile.config_source.empty() || fs::path(options.profile.config_source).is_absolute()),
            "source-discovery-invalid-binding");
    check_profile_file();
    if (options.generated_snapshot) {
        const auto& retained = options.generated_snapshot->options();
        require(options.root == retained.root && options.out_root == retained.out_root &&
                matches_profile(retained.profile) && !options.force_source_scan,
                "source-discovery-binding-mismatch");
    }
    auto session = [&]() -> RetrievalSession {
        if (options.generated_snapshot)
            return RetrievalSession(options.generated_snapshot, RetrievalSessionOpenMode::verified_snapshot);
        return RetrievalSession(options, RetrievalSessionOpenMode::verified_snapshot);
    }();
    snapshot_id = session.freshness().snapshot_id;
    const auto& manifest = session.manifest();
    if (options.profile.automatic_project_files && !options.generated_snapshot)
        exclusions = published_project_exclusions(options.profile, manifest);
    file_routing = manifest.value("source_routing", "") == "file-vocabulary-v1";
    if (file_routing) require(options.profile.automatic_project_files, "source-discovery-binding-mismatch");
    const auto check_freshness = [&] {
        const auto check_started = SteadyClock::now();
        (void)validate_current(&opening);
        freshness_ms += elapsed_ms_since(check_started);
    };
    check_freshness();
    const auto& source_counts = manifest.at("source_fact_counts");
    deadline = SteadyClock::now() + std::chrono::seconds(30);
    require(sqlite3_threadsafe() != 0, "source-discovery-sqlite-threading");
    const auto fresh_database = [&]() {
        database = temporary_database(deadline, true);
        return database.get();
    };
    auto* raw = fresh_database();
    std::unique_ptr<SourceCache> cache;
    sources = source_bindings(session.options().profile, manifest);
    if (file_routing) {
        routed_sizes.reserve(sources.size());
        for (const auto& source : manifest.at("source_fact_sources")) {
            const auto pos = sources.find(source.at("path").get_ref<const std::string&>());
            require(pos != sources.end() && source.at("status") == "scanned", "source-discovery-incomplete-source");
            const auto bytes = source.at("bytes").get<std::size_t>();
            selected_source_bytes += bytes;
            std::uint32_t keys = 0;
            if (const auto hint = source.find("java_write_keys"); hint != source.end()) {
                require(pos->first.ends_with(".java") && hint->is_number_unsigned() &&
                        *hint > 0 && *hint <= UINT32_MAX, "source-discovery-row-binding");
                keys = hint->get<std::uint32_t>();
                if (!writer_rows) writer_rows = std::make_unique<WriterRows>();
            }
            require(bytes <= UINT32_MAX, "source-discovery-row-binding");
            routed_sizes.push_back({&pos->first, static_cast<std::uint32_t>(bytes), keys});
        }
        const auto by_path = [](const RouteSize& a, const RouteSize& b) { return *a.path < *b.path; };
        if (!std::is_sorted(routed_sizes.begin(), routed_sizes.end(), by_path))
            std::sort(routed_sizes.begin(), routed_sizes.end(), by_path);
    }
    if (manifest.contains("source_glossary")) {
        const auto terminology_started = SteadyClock::now();
        terminology.build(raw, options, sources);
        terminology_ms = elapsed_ms_since(terminology_started);
    }
    has_jsx = std::any_of(sources.begin(), sources.end(), [](const auto& entry) {
        const auto& path = entry.first;
        if (path.size() < 4 || path[path.size() - 4] != '.') return false;
        const auto suffix = to_lower(path.substr(path.size() - 4));
        return suffix == ".tsx" || suffix == ".jsx";
    });
    require(sources.size() == static_cast<std::size_t>(json_int_value(source_counts, "scanned_files", -1)),
            "source-discovery-incomplete-source");
    const Json identity = source_cache_identity(options);
    const Json binding = source_cache_binding(options, profile_hash, snapshot_id);
    if (!cache_directory.empty()) {
        cache = std::make_unique<SourceCache>(cache_directory, fnv1a64(identity.dump()).substr(8));
        if (restore(*cache, binding, database_schema(raw), sources, opening)) {
            persisted_cache = true;
            check_freshness();
            check_time("cache restore");
            preparation_ms = elapsed_ms_since(started);
            return;
        }
    }
    const auto delta = options.incremental_sources;
    partitioned = delta && !sources.empty() && delta->next.size() == sources.size() &&
        std::equal(sources.begin(), sources.end(), delta->next.begin(), [](const auto& a, const auto& b) {
            return a.first == b.first && a.second == b.second.content_hash && b.second.sha256.size() == 64;
        });
    try {
        std::optional<SourceIndexPlan> plan;
        if (partitioned) plan.emplace(*delta, delta->seed && delta->seed->routed == file_routing);
        if (plan && plan->incremental) {
            auto seed = std::move(delta->seed);
            configure(seed->db.get(), deadline);
            require(database_schema(seed->db.get()) == database_schema(raw), "source-cache-schema");
            execute(seed->db.get(), "PRAGMA max_page_count=65536");
            build_index(seed->db.get(), &*plan);
            database = std::move(seed->db);
        } else {
            build_index(raw, plan ? &*plan : nullptr);
        }
    } catch (const CliError& error) {
        // Never turn an optional acceleration into a lower project limit.
        // Source, permission, safety, deadline and coverage errors propagate.
        if (!partitioned || (error.code() != "source-cache-space" && error.code() != "source-cache-records" &&
            error.code() != "source-cache-schema" && error.code() != "source-discovery-sql")) throw;
        check_time("index preparation");
        partitioned = false;
        row_ids.clear();
        chunks = total_bytes = fallback_chunks = indexed_text_bytes = 0;
        reused_files = reused_chunks = 0;
        build_index(fresh_database(), nullptr);
    }
    if (delta) {
        if (!partitioned) delta->retained_segments = 0;
        delta->seed.reset();
        delta->previous.clear();
        delta->next.clear();
    }
    check_freshness();
    if (cache) {
        const auto persist_started = SteadyClock::now();
        persist(*cache, binding);
        persist_ms += elapsed_ms_since(persist_started);
        persisted_cache = true;
        check_freshness();
    }
    check_time("index preparation");
    preparation_ms = elapsed_ms_since(started);
    // Do not retain the publication lock while idle; a writer must be able to
    // publish a new generation, which the next query then refuses to reuse.
}

IndexFreshness SourceDiscoveryIndex::Impl::validate_current(const Opening* opening) {
    require(!invalidated, "source-discovery-invalidated");
    try {
        check_profile();
        const auto* admission = opening && opening->admission ? opening->admission : options.generation_admission.get();
        const auto freshness = [&] {
            if (!admission) return assess_source_discovery_freshness(options);
            if (opening && opening->candidate_membership)
                return admission->assess_candidate(options, freshness_checks, opening->candidate_membership);
            return admission->assess(options, opening ? &freshness_checks : nullptr);
        }();
        require_current_index_or_throw(freshness);
        require(freshness.snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
        check_profile();
        return freshness;
    } catch (...) {
        invalidated = true;
        throw;
    }
}

void SourceDiscoveryIndex::Impl::require_snapshot_binding(const RuntimeOptions& destination,
                                                           const VerifiedSnapshot& published) const {
    require(published.out_root == destination.out_root && published.snapshot_id == snapshot_id &&
            published.generator_version == kGeneratorVersion, "source-discovery-snapshot-changed");
    const auto rules = published_project_exclusions(destination.profile, published.manifest);
    require_project_exclusions(destination.root, rules);
    require(source_bindings(destination.profile, published.manifest) == sources,
            "source-discovery-binding-mismatch");
    require_project_exclusions(destination.root, rules);
}

void SourceDiscoveryIndex::Impl::persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits) {
    // Bootstrap has one admitted tree under one publication lock. The bounded
    // snapshot read verifies every output against both manifest and admission.
    // Each byte pass ends with a complete inventory, even on a quiet watch.
    persist_checked_cache(options, cache_directory, [&] {
        check_profile();
        const auto lock = lock_index_for_read(options.out_root);
        require(!options.generated_snapshot && generated_index_available(options), "source-discovery-binding-mismatch");
        const auto started = SteadyClock::now();
        const auto published = options.generation_admission->verify_and_load_snapshot(
            options, limits.maximum_payload_bytes, limits.maximum_file_bytes);
        transfer_before_ms = elapsed_ms_since(started);
        const auto binding_started = SteadyClock::now();
        require_snapshot_binding(options, published);
        transfer_snapshot_ms = elapsed_ms_since(binding_started);
        check_profile();
    }, [&] {
        options.generation_admission->verify_content(options);
    });
}

void SourceDiscoveryIndex::Impl::persist_published_cache(const RuntimeOptions& destination,
                                                          const fs::path& cache_directory) {
    require(destination.generation_admission != nullptr, "source-discovery-binding-mismatch");
    persist_checked_cache(destination, cache_directory, [&] {
        validate_current();
        const auto& published = *destination.generation_admission;
        require(published.assess(destination).snapshot_id == snapshot_id,
                "source-discovery-snapshot-changed");
        const auto started = SteadyClock::now();
        options.generation_admission->verify_content_together(options, published, destination, nullptr, &transfer_checks);
        transfer_before_ms = elapsed_ms_since(started);
        const auto binding = SteadyClock::now();
        RetrievalSession session(destination, RetrievalSessionOpenMode::verified_snapshot);
        require(session.freshness().snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
        require(source_bindings(destination.profile, session.manifest()) == sources,
                "source-discovery-binding-mismatch");
        transfer_snapshot_ms = elapsed_ms_since(binding);
    }, [&] {
        options.generation_admission->verify_content_together(options, *destination.generation_admission, destination,
                                                              nullptr, &transfer_checks);
    });
}

void SourceDiscoveryIndex::Impl::persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
        const std::function<void()>& verify_before, const std::function<void()>& verify_after) {
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    require(!persisted_cache, "source-cache-already-persisted");
    require(options.generation_admission && options.root == destination.root && options.root.is_absolute() &&
            options.root.lexically_normal() == options.root && options.out_root.is_absolute() &&
            options.out_root.lexically_normal() == options.out_root && destination.out_root.is_absolute() &&
            destination.out_root.lexically_normal() == destination.out_root &&
            matches_profile(destination.profile),
            "source-discovery-binding-mismatch");
    deadline = SteadyClock::now() + std::chrono::seconds(30);
    transfer_ms = transfer_before_ms = transfer_after_ms = transfer_snapshot_ms = 0;
    transfer_load_ms = transfer_bind_ms = 0;
    transfer_checks = {};
    const auto transfer_started = SteadyClock::now();
    // A failed bootstrap check concerns this index itself. A refusal of a
    // different destination before writing need not retire the candidate.
    bool invalidate_on_failure = &destination == &options;
    try {
        verify_before();
        // A new published copy must acquire its admission during the
        // opening byte pass. No cache state exists before that succeeds.
        require(destination.generation_admission != nullptr, "source-discovery-binding-mismatch");
        check_time("pre-write verification");
        const auto binding = source_cache_binding(destination, profile_hash, snapshot_id);
        SourceCache cache(cache_directory, fnv1a64(source_cache_identity(destination).dump()).substr(8));
        const auto persist_started = SteadyClock::now();
        invalidate_on_failure = true;
        persist(cache, binding);
        persist_ms += elapsed_ms_since(persist_started);
        persisted_cache = true;
        cache_status = "persisted";
        check_profile();
        const auto verification_started = SteadyClock::now();
        verify_after();
        transfer_after_ms = elapsed_ms_since(verification_started);
        check_profile();
        transfer_ms = elapsed_ms_since(transfer_started);
        check_time("post-write verification");
    } catch (...) {
        if (invalidate_on_failure) invalidated = true;
        throw;
    }
}

Json SourceDiscoveryIndex::Impl::preparation_metrics() const {
    std::lock_guard metrics_lock(mutex);
    return {{"files", files}, {"source_bytes", total_bytes}, {"chunks", chunks},
            {"cache_status", persisted_cache && cache_status == "disabled" ? "persisted" : cache_status},
            {"index_builds", cache_status == "restored" || incremental ? 0 : 1},
            {"cache_preloaded", cache_preloaded}, {"cache_cloned", cache_cloned},
            {"restore_image_ms", restore_image_ms}, {"restore_integrity_ms", restore_integrity_ms},
            {"restore_records_ms", restore_records_ms},
            {"cache_update_bytes", cache_update.image_bytes}, {"cache_retained_bytes", cache_update.retained_bytes},
            {"incremental", incremental}, {"reused_files", reused_files}, {"reused_chunks", reused_chunks},
            {"reused_extractions", options.incremental_sources ? options.incremental_sources->reused() : 0},
            {"reused_documents", options.incremental_sources ? options.incremental_sources->reused_documents : 0},
            {"read_scan_ms", read_scan_ms}, {"chunking_ms", chunking_ms},
            {"freshness_ms", freshness_ms}, {"terminology_ms", terminology_ms}, {"routing_ms", routing_ms},
            {"membership_ms", freshness_checks.membership_ms}, {"inputs_ms", freshness_checks.inputs_ms},
            {"membership_walks", freshness_checks.membership_walks},
            {"outputs_ms", freshness_checks.outputs_ms},
            {"sql_index_ms", sql_index_ms}, {"persist_ms", persist_ms},
            {"preparation_ms", preparation_ms}, {"transfer_ms", transfer_ms},
            {"transfer_load_ms", transfer_load_ms}, {"transfer_bind_ms", transfer_bind_ms},
            {"transfer_joint_bytes", transfer_checks.destination_load_bytes},
            {"transfer_inputs_ms", transfer_checks.inputs_ms}, {"transfer_walks", transfer_checks.membership_walks},
            {"transfer_source_read_ms", transfer_checks.source_read_ms},
            {"transfer_artifact_read_ms", transfer_checks.artifact_read_ms},
            {"transfer_mixed_read_ms", transfer_checks.mixed_read_ms},
            {"transfer_verify_ms", transfer_before_ms + transfer_after_ms},
            {"transfer_before_ms", transfer_before_ms}, {"transfer_after_ms", transfer_after_ms},
            {"transfer_snapshot_ms", transfer_snapshot_ms}};
}

SourceDiscoveryIndex::Impl::ReadAdmission SourceDiscoveryIndex::Impl::admit(
    const RuntimeOptions& binding, bool at_snapshot, SteadyClock::time_point started) {
    require(binding.root == options.root && binding.out_root == options.out_root &&
            matches_profile(binding.profile) &&
            (at_snapshot ? options.generated_snapshot && binding.generated_snapshot == options.generated_snapshot
                         : !binding.generated_snapshot || binding.generated_snapshot == options.generated_snapshot),
            "source-discovery-binding-mismatch");
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    deadline = started + std::chrono::seconds(30);
    std::unique_ptr<shin::generated_io::IndexLock> publication_lock;
    try {
        publication_lock = lock_index_for_read(options.out_root);
    } catch (...) {
        invalidated = true;
        throw;
    }
    if (at_snapshot) check_profile();
    else (void)validate_current();
    return {std::move(request_lock), std::move(publication_lock)};
}

std::vector<std::string> SourceDiscoveryIndex::Impl::contract_paths(const Json& keys, bool& truncated) {
    auto* raw = database.get();
    SourceTokenizer tokenizer(raw, SourceTokenizer::Mode::literal);
    std::string expression;
    std::size_t count = 0;
    std::set<std::string> names;
    std::map<std::string, std::size_t> suffixes;
    for (const auto& key : keys) {
        std::string_view name = key.at("name").get_ref<const std::string&>();
        // An explicit Java import and its use can be far apart. Nominate
        // with Owner.MEMBER, then require the complete imported identity
        // when checking both syntax trees. No literal/symbol aliasing.
        if (key.at("protocol") == "java-topic")
            name.remove_prefix(name.rfind('.', name.rfind('.') - 1) + 1);
        if (!names.emplace(name).second) continue;
        // FTS is only a shortlist. Pass literal tokens, never query syntax
        // or a path supplied by the other project.
        std::string clause;
        std::size_t tokens = 0;
        tokenizer.each(name, [&](std::string_view term, auto, auto) {
            if (tokens++) clause += " AND ";
            clause += '"';
            clause += term;
            clause += '"';
        });
        if (!tokens || count + tokens > kQueryTokens) {
            truncated = true;
            continue;
        }
        count += tokens;
        if (!expression.empty()) expression += " OR ";
        expression += '(' + clause + ')';
        // A class prefix and a method route can live in distant partitions.
        // A literal segment may nominate a file, but only the fully parsed
        // path can match the other project. Never probe a placeholder name.
        if (tokens <= 1 || key.at("protocol") != "http") continue;
        // A literal segment may contain several tokens, e.g. "order-items".
        // Keep those tokens together and charge every one to the same cap.
        std::string_view path = name;
        while (!path.empty()) {
            const auto slash = path.rfind('/');
            if (slash == path.npos) break;
            const auto segment = path.substr(slash + 1);
            path = path.substr(0, slash);
            if (segment.empty() || segment.find_first_of("{}$") != segment.npos) continue;
            std::string suffix;
            std::size_t parts = 0;
            tokenizer.each(segment, [&](std::string_view term, auto, auto) {
                if (parts++) suffix += " AND ";
                suffix += '"';
                suffix += term;
                suffix += '"';
            });
            if (!parts) continue;
            if (parts < tokens) suffixes.emplace(std::move(suffix), parts);
            break;
        }
    }
    for (const auto& [suffix, parts] : suffixes) {
        if (parts > kQueryTokens - count) { truncated = true; continue; }
        expression += " OR (" + suffix + ')';
        count += parts;
    }
    if (expression.empty()) return {};
    auto search = prepare(raw, "SELECT rowid FROM chunks WHERE chunks MATCH ?1 ORDER BY bm25(chunks),rowid LIMIT ?2");
    bind_text(search, 1, expression);
    require(sqlite3_bind_int(search.get(), 2, kPassageWindow + 1) == SQLITE_OK, "source-discovery-sql");
    auto record = prepare(raw, "SELECT payload FROM cache_meta WHERE id=?");
    std::vector<std::string> paths;
    std::size_t inspected = 0;
    for (;;) {
        check_time();
        const auto rc = source_sql_step(search.get(), "contract lookup");
        if (rc == SQLITE_DONE) break;
        require(rc == SQLITE_ROW, "source-discovery-sql");
        if (++inspected > kPassageWindow) { truncated = true; break; }
        const auto id = sqlite3_column_int64(search.get(), 0);
        require(known_row(id) && sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                source_sql_step(record.get(), "contract lookup") == SQLITE_ROW, "source-discovery-row-binding");
        const auto payload = Json::parse(column_text(record.get(), 0));
        const auto& path = (file_routing ? payload : payload.at("path")).get_ref<const std::string&>();
        require(sqlite3_reset(record.get()) == SQLITE_OK && sources.contains(path), "source-discovery-row-binding");
        if (!contract_source_path(path, keys) || std::find(paths.begin(), paths.end(), path) != paths.end()) continue;
        if (paths.size() == kFileWindow) { truncated = true; break; }
        paths.push_back(path);
    }
    return paths;
}

Json SourceDiscoveryIndex::Impl::query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
                                       std::optional<SourceContextScope> scope, bool at_snapshot) {
    const bool materialize = scope.has_value();
    validate_queries(queries);
    require(!materialize || queries.size() == 1, "source-context-query-limit");
    const auto started = SteadyClock::now();
    const auto admission = admit(binding, at_snapshot, started);
    const auto admission_ms = elapsed_ms_since(started);
    sqlite3* raw = database.get();
    Statement record(nullptr, sqlite3_finalize);
    Json results = Json::array();
    FileRefinementWork work;
    std::shared_ptr<const SourceGraph> graph;
    const auto current_graph = [&]() -> const SourceGraph& {
        if (!graph) graph = reader_source_graph(options);
        return *graph;
    };
    std::optional<SourceQueryPlan> plan;
    Json context, path_diagnostic;
    double exact_path_ms = 0;
    for (const auto& query : queries) {
        check_time();
        const auto query_started = SteadyClock::now();
        if (materialize && *scope == SourceContextScope::with_relations) {
            if (const auto request = call_path_request(query)) {
                context = collect_source_context(options, snapshot_id, Json::array(), sources, std::nullopt,
                    query, *scope, &current_graph(), QuestionIntent::lookup, nullptr, &*request, &context_cache);
                exact_path_ms = elapsed_ms_since(query_started);
                if (context.at("call_path").at("status") == "observed") {
                    results.push_back({{"query", query}, {"candidates", Json::array()}, {"query_ms", exact_path_ms},
                        {"distinct_paths_first", false}, {"answer_complete", false}, {"source_inspection_required", true}});
                    break;
                }
                path_diagnostic = std::move(context.at("call_path"));
                context = nullptr;
            }
        }
        if (!record) record = prepare(raw, "SELECT payload FROM cache_meta WHERE id=?");
        plan.emplace(options, raw, query, prepare_source_query(raw, query), terminology, current_graph,
                     scope != SourceContextScope::selected, has_jsx);
        auto& [terms, distinct_paths_first, incoming, workspace_configuration, operation, focus, intent] = plan->input;
        auto& preference = plan->preference;
        if (scope == SourceContextScope::with_relations && query.size() <= 512 && preference.target_file.empty())
            plan->prepare_condition(raw, query);
        preference.collect_guard = scope == SourceContextScope::with_relations &&
            plan->context_intent == QuestionIntent::implementation && !incoming && preference.owner_index &&
            preference.declarations.empty() && preference.target_file.empty() && query.size() <= 512;
        // Several spellings may stem to one word (cancelled / cancelling).
        // FTS counts repeated OR phrases repeatedly; keep one representative
        // per stem so inflections cannot multiply that concept's BM25 weight.
        // Match the previous vocabulary's binary stem order and first
        // spelling, including when an expanded term has multiple tokens.
        SourceTokenizer porter(raw, SourceTokenizer::Mode::porter);
        std::map<std::string, std::string_view> first;
        for (const auto& term : terms) {
            porter.each(term, [&](std::string_view stem, auto, auto) { first.try_emplace(std::string(stem), term); });
        }
        std::array<SourcePostings::Term, SourcePostings::max_terms> lookup;
        std::size_t lookup_size = 0;
        // Exact postings cannot represent a prefix. Only the bounded
        // descriptive route can use it. Exact symbol and path reads never do.
        bool eligible = first.size() <= lookup.size() && preference.family.empty();
        std::string expression;
        bool route_documentation = false;
        for (const auto& [stem, term] : first) {
            // Keep the file-routing hint, but rank fragments on the subject.
            // Porter also matches "documentation" to unrelated "document".
            if (focus == SourceFocus::documentation && terms.size() >= 3 && term == "documentation") {
                route_documentation = true;
                continue;
            }
            if (eligible) lookup[lookup_size++] = {stem, term};
            if (!expression.empty()) expression += " OR ";
            expression += '"';
            for (const auto c : term) {
                expression += c;
                if (c == '"') expression += c;
            }
            expression += '"';
            if (!preference.family.empty() && term == preference.family) expression += '*';
        }
        // File routing has a sorted vocabulary rather than source word order.
        // Apply phrase evidence only to actual source fragments.
        auto fragment_expression = expression;
        if (file_routing && route_documentation && !expression.empty()) {
            expression += " OR \"documentation\"";
            eligible = false; // The file expression includes an extra routing hint.
        }
        if (distinct_paths_first) {
            const auto identifiers = source_query_compound_identifiers(query);
            if (identifiers.size() > 1 || (test_focus(focus) && !identifiers.empty())) {
                preference.passages = nullptr;
                eligible = false;
                for (const auto& identifier : identifiers) fragment_expression += " OR \"" + identifier + "\"";
            }
        }
        BoundSourceReader candidates(options.root);
        Json file_coverage;
        Json ranked = Json::array();
        if (!expression.empty() && token_counts.empty()) {
            set_search_cache(raw, chunks, file_routing ? kRouteCacheBytes : 0);
            token_counts.resize(chunks);
        }
        std::optional<PropertySearch> property;
        if (!expression.empty() && scope == SourceContextScope::with_relations) {
            if (auto question = PropertyQuestion::parse(query, *plan))
                property.emplace(PropertySearch{std::move(*question), sources, current_graph, property_sites});
            if (!property && plan->seeks_http_dispatch(query)) {
                // Both index shapes keep annotation tokens. Fetch metadata
                // only; the ordinary declaration route verifies each file.
                auto sites = operation_shortlist(raw, "chunks",
                    R"fts(("RequestMapping" OR "GetMapping" OR "PostMapping" OR "PutMapping" OR "DeleteMapping" OR "PatchMapping") AND ()fts"
                    + expression + ")");
                std::vector<std::string> files;
                int rc;
                while ((rc = source_sql_step(sites.get(), "HTTP handlers")) == SQLITE_ROW) {
                    const auto id = sqlite3_column_int64(sites.get(), 0);
                    require(known_row(id) && sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                            source_sql_step(record.get(), "HTTP handler path") == SQLITE_ROW, "source-discovery-row-binding");
                    const auto data = Json::parse(column_text(record.get(), 0));
                    const auto path = (file_routing ? data : data.at("path")).get<std::string>();
                    require(sqlite3_reset(record.get()) == SQLITE_OK && sources.contains(path), "source-discovery-row-binding");
                    if (path.ends_with(".java") && program_match(path)) append_unique_string(files, path);
                }
                require(rc == SQLITE_DONE, "source-discovery-sql");
                if (!files.empty()) plan->select_http_dispatch(current_graph(), files);
            }
        }
        std::string selected_path;
        if (scope == SourceContextScope::selected) {
            auto constraint = source_query_file_constraint(query);
            work.allow_changed_tail = constraint.empty() && !incoming && !workspace_configuration &&
                query.size() <= 128 && std::all_of(query.begin(), query.end(), [](unsigned char c) {
                    return is_ascii_alnum(c) || c == '_' || c == '$';
                });
            if (sources.contains(constraint)) selected_path = std::move(constraint);
        }
        if (file_routing && !expression.empty()) {
            ranked = refine_file_routes(raw, expression, fragment_expression, distinct_paths_first,
                workspace_configuration, operation ? &*operation : nullptr, preference,
                property ? &*property : nullptr, work, file_coverage,
                std::span(lookup).first(eligible ? lookup_size : 0), selected_path);
        } else if (!expression.empty()) {
            std::string_view prior_path;
            std::string content;
            std::vector<std::size_t> offsets;
            for (const auto& owner : preference.declarations) {
                if (!sources.contains(owner.path)) continue;
                if (prior_path != owner.path) {
                    content = candidates.read(owner.path, sources.at(owner.path), source_file_budget(options));
                    offsets = source_line_offsets(content);
                    prior_path = owner.path;
                }
                append_declaration(ranked, owner, content, offsets, sources.at(owner.path), preference.anchors);
            }
            const auto locate = [&](auto id) {
                require(known_row(id), "source-discovery-row-binding");
                require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                        source_sql_step(record.get(), "source lookup") == SQLITE_ROW,
                        "source-discovery-row-binding");
                auto candidate = Json::parse(column_text(record.get(), 0));
                require(sqlite3_reset(record.get()) == SQLITE_OK, "source-discovery-sql");
                return candidate;
            };
            if (property) {
                ranked = property->passages(raw, "chunks", [&](auto id) {
                    check_time();
                    return locate(id);
                }, [&](const auto& path) {
                    return candidates.read(path, sources.at(path), source_file_budget(options));
                }, preference);
            }
            ranked = rank_source_fragments(raw, "chunks", fragment_expression, distinct_paths_first, locate,
               false, operation ? &*operation : nullptr, preference, std::move(ranked), partitions, {},
               {row_ids, token_counts}, eligible ? &postings : nullptr, std::span(lookup).first(lookup_size), deadline,
               property ? property->projections : 0);
        }
        if (!selected_path.empty())
            ranked.erase(std::remove_if(ranked.begin(), ranked.end(), [&](const Json& candidate) {
                return candidate.at("path") != selected_path;
            }), ranked.end());
        if (scope != SourceContextScope::selected)
            refine_call_examples(*plan, current_graph, query, candidates, source_file_budget(options), ranked);
        // Refine the leading file during its existing bound read, before
        // rank numbers, relation selection or the delivery budget are fixed.
        for (std::size_t i = 0; i < ranked.size();) {
            const auto& path = ranked[i].at("path").get_ref<const std::string&>();
            MemberQuestion member;
            if (i == 0 && ranked[i].at("range_origin") != "call-site-window" &&
                scope != SourceContextScope::selected && !operation && !workspace_configuration &&
                preference.declarations.empty() && !preference.prefers_files())
                member = MemberQuestion::parse(query, path, intent);
            const bool style = i == 0 && scope != SourceContextScope::selected &&
                preference.focus == SourceFocus::styles && path.ends_with(".css");
            if (style || !member.owner.empty() || (!file_routing && (at_snapshot || cache_status == "restored"))) {
                const auto& expected = ranked[i].at("source_content_hash").get_ref<const std::string&>();
                require(sources.contains(path) && sources.at(path) == expected, "source-cache-source-mismatch");
                auto loaded = work.read(candidates, path, expected, source_file_budget(options), i);
                if (!loaded) {
                    ranked.erase(ranked.begin() + i);
                    continue;
                }
                const auto& content = *loaded;
                if (style) refine_style_window(query, path, content, ranked[i]);
                if (!member.owner.empty()) {
                    std::optional<SourcePassageQuery> literal;
                    if (!preference.passages) literal.emplace(raw, query, false, false);
                    member.refine(options, query, literal ? *literal : *preference.passages, content, ranked);
                }
                // Materialization independently verifies the final source
                // bytes, even for excerpts omitted by the delivery budget.
                if (!materialize) {
                    const auto& candidate = ranked[i];
                    const auto begin = candidate.at("byte_start").get<std::size_t>();
                    const auto end = candidate.at("byte_end").get<std::size_t>();
                    const auto offsets = source_line_offsets(content);
                    const auto line = [&](std::size_t position) {
                        return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), position) - offsets.begin());
                    };
                    require(begin < end && end <= content.size() && end - begin <= 1024 &&
                            fnv1a64(std::string_view(content).substr(begin, end - begin)) == candidate.at("span_hash").get_ref<const std::string&>() &&
                            line(begin) == candidate.at("start_line").get<std::size_t>() && line(end - 1) == candidate.at("end_line").get<std::size_t>(),
                            "source-cache-source-mismatch");
                }
            }
            ranked[i]["rank"] = i + 1;
            ++i;
        }
        results.push_back({{"query", query}, {"candidates", std::move(ranked)}, {"query_ms", elapsed_ms_since(query_started)},
                           {"distinct_paths_first", distinct_paths_first},
                           {"answer_complete", false}, {"source_inspection_required", true}});
        if (!file_coverage.is_null()) results.back()["file_coverage"] = std::move(file_coverage);
    }
    const auto collection_started = SteadyClock::now();
    if (materialize && plan) {
        plan->prepare_context(raw, queries.front(), terminology);
        context = collect_source_context(options, snapshot_id, results[0].at("candidates"), sources,
                                         plan->input.incoming_terms, queries.front(),
                                         work.changed.empty() ? *scope : SourceContextScope::selected_with_omissions,
                                         graph.get(), plan->context_intent, &plan->preference, nullptr, &context_cache);
        if (!path_diagnostic.is_null()) context["call_path"] = std::move(path_diagnostic);
        if (*scope == SourceContextScope::with_relations && results[0].contains("file_coverage")) {
            context["file_coverage"] = results[0].at("file_coverage");
            if (context.at("file_coverage").at("matching_files_complete") == false)
                context["collection_complete"] = false;
        }
        require(context.dump().size() <= context.at("limits").at("max_serialized_bytes").get<std::size_t>(),
                "source-discovery-output-limit");
    }
    const auto collection_ms = exact_path_ms + elapsed_ms_since(collection_started);
    // Explicit snapshot calls verify returned sources above; the owner supplies
    // final source/authority checks. Regular calls still recheck the corpus.
    const auto revalidation_started = SteadyClock::now();
    IndexFreshness freshness;
    if (at_snapshot) {
        check_profile();
        // check_profile just validated the live rules of this exact
        // snapshot. Describe it without reopening an identical session.
        freshness = options.generated_snapshot->unassessed_freshness();
    } else freshness = validate_current();
    check_time();
    Json result = {{"schema_version", "shin.source-candidates.v1"}, {"ok", true},
        {"profile", options.profile.id}, {"root", options.root.generic_string()},
        {"source_scope", source_discovery_scope(options.profile)},
        {"snapshot_id", freshness.snapshot_id}, {"index_freshness", index_freshness_json(freshness)},
        {"policy", "source-english-intent-porter-bm25-v11"},
        {"admission", at_snapshot ? "immutable-publication-and-selected-source-hashes" :
            "verified-publication-and-uncached-source-hashes-not-output-regeneration"},
        {"sqlite_version", sqlite3_libversion()}, {"model_runs", 0}, {"default_brief_changed", false},
        {"files", files}, {"chunks", chunks}, {"source_bytes", total_bytes},
        {"indexed_text_bytes", indexed_text_bytes},
        {"fallback_chunks", fallback_chunks},
        {"limits", {{"max_source_bytes", kSourceBytes}, {"max_file_bytes", source_file_budget(options)},
                    {"max_chunks", kRows}, {"records_per_query", 8}, {"records_per_file", 2}}},
        {"preparation_ms", successful_queries == 0 ? preparation_ms : 0.0},
        {"index_preparation_ms", preparation_ms}, {"admission_ms", admission_ms},
        {"batch_ms", elapsed_ms_since(started)},
        {"total_ms", elapsed_ms_since(started) + (successful_queries == 0 ? preparation_ms : 0.0)},
        {"reuse", {{"index_builds", cache_status == "restored" ? 0 : 1}, {"query_sequence", successful_queries + 1},
                    {"reused", successful_queries > 0}, {"persistent", cache_status != "disabled"}}},
        {"cache", {{"status", cache_status}, {"derived", true}, {"maintenance", "immutable-replacement-no-wal"}}},
        {"revalidation_ms", elapsed_ms_since(revalidation_started)},
        {"process_peak_rss_bytes", process_peak_rss_bytes()}, {"sqlite_process_memory_bytes", sqlite3_memory_used()},
        {"results", std::move(results)}};
    if (file_routing) {
        result["preparation_input"] = "verified-file-vocabulary";
        result["selected_source_bytes"] = selected_source_bytes;
        result["refinement_source_bytes"] = work.bytes;
        result["refinement_chunks"] = work.chunks;
        for (const auto& [path, observed] : work.observed) {
            if (profile_path_contains_symlink(options.root, path) ||
                source_file_metadata(options.root / path, "verify-source-metadata") != observed)
                throw_source_changed_during_verification("verify-source-metadata");
        }
    }
    if (materialize) {
        result["schema_version"] = "shin.source-context.v1";
        result["context"] = std::move(context);
        if (!work.changed.empty()) result["changed_candidates_omitted"] = work.changed.size();
        result["collection_ms"] = collection_ms;
    }
    require(result.dump().size() <= (materialize ? 128 : 512) * 1024, "source-discovery-output-limit");
    ++successful_queries;
    return result;
}

SourceDiscoveryIndex::SourceDiscoveryIndex(RuntimeOptions options, const fs::path& cache_directory,
                                           const GenerationAdmission* preparation_admission,
                                           const std::function<bool()>& candidate_membership,
                                           PreloadedSourceCache* preloaded, std::string_view committed_seal)
    : impl_(std::make_unique<Impl>(std::move(options), cache_directory,
                                   Impl::Opening{preparation_admission, candidate_membership, preloaded, committed_seal})) {}
SourceDiscoveryIndex::~SourceDiscoveryIndex() = default;
void SourceDiscoveryIndex::release_cached_pages() noexcept {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || !impl_->options.generated_snapshot || !impl_->database || impl_->invalidated) return;
    auto* db = impl_->database.get();
    if (sqlite3_get_autocommit(db)) (void)sqlite3_db_release_memory(db);
}
Json SourceDiscoveryIndex::query(const RuntimeOptions& binding, const std::vector<std::string>& queries) {
    return impl_->query(binding, queries);
}
Json SourceDiscoveryIndex::context(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::with_relations);
}
void SourceDiscoveryIndex::persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits) {
    impl_->persist_prepared_cache(cache_directory, limits);
}
void SourceDiscoveryIndex::persist_published_cache(const RuntimeOptions& destination,
                                                   const fs::path& cache_directory) {
    impl_->persist_published_cache(destination, cache_directory);
}
std::shared_ptr<const GenerationAdmission> SourceDiscoveryIndex::persist_published_copy(
    RuntimeOptions destination, const std::string& expected_snapshot, SnapshotLoadLimits limits,
    const fs::path& cache_directory, PublicationObservation& closing_read) {
    const auto& candidate = impl_->options;
    require(candidate.generation_admission && !destination.generated_snapshot && generated_index_available(destination),
            "source-discovery-binding-mismatch");
    require(expected_snapshot == impl_->snapshot_id, "source-discovery-snapshot-changed");
    destination.generation_admission.reset();
    PublicationObservation observed;
    impl_->persist_checked_cache(destination, cache_directory, [&] {
        const auto started = SteadyClock::now();
        try {
            impl_->check_profile();
            require(candidate.generation_admission->snapshot_ == expected_snapshot, "source-discovery-snapshot-changed");
            destination.generation_admission = candidate.generation_admission->verify_published_copy(
                candidate, destination, [&] {
                    const auto loading = SteadyClock::now();
                    auto snapshot = load_refresh_snapshot(destination.out_root, limits.maximum_payload_bytes,
                                                          limits.maximum_file_bytes);
                    require(snapshot.snapshot_id == expected_snapshot, "source-discovery-snapshot-changed");
                    impl_->transfer_load_ms = elapsed_ms_since(loading);
                    return snapshot;
                }, observed.snapshot, impl_->transfer_checks, impl_->transfer_bind_ms);
            impl_->check_profile();
        } catch (...) {
            impl_->invalidated = true;
            throw;
        }
        impl_->transfer_before_ms = elapsed_ms_since(started);
        const auto binding = SteadyClock::now();
        impl_->require_snapshot_binding(destination, observed.snapshot);
        impl_->transfer_snapshot_ms = elapsed_ms_since(binding);
    }, [&] {
        candidate.generation_admission->verify_content_together(candidate, *destination.generation_admission,
                                                                destination, &observed.sources, &impl_->transfer_checks);
    });
    closing_read = std::move(observed);
    return destination.generation_admission;
}
Json SourceDiscoveryIndex::preparation_metrics() const {
    return impl_->preparation_metrics();
}
Json SourceDiscoveryIndex::query_at_snapshot(const RuntimeOptions& binding, const std::vector<std::string>& queries) {
    return impl_->query(binding, queries, {}, true);
}
Json SourceDiscoveryIndex::context_at_snapshot(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::with_relations, true);
}
Json SourceDiscoveryIndex::contracts_at_snapshot(const RuntimeOptions& binding, const Json& analysis) {
    require(valid_contract_lookup(analysis), "invalid-inspect-view");
    const auto admission = impl_->admit(binding, true, SteadyClock::now());
    bool truncated = false;
    const auto paths = impl_->contract_paths(analysis.at("keys"), truncated);
    auto result = inspect_contract_candidates(binding, binding.generated_snapshot->manifest(), impl_->snapshot_id,
                                              analysis, paths, truncated);
    impl_->check_profile();
    impl_->check_time("contract inspection");
    return result;
}
Json SourceDiscoveryIndex::selected_context_at_snapshot(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::selected, true);
}

Json discover_source_candidates(const RuntimeOptions& options, const std::vector<std::string>& queries) {
    validate_queries(queries);
    for (const auto& query : queries) validate_source_discovery_query_budget(query);
    SourceDiscoveryIndex index(options);
    return index.query(options, queries);
}
}  // namespace shin::context
