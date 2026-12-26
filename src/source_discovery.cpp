#include "source_discovery.h"
#include "context_internal.h"
#include "project_files.h"
#include "generated_io.h"
#include "generated_snapshot.h"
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
constexpr std::size_t kFileWindow = 16;
constexpr std::size_t kQueryTokens = 64;
constexpr std::size_t kExpandedTerms = 256;
constexpr std::size_t kSourceCandidates = 8;
constexpr std::size_t kOperationWindow = 160;
constexpr std::size_t kPassageWindow = 96;
constexpr std::size_t kDescriptionWindow = SourceConcepts::max_descriptions;
constexpr std::size_t kReferenceWindow = 10;
constexpr std::size_t kOperationProbes = 8;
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
    require(rc == SQLITE_OK, "source-discovery-sql");
    return result;
}

[[noreturn]] void discovery_timeout(const char* stage) {
    throw CliError("source-discovery-timeout", "source-discovery",
                   std::string("Source discovery exceeded its time limit during ") + stage + ".",
                   1, false, "Check system load and retry the operation.");
}

void execute(sqlite3* database, const char* sql) {
    const auto rc = sqlite3_exec(database, sql, nullptr, nullptr, nullptr);
    // The only interrupt source on these private handles is the deadline
    // progress handler, including during the FTS integrity check.
    if (rc == SQLITE_INTERRUPT) discovery_timeout("SQLite execution");
    require(rc == SQLITE_OK, "source-discovery-sql");
}

