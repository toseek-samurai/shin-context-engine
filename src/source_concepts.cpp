#include "source_concepts.h"
#include "source_postings.h"
#include "context_internal.h"
#include "source_routing.h"
#include "source_query_terms.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <queue>
#include <tuple>

namespace shin::context {
namespace {
constexpr unsigned char direct = 0x80;
constexpr int max_phrases = SourceConcepts::max_phrases;

std::uint32_t initial_bit(std::string_view stem) {
    return 1U << (stem.empty() ? 0 : (static_cast<unsigned char>(stem.front()) & 31U));
}

void checked(bool ok) {
    if (!ok) throw CliError("source-discovery-sql", "source-discovery", "Could not rank the source vocabulary.",
                            1, false, "Retry the source query.");
}

constexpr char counts_type[] = "shin.chunk-token-counts";

// Only immutable row lengths survive the MATCH cursor. The two score
// arrays and document frequencies belong to this expression alone.
int score_terms(const Fts5ExtensionApi* api, Fts5Context* fts, int count, double*& terms) noexcept {
    terms = static_cast<double*>(api->xGetAuxdata(fts, 0));
    if (terms) return SQLITE_OK;
    sqlite3_int64 rows = 0, tokens = 0;
    int rc = api->xRowCount(fts, &rows);
    if (rc == SQLITE_OK) rc = api->xColumnTotalSize(fts, -1, &tokens);
    if (rc != SQLITE_OK) return rc;
    if (rows <= 0 || tokens <= 0) return SQLITE_CORRUPT;
    terms = static_cast<double*>(sqlite3_malloc64((2ULL * count + 1) * sizeof(double)));
    if (!terms) return SQLITE_NOMEM;
    terms[0] = static_cast<double>(tokens) / static_cast<double>(rows);
    for (int i = 0; i < count; ++i) {
        sqlite3_int64 hits = 0;
        rc = api->xQueryPhrase(fts, i, &hits, [](const Fts5ExtensionApi*, Fts5Context*, void* data) {
            ++*static_cast<sqlite3_int64*>(data);
            return SQLITE_OK;
        });
        if (rc != SQLITE_OK) { sqlite3_free(terms); return rc; }
        terms[i + 1] = source_inverse_frequency(rows, hits);
    }
    return api->xSetAuxdata(fts, terms, sqlite3_free);
}

int chunk_length(const Fts5ExtensionApi* api, Fts5Context* fts, SourceTokenCounts& cache,
                 std::size_t& ordinal, int& length) noexcept {
    const auto id = api->xRowid(fts);
    if (id <= 0) return SQLITE_CORRUPT;
    auto index = static_cast<std::uint64_t>(id - 1);
    if (!cache.ids.empty()) {
        const auto at = std::lower_bound(cache.ids.begin(), cache.ids.end(), id);
        if (at == cache.ids.end() || *at != id) return SQLITE_CORRUPT;
        index = static_cast<std::size_t>(at - cache.ids.begin());
    }
    if (index >= cache.lengths.size()) return SQLITE_CORRUPT;
    auto& stored = cache.lengths[index];
    length = stored;
    if (!length) {
        const int rc = api->xColumnSize(fts, -1, &length);
        if (rc != SQLITE_OK) return rc;
        if (length <= 0) return SQLITE_CORRUPT;
        if (length <= std::numeric_limits<std::uint16_t>::max()) stored = static_cast<std::uint16_t>(length);
    }
    ordinal = static_cast<std::size_t>(index);
    return SQLITE_OK;
}

int phrase_frequency(const Fts5ExtensionApi* api, Fts5Context* fts, int phrase, int& hits) noexcept {
    Fts5PhraseIter positions{};
    int column, offset;
    const int rc = api->xPhraseFirst(fts, phrase, &positions, &column, &offset);
    if (rc != SQLITE_OK) return rc;
    hits = 0;
    while (column >= 0) {
        if (column != 0) return SQLITE_CORRUPT;
        ++hits;
        api->xPhraseNext(fts, &positions, &column, &offset);
    }
    return SQLITE_OK;
}

// Both SQL functions use positions from the same single indexed column.
// A posting carries a checked dense ordinal and its full term frequency.
template<bool posting>
void chunk_value(const Fts5ExtensionApi* api, Fts5Context* fts, sqlite3_context* result,
                 int argc, sqlite3_value** args) noexcept {
    auto* cache = argc == 1 ? static_cast<SourceTokenCounts*>(sqlite3_value_pointer(args[0], counts_type)) : nullptr;
    const int n = api->xPhraseCount(fts);
    if (!cache || n <= 0 || (posting && n != 1)) return sqlite3_result_error_code(result, SQLITE_MISMATCH);
    std::size_t ordinal;
    int length;
    int rc = chunk_length(api, fts, *cache, ordinal, length);
    if (rc != SQLITE_OK) return sqlite3_result_error_code(result, rc);
    if constexpr (posting) {
        if (!cache->average) {
            sqlite3_int64 rows = 0, tokens = 0;
            rc = api->xRowCount(fts, &rows);
            if (rc == SQLITE_OK) rc = api->xColumnTotalSize(fts, -1, &tokens);
            if (rc != SQLITE_OK) return sqlite3_result_error_code(result, rc);
            if (rows != static_cast<sqlite3_int64>(cache->lengths.size()) || tokens <= 0)
                return sqlite3_result_error_code(result, SQLITE_CORRUPT);
            cache->average = static_cast<double>(tokens) / static_cast<double>(rows);
        }
        int hits;
        rc = phrase_frequency(api, fts, 0, hits);
        if (rc != SQLITE_OK) return sqlite3_result_error_code(result, rc);
        if (hits <= 0 || ordinal >= kSourceIndexRows) return sqlite3_result_error_code(result, SQLITE_CORRUPT);
        return sqlite3_result_int64(result, (static_cast<sqlite3_int64>(ordinal) << 32) | hits);
    }
    double* terms = nullptr;
    rc = score_terms(api, fts, n, terms);
    if (rc != SQLITE_OK) return sqlite3_result_error_code(result, rc);
    auto* frequencies = terms + 1 + n;
    for (int i = 0; i < n; ++i) {
        int hits;
        rc = phrase_frequency(api, fts, i, hits);
        if (rc != SQLITE_OK) return sqlite3_result_error_code(result, rc);
        frequencies[i] = hits;
    }
    sqlite3_result_double(result, source_bm25(terms + 1, frequencies, n, length, terms[0]));
}

// FTS supplies one posting list for each quoted alternative in the query.
// Only presence matters. Do not fetch, tokenize or copy whole source rows
// while ranking potentially thousands of matches.
void coverage(const Fts5ExtensionApi* api, Fts5Context* fts, sqlite3_context* result,
              int argc, sqlite3_value** args) noexcept {
    const int count = api->xPhraseCount(fts);
    if (argc != 1 || count <= 0 || count > max_phrases || sqlite3_value_bytes(args[0]) != count) {
        sqlite3_result_error_code(result, SQLITE_MISMATCH);
        return;
    }
    const auto* groups = static_cast<const unsigned char*>(sqlite3_value_blob(args[0]));
    if (!groups) { sqlite3_result_error_nomem(result); return; }
    SourceConcepts::Support support;
    for (int i = 0; i < count; ++i) {
        Fts5PhraseIter it{};
        int column = -1;
        const auto rc = api->xPhraseFirstColumn(fts, i, &it, &column);
        if (rc != SQLITE_OK) { sqlite3_result_error_code(result, rc); return; }
        if (column == 0) support.include(groups[i]);
    }
    sqlite3_result_int64(result, (sqlite3_int64{support.exact} << 32) | support.groups);
}

// Count distinct pairings between two query fields in the index's own
// token order. Do not materialize the text or let repetitions multiply a
// vote. The ranking is provisional until the original source is checked.
void pair_count(const Fts5ExtensionApi* api, Fts5Context* fts, sqlite3_context* result,
                int argc, sqlite3_value** args) noexcept {
    const int phrases = api->xPhraseCount(fts);
    if (argc != 1 || phrases <= 0 || phrases > max_phrases || sqlite3_value_bytes(args[0]) != phrases) {
        sqlite3_result_error_code(result, SQLITE_MISMATCH);
        return;
    }
    const auto* labels = static_cast<const unsigned char*>(sqlite3_value_blob(args[0]));
    if (!labels) { sqlite3_result_error_nomem(result); return; }
    int count = 0;
    const auto rc = api->xInstCount(fts, &count);
    if (rc != SQLITE_OK) { sqlite3_result_error_code(result, rc); return; }
    std::array<unsigned, SourceConcepts::max_groups> edges{};
    int last = -2, previous = 0;
    int pairs = 0;
    for (int i = 0; i < std::min(128, count); ++i) {
        int phrase, column, at;
        const auto read = api->xInst(fts, i, &phrase, &column, &at);
        if (read != SQLITE_OK) { sqlite3_result_error_code(result, read); return; }
        if (column || phrase < 0 || phrase >= phrases) continue;
        const int label = labels[phrase];
        if (at > 0 && at - 1 == last && ((label ^ previous) & SourceConcepts::subject_flag)) {
            const auto a = static_cast<unsigned>(std::min(label, previous));
            const auto b = static_cast<unsigned>(std::max(label, previous) ^ SourceConcepts::subject_flag);
            if (a < edges.size() && b < edges.size() && !(edges[a] & (1U << b))) {
                ++pairs;
                edges[a] |= 1U << b;
            }
        }
        last = at;
        previous = label;
    }
    sqlite3_result_int(result, pairs);
}
}

double source_inverse_frequency(sqlite3_int64 rows, sqlite3_int64 hits) noexcept {
    const double weight = std::log((rows - hits + 0.5) / (hits + 0.5));
    return weight <= 0.0 ? 1e-6 : weight;
}

double source_bm25(const double* weights, const double* frequencies, int n,
                   int length, double average) noexcept {
    constexpr double k1 = 1.2, b = 0.75;
    double score = 0;
    for (int i = 0; i < n; ++i) {
        score += weights[i] * ((frequencies[i] * (k1 + 1)) /
            (frequencies[i] + k1 * (1 - b + b * length / average)));
    }
    return -score;
}

fts5_api* source_fts_api(sqlite3* db) {
    sqlite3_stmt* raw = nullptr;
    const auto rc = sqlite3_prepare_v2(db, "SELECT fts5(?)", -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    fts5_api* api = nullptr;
    checked(rc == SQLITE_OK && sqlite3_bind_pointer(raw, 1, &api, "fts5_api_ptr", nullptr) == SQLITE_OK &&
            sqlite3_step(raw) == SQLITE_ROW && api && api->iVersion >= 3);
    return api;
}

void register_source_concepts(sqlite3* db) {
    auto* api = source_fts_api(db);
    checked(api->xCreateFunction(api, "shin_chunk_score", nullptr, chunk_value<false>, nullptr) == SQLITE_OK);
    checked(api->xCreateFunction(api, "shin_posting", nullptr, chunk_value<true>, nullptr) == SQLITE_OK);
    checked(api->xCreateFunction(api, "shin_coverage", nullptr, coverage, nullptr) == SQLITE_OK);
    checked(api->xCreateFunction(api, "shin_pairs", nullptr, pair_count, nullptr) == SQLITE_OK);
}

void bind_source_token_counts(sqlite3_stmt* statement, int parameter, SourceTokenCounts& counts) {
    checked(sqlite3_bind_pointer(statement, parameter, &counts, counts_type, nullptr) == SQLITE_OK);
}

void SourceConcepts::Support::include(unsigned char label) {
    const auto bit = std::uint32_t{1} << (label & 31U);
    groups |= bit;
    if (label & direct) exact |= bit;
}

bool SourceConcepts::Support::anchored() const {
    return exact && std::popcount(groups) >= 2;
}

int SourceConcepts::Ranking::score(Support support) const {
    int total = 0;
    for (auto bits = support.groups; bits; bits &= bits - 1) {
        const auto index = std::countr_zero(bits);
        total += weights[index] * ((support.exact >> index) & 1 ? 4 : 3);
    }
    return total;
}

void SourceConcepts::prepare(const std::vector<Word>& words, const Families& vocabulary) {
    // Very long descriptions and non-English tokens retain the original
    // lexical plan. Never truncate a question to make a second plan fit.
    if (words.size() < 3 || words.size() > max_groups) return;
    std::map<std::string, std::string> spellings;
    std::size_t groups = 0;
    const auto add_label = [&](const std::string& stem, unsigned char group) {
        initials_by_length[stem.size() % initials_by_length.size()] |= initial_bit(stem);
        labels.emplace(stem, group);
    };
    for (const auto& word : words) {
        if (word.spelling.size() > 48 || word.spelling.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != word.spelling.npos) return;
        if (!labels.contains(word.stem)) {
            const auto family = vocabulary.find(word.stem);
            const auto group = static_cast<unsigned char>(groups++);
            if (family != vocabulary.end()) for (const auto& alias : family->second) {
                add_label(alias.stem, group);
                spellings.emplace(alias.stem, alias.spelling);
            }
            add_label(word.stem, group);
        }
        labels.at(word.stem) |= direct;
        spellings[word.stem] = word.spelling;
    }
    if (groups < 3 || labels.size() > max_phrases) return;
    group_count = groups;
    for (const auto& [stem, label] : labels) {
        if (!expression.empty()) expression += " OR ";
        expression += '"' + spellings.at(stem) + '"';
        phrases.push_back(label);
    }
}

void SourceConcepts::count(std::string_view stem, Support& support) const {
    if (!(initials_by_length[stem.size() % initials_by_length.size()] & initial_bit(stem))) return;
    if (const auto found = labels.find(stem); found != labels.end()) support.include(found->second);
}

SourceConcepts::Ranking SourceConcepts::shortlist(sqlite3* db, const std::string& table, std::size_t limit,
                                                  std::span<const File> files) const {
    if (!active() || !limit) return {};
    const auto sql = "SELECT rowid,shin_coverage(" + table + ",?1) FROM " + table +
                     " WHERE " + table + " MATCH ?2 ORDER BY rowid";
    sqlite3_stmt* raw = nullptr;
    const auto rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    checked(rc == SQLITE_OK && sqlite3_bind_blob(raw, 1, phrases.data(), static_cast<int>(phrases.size()), SQLITE_STATIC) == SQLITE_OK &&
            sqlite3_bind_text(raw, 2, expression.c_str(), -1, SQLITE_STATIC) == SQLITE_OK);
    // Compute inverse frequency for the union of a family's postings. A
    // frequent alias must not inherit the weight of a rare query spelling.
    struct Row { sqlite3_int64 id; Support support; };
    std::vector<Row> matches;
    std::array<std::size_t, max_groups> counts{};
    for (;;) {
        const auto step = sqlite3_step(raw);
        if (step == SQLITE_DONE) break;
        if (step == SQLITE_INTERRUPT)
            throw CliError("source-discovery-timeout", "source-discovery", "Term selection exceeded the source search time limit.",
                           1, false, "Check system load and retry the query.");
        checked(step == SQLITE_ROW && matches.size() < kSourceIndexRows);
        const auto bits = sqlite3_column_int64(raw, 1);
        Support support{static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32)};
        for (auto mask = support.groups; mask; mask &= mask - 1) ++counts[std::countr_zero(mask)];
        matches.push_back({sqlite3_column_int64(raw, 0), support});
    }
    Ranking ranking;
    // Smooth rarity so one unusual word cannot monopolize a long query.
    for (std::size_t i = 0; i < max_groups; ++i)
        ranking.weights[i] = 100 + static_cast<int>(25 * std::log((matches.size() + 1.) / (counts[i] + 1.)));
    // File routing already has one vocabulary per file. In a partitioned
    // source index use neighboring postings for recall only, without reading
    // any extra source bytes or joining unrelated files.
    using Entry = std::tuple<int, sqlite3_int64, int>;
    std::priority_queue<Entry> best;
    // Routed rows do not carry file roles. Rank their metadata before
    // spending a description slot on a real test or guide. The text
    // inspection limit stays the same in both layouts.
    const auto description_locators = files.empty() ? limit : max_descriptions;
    std::priority_queue<std::pair<int, sqlite3_int64>> prose;
    const std::string* last_path = nullptr;
    bool skip = false;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const auto& [id, evidence] = matches[i];
        if (!evidence.anchored()) continue;
        auto region = evidence;
        const auto consider_description = [&] {
            if (std::popcount(evidence.exact) < 2 || std::popcount(evidence.groups) < 3) return;
            prose.emplace(-ranking.score(evidence), id);
            if (prose.size() > description_locators) prose.pop();
        };
        if (files.empty()) {
            // File vocabulary rows are locators. The caller checks the path
            // role before spending a verification slot on a description.
            consider_description();
        } else {
            while (files.size() > 1 && files[1].first <= id) files = files.subspan(1);
            const auto& file = files.front();
            checked(id >= file.first);
            if (file.path != last_path) {
                skip = !source_implementation_candidate(*file.path);
                last_path = file.path;
            }
            if (skip) {
                // Reuse the same posting lists. A test title or guide covering
                // independent concepts can outrank repeated single-term prose.
                consider_description();
                continue;
            }
            constexpr std::size_t radius = 2;
            for (auto n = i > radius ? i - radius : 0; n < matches.size() && n <= i + radius; ++n) {
                const auto& neighbor = matches[n];
                if (neighbor.id < file.first || (files.size() > 1 && neighbor.id >= files[1].first) ||
                    std::abs(neighbor.id - id) > static_cast<sqlite3_int64>(radius)) continue;
                region.groups |= neighbor.support.groups;
                region.exact |= neighbor.support.exact;
            }
        }
        const auto nearby = ranking.score(region);
        const Entry next{-ranking.score(evidence) - nearby, id, nearby};
        if (best.size() == limit) {
            if (next >= best.top()) continue;
            best.pop();
        }
        best.push(next);
    }
    while (!best.empty()) {
        const auto& [score, id, nearby] = best.top();
        ranking.rows.push_back({id, nearby});
        best.pop();
    }
    while (!prose.empty()) {
        ranking.descriptions.push_back(prose.top().second);
        prose.pop();
    }
    std::reverse(ranking.descriptions.begin(), ranking.descriptions.end());
    std::reverse(ranking.rows.begin(), ranking.rows.end());
    return ranking;
}
}