// Pay for the reader's search structures out of the existing page-cache target.
// A page is 4 KiB in the private image. This is a target, not an RSS cap.
void set_search_cache(sqlite3* db, std::size_t rows, std::size_t extra_bytes = 0) {
    constexpr std::size_t page = 4096;
    constexpr std::size_t per_page = page / sizeof(std::uint16_t);
    static_assert(kRows * sizeof(std::uint16_t) + SourcePostings::budget + kRoutePartitionBytes < kSearchCacheKiB * 1024);
    const auto reserved = (rows + per_page - 1) / per_page * (page / 1024) + extra_bytes / 1024;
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
    const int rc = sqlite3_step(statement.get());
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
                       const auto& locate, Json& ranked) {
    if (!query.seeks_statement() || ranked.empty()) return;
    unsigned best = 0;
    auto choice = inspected.end();
    // Zero tests and limit assignments are common across unrelated
    // implementations. Only refine the independently selected file.
    const bool local = query.local_condition();
    const auto& first = ranked.front().at("path").get_ref<const std::string&>();
    bool tied = false;
    for (auto it = inspected.begin(); it != inspected.end(); ++it) {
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
    if (choice == inspected.end() || tied) return;
    const auto& part = choice->second;
    std::size_t count = 0, last = 0;
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        auto& row = ranked[i];
        if (row.at("path") != part.path) continue;
        if (row.at("byte_start") < part.begin + part.text.size() && part.begin < row.at("byte_end")) {
            // An existing full lexical match also deserves delivery priority.
            // Preserve the candidate order, range and any more specific origin.
            if (i && row.at("byte_start") == part.begin && row.at("byte_end") == part.begin + part.text.size() &&
                (row.at("range_origin") == "syntax-partition" || row.at("range_origin") == "bounded-text-fallback"))
                row["range_origin"] = "implementation-detail";
            return;
        }
        ++count;
        last = i;
    }
    auto row = locate(choice->first);
    row["range_origin"] = "implementation-detail";
    if (count >= 2) ranked.erase(ranked.begin() + last);
    ranked.insert(ranked.begin() + 1, std::move(row));
    if (ranked.size() > kSourceCandidates) ranked.erase(ranked.end() - 1);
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
    while ((rc = sqlite3_step(search.get())) == SQLITE_ROW) {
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
    if (rc == SQLITE_INTERRUPT) discovery_timeout("source declaration");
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
        while ((rc = sqlite3_step(search.get())) == SQLITE_ROW)
            ids.push_back(sqlite3_column_int64(search.get(), 0));
        if (rc == SQLITE_INTERRUPT) discovery_timeout("source vocabulary");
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
    std::vector<std::size_t> offsets{0};
    for (std::size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\n') offsets.push_back(i + 1);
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
    while ((rc = sqlite3_step(search.get())) == SQLITE_ROW) {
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
    if (rc == SQLITE_INTERRUPT) discovery_timeout("source operations");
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

Json rank_source_fragments(sqlite3* db, const std::string& table, const std::string& expression,
                           bool distinct_paths_first, const auto& locate, bool workspace_configuration,
                           const SourceOperationQuery* operation, const SourcePreference& preference, Json ranked,
                           std::span<const SourceConcepts::File> partitions, DescriptionWindow descriptions = {},
                           SourceTokenCounts counts = {}, SourcePostings* postings = nullptr,
                           std::span<const SourcePostings::Term> terms = {}, SteadyClock::time_point deadline = {}) {
    // Temporary route fragments are replaced on each query and must never
    // share lengths with chunks, even when their row IDs happen to match.
    Statement search(nullptr, sqlite3_finalize);
    const auto* passages = preference.passages;
    const bool broaden = passages && passages->concepts().active();
    const bool constrained = passages && passages->has_constraint();
    const bool short_description = !broaden && preference.terminology.has_value();
    const auto reserved = constrained ? kReferenceWindow + (passages->has_operation() ? kOperationProbes : 0) :
                          short_description ? kReferenceWindow : 0;
    std::optional<DocumentedBoundary> boundary;
    InspectedPassages inspected_rows;
    std::vector<std::pair<sqlite3_int64, Json>> prose;
    std::vector<PassageHit> hits;
    const auto window = passages ? kPassageWindow : kOperationWindow;
    // Access bodies by row ID so sorting FTS hits never buffers source text.
    // Reuse verified lexical projections if the two shortlists overlap.
    auto projection = operation || passages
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
    std::size_t inspected = 0;
    // The resident window replaces only the ordered SQL prefix. If it
    // lacks distinct files, resume at exactly the same offset in FTS5.
    const int prefix = static_cast<int>(passages || operation ? window : 4 * kSourceCandidates);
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
            const auto rc = resident ? SQLITE_DONE : sqlite3_step(search.get());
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
            inspected_rows.size() < kPassageWindow - kSupplementReserve && source_implementation_candidate(path) :
            !source_documentation_path(path));
        if (broaden && !check_passage && inspected <= window &&
            prose.size() + descriptions.inspected.size() < kDescriptionWindow && !descriptions.inspected.contains(id) &&
            (source_documentation_path(path) || test_source_path(path))) prose.emplace_back(id, candidate);
        if ((check_operation || check_passage) && inspected <= window) {
            const auto indexed = projected_row(projection, id);
            require(indexed.has_value(), "source-discovery-row-binding");
            const auto text = fragment_text(*indexed, candidate);
            if (check_operation && source_fragment_matches_operation(*operation, text)) operation_fragments.emplace(path, candidate);
            if (check_passage) {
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
        if (!selecting_paths) continue;
        const auto occurrence = ++per_path[path];
        if (occurrence > 2) continue;
        if (distinct_paths_first && occurrence == 2) deferred.push_back(std::move(candidate));
        else ranked.push_back(std::move(candidate));
        if (!operation && !passages && ranked.size() == shortlist) break;
    }
    for (auto& candidate : deferred) {
        if (ranked.size() >= kSourceCandidates) break;
        ranked.push_back(std::move(candidate));
    }
    if (preference.prefers_files()) {
        std::stable_partition(ranked.begin(), ranked.end(), [&](const Json& row) {
            return preference.prefers_path(row.at("path").get_ref<const std::string&>());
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
        ranked = supplement_passages(*passages, ranking, inspected_rows, projection, locate,
                                     distinct_paths_first, !hits.empty(), descriptions.inspected.size() + probes + boundary.has_value(),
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
        include_statement(*passages, inspected_rows, locate, ranked);
    }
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
    std::vector<SyntaxChunk> partition(const std::string& path, std::string_view masked) {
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
        auto plan = chunk_source_syntax(masked, path);
        require(plan.coverage_complete, "source-discovery-incomplete-source");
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
    PythonLead lead;
    if (target.usage == UsageKind::python_start) {
        const auto prefix = std::string_view(content).substr(begin, 4096);
        lead = python_lead(prefix, target.symbol);
        if (!lead.name_end) return;
        const auto through = lead.statement_end ? lead.statement_end : lead.name_end;
        last = std::min(first + 24, first + 1 + static_cast<std::size_t>(
            std::count(prefix.begin(), prefix.begin() + through - 1, '\n')));
    }
    auto end = begin;
    for (auto line = first + 1; line <= last; ++line) {
        const auto next = line < offsets.size() ? offsets[line] : content.size();
        if (next - begin > 640) break;
        end = next;
    }
    const auto text = std::string_view(content).substr(begin, end - begin);
    if (lead.name_end > text.size() || !mentions_identifier(text, target.symbol)) return;
    if ((target.usage == UsageKind::dependency || target.usage == UsageKind::callee) &&
        !mentions_identifier(source_code_only(text), target.symbol)) return;
    auto row = index_fragment(target.path, {begin, end}, offsets, text).locator(hash);
    if (target.usage == UsageKind::dependency) {
        if (rows.empty() || !call_owner_window(rows.front().at("range_origin").get_ref<const std::string&>())) return;
        row["range_origin"] = "referenced-definition";
        row["target_symbol"] = target.symbol;
        rows.push_back(std::move(row));
        return;
    }
    if (target.usage == UsageKind::definition || target.usage == UsageKind::callee ||
        target.usage == UsageKind::python_start) {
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
    const auto focus = workspace_configuration || operation ? SourceFocus::lexical :
        source_query_focus(query, terms, incoming.has_value());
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
    Database database{nullptr, sqlite3_close};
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
    Json query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
               std::optional<SourceContextScope> scope = {}, bool at_snapshot = false);
    void persist_published_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
                                 PublicationObservation* closing_read = nullptr);
    void persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits);
    void persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
                               const std::function<void()>& verify_before, const std::function<void()>& verify_after);
    void require_snapshot_binding(const RuntimeOptions& destination, const VerifiedSnapshot& snapshot) const;
    Json preparation_metrics() const;
    void build_file_routes(sqlite3* raw);
    void build_source_chunks(sqlite3* raw);
    void build_index(sqlite3* raw, bool update);
    bool retain_file(IncrementalSources::File* file, const std::string& path);
    bool incremental = false, partitioned = false;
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
                            const SourcePreference& preference, FileRefinementWork& work, Json& coverage,
                            std::span<const SourcePostings::Term> terms);
    bool restore(const SourceCache& cache, const Json& binding, const Json& schema,
                 const std::map<std::string, std::string>& sources, const Opening& opening);
    void persist(SourceCache& cache, const Json& binding);
    IndexFreshness validate_current(const Opening* opening = nullptr);
    void check_time(const char* stage = "source search") const {
        if (SteadyClock::now() >= deadline) discovery_timeout(stage);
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
    Database database{nullptr, sqlite3_close};
    std::size_t chunks = 0;
    std::map<std::string, std::string> sources;
    // Routing only needs a size in addition to the admitted path. The
    // source map is immutable for this reader and owns all path strings.
    struct RouteSize { const std::string* path; std::size_t bytes; };
    std::vector<RouteSize> routed_sizes;
    std::unique_ptr<RoutePartitions> route_partitions;
    SourceTerminology terminology;
    bool has_jsx = false;
    std::size_t files = 0, total_bytes = 0, fallback_chunks = 0;
    std::size_t indexed_text_bytes = 0;
    std::size_t successful_queries = 0;
    double preparation_ms = 0, read_scan_ms = 0, chunking_ms = 0, sql_index_ms = 0, persist_ms = 0;
    double freshness_ms = 0, terminology_ms = 0, routing_ms = 0;
    AdmissionTimings freshness_checks;
    AdmissionTimings transfer_checks;
    double transfer_ms = 0, transfer_verify_ms = 0, transfer_snapshot_ms = 0;
    bool invalidated = false;
    bool persisted_cache = false;
    bool cache_preloaded = false;
    std::string cache_status = "disabled";
};

namespace {
Json database_schema(sqlite3* db) {
    auto query = prepare(db, "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY name");
    Json rows = Json::array();
    int rc;
    while ((rc = sqlite3_step(query.get())) == SQLITE_ROW) {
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
                                       const std::string& snapshot, const std::string& seal) {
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
        sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, 16384);
        sqlite3_limit(raw, SQLITE_LIMIT_SQL_LENGTH, 16384);
        require(sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK &&
                sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK, "source-discovery-sql");
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        if (sqlite3_step(header.get()) != SQLITE_ROW) return;
        const auto saved = Json::parse(column_text(header.get(), 0));
        const auto mode = source_record_mode(raw);
        if (!mode || saved.at("binding") !=
            source_cache_binding(options, profile_config_hash(options.profile), snapshot)) return;
        seed->routed = *mode;
        load_source_records(raw, delta, options.out_root);
        require(delta.previous.size() == saved.at("files"), "source-cache-records");
        delta.seed = std::move(seed);
    } catch (const Json::exception&) { delta.previous.clear(); delta.release_segments(); }
      catch (const CliError& error) {
        delta.previous.clear(); delta.release_segments();
        if (error.code() != "source-cache-records" && error.code() != "source-discovery-sql") throw;
    }
}

namespace {
void set_sql_deadline(sqlite3* db, SteadyClock::time_point& deadline) {
    sqlite3_progress_handler(db, 1000, [](void* pointer) {
        return SteadyClock::now() >= *static_cast<const SteadyClock::time_point*>(pointer) ? 1 : 0;
    }, &deadline);
}

void configure(sqlite3* db, SteadyClock::time_point& deadline) {
    // SQLite owns the temporary file and spills pages instead of retaining the
    // complete FTS image. This is a page-cache target, not a total RSS promise.
    set_search_cache(db, 0);
    execute(db, "PRAGMA mmap_size=0; PRAGMA temp_store=FILE");
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 16384);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 16384);
    require(sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK &&
            sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK, "source-discovery-sql");
    set_sql_deadline(db, deadline);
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

void verify_cache_integrity(sqlite3* raw, const Json& schema) {
    require(database_schema(raw) == schema, "source-cache-schema");
    auto health = prepare(raw, "PRAGMA quick_check(1)");
    require(sqlite3_step(health.get()) == SQLITE_ROW && column_text(health.get(), 0) == "ok" &&
            sqlite3_step(health.get()) == SQLITE_DONE, "source-cache-integrity");
    execute(raw, "INSERT INTO chunks(chunks) VALUES('integrity-check')");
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
    db = temporary_database(prepared->deadline, false);
    {
        // Never recover pending writes or hold the private image lock while
        // waiting for the publisher's final receipt.
        SourceCache cache(directory, key, SourceCache::Open::existing);
        const auto copy = copy_source_cache(cache, db.get(), deadline, [&](std::size_t size, const auto& read) {
            prepared->seal = source_image_seal(digest, size, read);
            return SteadyClock::now() < deadline;
        });
        if (copy != SourceCacheCopy::copied) return {};
    }
    const auto schema = temporary_database(prepared->deadline, true);
    verify_cache_integrity(db.get(), database_schema(schema.get()));
    return prepared;
}

bool SourceDiscoveryIndex::Impl::restore(const SourceCache& cache, const Json& binding, const Json& schema,
                                         const std::map<std::string, std::string>& admitted_sources, const Opening& opening) {
    Database loaded(nullptr, sqlite3_close);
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
        set_sql_deadline(loaded.get(), deadline);
    }
    const bool warmed = bool(loaded);
    if (!warmed) {
        if (early) early->database.reset();
        loaded = temporary_database(deadline, false);
        const auto copy = copy_source_cache(cache, loaded.get(), deadline);
        cache_status = copy == SourceCacheCopy::missing ? "created" : "rebuilt";
        if (copy != SourceCacheCopy::copied) return false;
    }
    auto* raw = loaded.get();
    try {
        if (!warmed) verify_cache_integrity(raw, schema);
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        require(sqlite3_step(header.get()) == SQLITE_ROW, "source-cache-binding");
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
        while ((rc = sqlite3_step(records.get())) == SQLITE_ROW) {
            require(restored < kRows && (!ranged || restored < order.size()), "source-cache-records");
            const auto expected = ranged ? order[restored] : static_cast<std::int64_t>(restored + 1);
            require(sqlite3_column_int64(records.get(), 0) == expected && sqlite3_step(search_rows.get()) == SQLITE_ROW &&
                    sqlite3_column_int64(search_rows.get(), 0) == expected, "source-cache-records");
            auto row = Json::parse(column_text(records.get(), 1));
            if (file_routing) {
                require(row.is_string() && admitted_sources.contains(row.get_ref<const std::string&>()), "source-cache-records");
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
        require(sqlite3_step(count.get()) == SQLITE_ROW && sqlite3_column_int64(count.get(), 0) ==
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
    } catch (const CliError&) { return false; }
      catch (const Json::exception&) { return false; }
    database = std::move(loaded);
    cache_preloaded = warmed;
    cache_status = "restored";
    return true;
}

bool SourceDiscoveryIndex::Impl::retain_file(IncrementalSources::File* file, const std::string& path) {
    if (!incremental) return false;
    const auto& old = options.incremental_sources->previous;
    const auto prior = old.find(path);
    if (prior == old.end() || !same_source_projection(prior->second, *file)) return false;
    file->bytes = prior->second.bytes;
    file->count = prior->second.count;
    file->indexed = prior->second.indexed;
    file->fallback = prior->second.fallback;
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

void SourceDiscoveryIndex::Impl::build_index(sqlite3* raw, bool update) {
    incremental = update;
    partitions.clear();
    if (partitioned) {
        auto& delta = *options.incremental_sources;
        require(assign_source_ranges(delta, incremental), "source-cache-range-exhausted");
        // Delete obsolete text and postings only in the private working copy.
        execute(raw, "PRAGMA secure_delete=ON; INSERT INTO chunks(chunks,rank) VALUES('secure-delete',1);");
    }
    execute(raw, "BEGIN");
    if (incremental) {
        execute(raw, "DELETE FROM cache_meta WHERE id=0");
        remove_changed_rows(raw, *options.incremental_sources);
    }
    files = sources.size();
    if (file_routing) {
        const auto route_started = SteadyClock::now();
        build_file_routes(raw);
        routing_ms += elapsed_ms_since(route_started);
    } else build_source_chunks(raw);
    if (partitioned) save_source_records(raw, *options.incremental_sources, file_routing, incremental);
    execute(raw, "COMMIT;");
    if (partitioned) {
        row_ids = source_row_order(raw, sources);
        require(row_ids.size() == chunks, "source-cache-records");
        // Finish the optional layout while we can still discard this private
        // copy. Leave headroom for the binding and the final integrity gate.
        execute(raw, "INSERT INTO chunks(chunks) VALUES('optimize'); INSERT INTO chunks(chunks) VALUES('integrity-check');");
        auto pages = prepare(raw, "PRAGMA page_count");
        require(sqlite3_step(pages.get()) == SQLITE_ROW && sqlite3_column_int64(pages.get(), 0) < 61440,
                "source-cache-space");
    }
}

void SourceDiscoveryIndex::Impl::build_source_chunks(sqlite3* raw) {
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    const auto maximum_file_bytes = source_file_budget(options);
    for (const auto& [path, hash] : sources) {
        check_time("source indexing");
        auto* file = partitioned ? &options.incremental_sources->next.at(path) : nullptr;
        if (retain_file(file, path)) {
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
        const auto plan = chunk_source_syntax(content, path);
        require(plan.coverage_complete, "source-discovery-incomplete-source");
        const auto offsets = source_line_offsets(content);
        chunking_ms += elapsed_ms_since(chunk_started);
        SourceFragmentProjection projection(path);
        for (const auto& chunk : plan.chunks) {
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
            require(sqlite3_step(record.get()) == SQLITE_DONE && sqlite3_reset(record.get()) == SQLITE_OK,
                    "source-discovery-sql");
            fallback_chunks += chunk.fallback;
            if (file) file->fallback += chunk.fallback;
            require(sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK,
                    "source-discovery-sql");
            const auto& projected = projection.project(text);
            indexed_text_bytes += projected.size();
            if (file) file->indexed += projected.size();
            require(indexed_text_bytes <= SourceCache::maximum_bytes, "source-discovery-byte-limit");
            bind_text(insert, 2, projected);
            require(sqlite3_step(insert.get()) == SQLITE_DONE, "source-discovery-sql");
            require(sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
            sql_index_ms += elapsed_ms_since(index_started);
        }
    }
}

void SourceDiscoveryIndex::Impl::build_file_routes(sqlite3* raw) {
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    GeneratedInput input(options, options.out_root / kSourceRoutingFile);
    auto source = sources.begin();
    for (std::string line; std::getline(input, line);) {
        check_time("file routing");
        const auto row = Json::parse(line);
        require(source != sources.end() && row.is_array() && row.size() == 3 && row[0] == source->first &&
                row[1] == source->second && row[2].is_string(), "source-discovery-incomplete-source");
        auto* file = partitioned ? &options.incremental_sources->next.at(source->first) : nullptr;
        if (retain_file(file, source->first)) {
            require(file->bytes == line.size() + 1, "source-cache-source-mismatch");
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
            require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                    sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK, "source-discovery-sql");
            bind_text(record, 2, row[0].dump());
            bind_text(insert, 2, words.substr(start, end - start));
            indexed_text_bytes += end - start;
            if (file) file->indexed += end - start;
            require(sqlite3_step(record.get()) == SQLITE_DONE && sqlite3_reset(record.get()) == SQLITE_OK &&
                    sqlite3_step(insert.get()) == SQLITE_DONE && sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
            start = end + 1;
        }
        ++source;
    }
    require(input.eof() && !input.bad() && source == sources.end(), "source-discovery-incomplete-source");
}

namespace {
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
    while ((rc = sqlite3_step(top.get())) == SQLITE_ROW) {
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
    if (rc == SQLITE_INTERRUPT) discovery_timeout("source vocabulary");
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
    while ((rc = sqlite3_step(references.get())) == SQLITE_ROW) {
        const auto target = path_for(sqlite3_column_int64(references.get(), 0));
        if (++visited > 32) { additional.clear(); more_files = true; break; }
        if (!source_implementation_candidate(target) ||
            std::find(selected.begin(), selected.end(), target) != selected.end()) continue;
        // Choosing just the first of several unseen owners would hide
        // the ambiguity in the later declaration check.
        if (!additional.empty() && additional != target) { additional.clear(); more_files = true; break; }
        additional = target;
    }
    if (rc == SQLITE_INTERRUPT) discovery_timeout("source vocabulary");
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
        const SourceOperationQuery* operation, const SourcePreference& preference, FileRefinementWork& work, Json& coverage,
        std::span<const SourcePostings::Term> terms) {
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
    const auto configuration_files = selected.size();
    for (const auto& owner : preference.declarations) {
        if (sources.contains(owner.path) && seen.insert(owner.path).second) selected.push_back(owner.path);
    }
    const auto route_shortlist = preference.prefers_files() ? 2 * kFileWindow : kFileWindow;
    bool more_files = false;
    int rc;
    const auto path_for = [&](sqlite3_int64 id) {
        check_time();
        require(known_row(id), "source-discovery-row-binding");
        require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                sqlite3_step(record.get()) == SQLITE_ROW, "source-discovery-row-binding");
        auto path = Json::parse(column_text(record.get(), 0)).get<std::string>();
        require(sqlite3_reset(record.get()) == SQLITE_OK && sources.contains(path), "source-discovery-row-binding");
        return path;
    };
    // A file can span many vocabulary rows. Count distinct paths, including
    // one beyond the shortlist, before deciding whether coverage is complete.
    const auto admit = [&](sqlite3_int64 id) {
        auto path = path_for(id);
        if (!seen.insert(path).second) return;
        if (selected.size() == route_shortlist) more_files = true;
        else selected.push_back(std::move(path));
    };
    constexpr auto prefix = 4 * kFileWindow + 1;
    const auto hits = resident_prefix(raw, {row_ids, token_counts}, postings, terms, prefix, deadline, kRoutePartitionBytes);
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
        while ((rc = sqlite3_step(search.get())) == SQLITE_ROW) {
            admit(sqlite3_column_int64(search.get(), 0));
            if (more_files) break;
        }
        if (rc == SQLITE_INTERRUPT) discovery_timeout("file routing");
        require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    }
    if (selected.size() > kFileWindow) {
        std::stable_partition(selected.begin(), selected.end(), [&](const auto& path) { return preference.prefers_path(path); });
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
            while ((rc = sqlite3_step(names.get())) == SQLITE_ROW) {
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
            if (rc == SQLITE_INTERRUPT) discovery_timeout("source caller routing");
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
        while ((rc = sqlite3_step(candidates.get())) == SQLITE_ROW) {
            const auto score = sqlite3_column_double(candidates.get(), 1);
            if (!leader.empty() && score > best) break;
            auto path = path_for(sqlite3_column_int64(candidates.get(), 0));
            if (!source_implementation_candidate(path)) continue;
            if (!leader.empty()) { leader.clear(); break; }
            leader = std::move(path);
            best = score;
        }
        if (rc == SQLITE_INTERRUPT) discovery_timeout("source operation routing");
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
    const bool read_descriptions = preference.passages && preference.passages->concepts().active() &&
        (std::any_of(selected.begin(), selected.begin() + pivot, description_path) ||
         (preference.graph && !preference.passages->caller_expression().empty()));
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
    for (std::size_t route = 0; route < selected.size(); ++route) {
        const auto& path = selected[route];
        check_time();
        const auto size = std::lower_bound(routed_sizes.begin(), routed_sizes.end(), path,
            [](const RouteSize& entry, const std::string& name) { return *entry.path < name; });
        require(size != routed_sizes.end() && *size->path == path, "source-discovery-row-binding");
        const auto bytes = size->bytes;
        if (bytes > kSourceBytes - work.bytes) { work_limited = true; break; }
        const auto before = source_file_metadata(options.root / path, "read-source-metadata");
        auto content = routed_files.read(path, sources.at(path), source_file_budget(options));
        const auto [observation, inserted] = work.observed.emplace(path, before);
        if ((!inserted && observation->second != before) ||
            source_file_metadata(options.root / path, "verify-source-metadata") != before)
            throw_source_changed_during_verification("verify-source-metadata");
        require(content.size() == bytes, "source-cache-source-mismatch");
        work.bytes += bytes;
        const auto pieces = route_partitions->partition(*size->path, content);
        if (pieces.size() > kRows - work.chunks) { work_limited = true; break; }
        work.chunks += pieces.size();
        const auto offsets = source_line_offsets(content);
        for (const auto& owner : preference.declarations)
            if (owner.path == path) append_declaration(declarations, owner, content, offsets,
                                                       sources.at(path), preference.anchors);
        if (!pieces.empty()) parts.push_back({static_cast<sqlite3_int64>(ranges.size() + 1), &path});
        SourceFragmentProjection projection(path);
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
            require(sqlite3_step(fragment.get()) == SQLITE_DONE && sqlite3_reset(fragment.get()) == SQLITE_OK,
                    "source-discovery-sql");
        }
        ++verified_files;
        if (!read_descriptions || verified_files != pivot) continue;
        refine_reference_route(raw, fragment_expression, preference, ranges, sources,
                               path_for, descriptions, selected, more_files);
    }
    coverage = {{"policy", "file-vocabulary-then-verified-fragments-v1"}, {"file_window", kFileWindow},
                {"verified_files", verified_files}, {"more_matching_files", more_files},
                {"query_work_limited", work_limited}, {"matching_files_complete", !more_files && !work_limited}};
    const auto match = configuration_files ? fragment_expression + " OR \"workspace\" OR \"package\" OR \"build\"" : fragment_expression;
    if (configuration_files) coverage["workspace_configuration_files"] = std::min(verified_files, configuration_files);
    auto ranked = rank_source_fragments(raw, "route_fragments", match, distinct_paths_first, [&](auto id) {
        require(id > 0 && static_cast<std::size_t>(id) <= ranges.size(), "source-discovery-row-binding");
        const auto& range = ranges[static_cast<std::size_t>(id - 1)];
        return range.locator(sources.at(*range.path));
    }, configuration_files != 0, operation, preference, std::move(declarations), parts, std::move(descriptions));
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
    require(sqlite3_step(insert.get()) == SQLITE_DONE && sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
    execute(database.get(), "COMMIT;");
    if (!partitioned) execute(database.get(), "INSERT INTO chunks(chunks) VALUES('optimize');");
    execute(database.get(), "INSERT INTO chunks(chunks) VALUES('integrity-check');");
    check_time("cache serialization");
    auto* delta = partitioned ? options.incremental_sources.get() : nullptr;
    auto seal = save_source_cache(database.get(), cache, deadline, delta ? &delta->digest : nullptr);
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
            routed_sizes.push_back({&pos->first, bytes});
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
        if (partitioned && delta->seed && delta->seed->routed == file_routing &&
            assign_source_ranges(*delta, true)) {
            auto seed = std::move(delta->seed);
            configure(seed->db.get(), deadline);
            require(database_schema(seed->db.get()) == database_schema(raw), "source-cache-schema");
            execute(seed->db.get(), "PRAGMA max_page_count=65536");
            build_index(seed->db.get(), true);
            database = std::move(seed->db);
        } else {
            build_index(raw, false);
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
        build_index(fresh_database(), false);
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
        transfer_verify_ms = elapsed_ms_since(started);
        const auto binding_started = SteadyClock::now();
        require_snapshot_binding(options, published);
        transfer_snapshot_ms = elapsed_ms_since(binding_started);
        check_profile();
    }, [&] {
        options.generation_admission->verify_content(options);
    });
}

void SourceDiscoveryIndex::Impl::persist_published_cache(const RuntimeOptions& destination,
                                                          const fs::path& cache_directory,
                                                          PublicationObservation* closing_read) {
    persist_checked_cache(destination, cache_directory, [&] {
        const auto& candidate = *options.generation_admission;
        const auto& published = *destination.generation_admission;
        if (!closing_read) {
            validate_current();
            require(published.assess(destination).snapshot_id == snapshot_id,
                    "source-discovery-snapshot-changed");
        }
        const auto verification_started = SteadyClock::now();
        try {
            if (closing_read) {
                // The destination was bound to this candidate under both
                // publication locks. The joint check opens with both bindings,
                // a complete shared inventory and both output trees.
                check_profile();
                require(candidate.snapshot_ == snapshot_id && published.snapshot_ == snapshot_id,
                        "source-discovery-snapshot-changed");
            }
            candidate.verify_content_together(options, published, destination, nullptr, &transfer_checks);
            if (closing_read) check_profile();
        } catch (...) {
            if (closing_read) invalidated = true;
            throw;
        }
        transfer_verify_ms = elapsed_ms_since(verification_started);
        const auto snapshot_started = SteadyClock::now();
        if (closing_read) {
            // Both checks independently hash both copies. This manifest
            // comes from the bounded load that bound the destination.
            require_snapshot_binding(destination, closing_read->snapshot);
        } else {
            RetrievalSession session(destination, RetrievalSessionOpenMode::verified_snapshot);
            require(session.freshness().snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
            require(source_bindings(destination.profile, session.manifest()) == sources,
                    "source-discovery-binding-mismatch");
        }
        transfer_snapshot_ms = elapsed_ms_since(snapshot_started);
    }, [&] {
        options.generation_admission->verify_content_together(options, *destination.generation_admission, destination,
            closing_read ? &closing_read->sources : nullptr, &transfer_checks);
    });
}

void SourceDiscoveryIndex::Impl::persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
        const std::function<void()>& verify_before, const std::function<void()>& verify_after) {
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    require(!persisted_cache, "source-cache-already-persisted");
    require(options.generation_admission && destination.generation_admission &&
            options.root == destination.root && options.root.is_absolute() &&
            options.root.lexically_normal() == options.root && options.out_root.is_absolute() &&
            options.out_root.lexically_normal() == options.out_root && destination.out_root.is_absolute() &&
            destination.out_root.lexically_normal() == destination.out_root &&
            matches_profile(destination.profile),
            "source-discovery-binding-mismatch");
    deadline = SteadyClock::now() + std::chrono::seconds(30);
    transfer_ms = transfer_verify_ms = transfer_snapshot_ms = 0;
    transfer_checks = {};
    const auto transfer_started = SteadyClock::now();
    // A failed bootstrap check concerns this index itself. A refusal of a
    // different destination before writing need not retire the candidate.
    bool invalidate_on_failure = &destination == &options;
    try {
        verify_before();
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
        transfer_verify_ms += elapsed_ms_since(verification_started);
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
            {"cache_preloaded", cache_preloaded},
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
            {"transfer_inputs_ms", transfer_checks.inputs_ms}, {"transfer_walks", transfer_checks.membership_walks},
            {"transfer_verify_ms", transfer_verify_ms}, {"transfer_snapshot_ms", transfer_snapshot_ms}};
}

Json SourceDiscoveryIndex::Impl::query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
                                       std::optional<SourceContextScope> scope, bool at_snapshot) {
    const bool materialize = scope.has_value();
    validate_queries(queries);
    require(!materialize || queries.size() == 1, "source-context-query-limit");
    require(binding.root == options.root && binding.out_root == options.out_root &&
            matches_profile(binding.profile) &&
            (at_snapshot ? options.generated_snapshot && binding.generated_snapshot == options.generated_snapshot
                         : !binding.generated_snapshot || binding.generated_snapshot == options.generated_snapshot),
            "source-discovery-binding-mismatch");
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    const auto started = SteadyClock::now();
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
                    query, *scope, &current_graph(), QuestionIntent::lookup, nullptr, &*request);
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
        plan.emplace(raw, query, prepare_source_query(raw, query), terminology, current_graph,
                     scope != SourceContextScope::selected, has_jsx);
        auto& [terms, distinct_paths_first, incoming, workspace_configuration, operation, focus, intent] = plan->input;
        auto& preference = plan->preference;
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
        bool eligible = first.size() <= lookup.size();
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
            if (identifiers.size() > 1) {
                preference.passages = nullptr;
                eligible = false;
                for (const auto& identifier : identifiers) fragment_expression += " OR \"" + identifier + "\"";
            }
        }
        BoundSourceReader candidates(options.root);
        Json file_coverage;
        Json ranked = Json::array();
        if (!expression.empty() && token_counts.empty()) {
            set_search_cache(raw, chunks, file_routing ? kRoutePartitionBytes : 0);
            token_counts.resize(chunks);
        }
        if (file_routing && !expression.empty()) {
            ranked = refine_file_routes(raw, expression, fragment_expression, distinct_paths_first,
                workspace_configuration, operation ? &*operation : nullptr, preference, work, file_coverage,
                std::span(lookup).first(eligible ? lookup_size : 0));
        } else if (!expression.empty()) {
            for (const auto& owner : preference.declarations) {
                if (!sources.contains(owner.path)) continue;
                auto content = candidates.read(owner.path, sources.at(owner.path), source_file_budget(options));
                append_declaration(ranked, owner, content, source_line_offsets(content),
                                   sources.at(owner.path), preference.anchors);
            }
            ranked = rank_source_fragments(raw, "chunks", fragment_expression, distinct_paths_first, [&](auto id) {
                require(known_row(id), "source-discovery-row-binding");
                require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK && sqlite3_step(record.get()) == SQLITE_ROW,
                        "source-discovery-row-binding");
                auto candidate = Json::parse(column_text(record.get(), 0));
                require(sqlite3_reset(record.get()) == SQLITE_OK, "source-discovery-sql");
                return candidate;
            }, false, operation ? &*operation : nullptr, preference, std::move(ranked), partitions, {},
               {row_ids, token_counts}, eligible ? &postings : nullptr, std::span(lookup).first(lookup_size), deadline);
        }
        if (scope != SourceContextScope::selected)
            refine_call_examples(*plan, current_graph, query, candidates, source_file_budget(options), ranked);
        // Refine the leading file during its existing bound read, before
        // rank numbers, relation selection or the delivery budget are fixed.
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            const auto& path = ranked[i].at("path").get_ref<const std::string&>();
            MemberQuestion member;
            if (i == 0 && ranked[i].at("range_origin") != "call-site-window" &&
                scope != SourceContextScope::selected && !operation && !workspace_configuration &&
                preference.declarations.empty() && !preference.prefers_files())
                member = MemberQuestion::parse(query, path, intent);
            const bool style = i == 0 && scope != SourceContextScope::selected &&
                preference.focus == SourceFocus::styles && path.ends_with(".css");
            if (style || !member.owner.empty() || (!file_routing && (at_snapshot || cache_status == "restored"))) {
                auto content = candidates.read(path, ranked[i].at("source_content_hash"), source_file_budget(options));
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
                                         plan->input.incoming_terms, queries.front(), *scope, graph.get(),
                                         plan->context_intent, &plan->preference);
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
    PublicationObservation observed;
    observed.snapshot = load_refresh_snapshot(destination.out_root, limits.maximum_payload_bytes, limits.maximum_file_bytes);
    require(observed.snapshot.snapshot_id == expected_snapshot, "source-discovery-snapshot-changed");
    destination.generation_admission = candidate.generation_admission->bind_published_copy(
        candidate, destination, observed.snapshot);
    impl_->persist_published_cache(destination, cache_directory, &observed);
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
