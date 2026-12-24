#include "source_postings.h"
#include "context_internal.h"
#include "source_routing.h"

#include <algorithm>
#include <limits>
#include <new>

namespace shin::context {
namespace {
void check(int rc) {
    if (rc == SQLITE_INTERRUPT)
        throw CliError("source-discovery-timeout", "source-discovery", "Source posting lookup exceeded its deadline.",
                       1, false, "Check system load and retry the query.");
    if (rc != SQLITE_OK)
        throw CliError("source-discovery-sql", "source-discovery", "Could not read source postings.",
                       1, false, "Retry the source query.");
}
}

std::optional<SourcePostings::Window> SourcePostings::first_page(
    sqlite3* db, SourceTokenCounts counts, std::span<const Term> terms, std::size_t limit, Deadline deadline) {
    static_assert(kSourceIndexRows == 65536);
    if (terms.empty() || terms.size() > max_terms || !limit || limit > 160 ||
        counts.lengths.empty() || counts.lengths.size() > kSourceIndexRows ||
        (!counts.ids.empty() && counts.ids.size() != counts.lengths.size())) return {};
    // One posting per term and row is the worst case. Decide before the
    // first SQL step, so a dense expression never pays for two searches.
    const auto rows = counts.lengths.size();
    if (terms.size() > capacity / rows) return {};
    for (auto [stem, spelling] : terms) {
        if (stem.empty() || stem.size() > max_key || spelling.empty() || spelling.size() > max_key ||
            !std::all_of(spelling.begin(), spelling.end(), [](unsigned char c) { return is_ascii_alnum(c); }))
            return {};
    }
    if (std::chrono::steady_clock::now() >= deadline) check(SQLITE_INTERRUPT);
    if (data && (owner != db || counts.lengths.data() != binding.lengths.data() ||
                 counts.lengths.size() != binding.lengths.size() || counts.ids.data() != binding.ids.data() ||
                 counts.ids.size() != binding.ids.size()))
        check(SQLITE_MISMATCH);
    if (!data) {
        std::unique_ptr<Entry[]> slots(new (std::nothrow) Entry[max_entries]);
        if (!slots) return {};
        data.reset(new (std::nothrow) Posting[std::min(capacity, rows * max_entries)]);
        if (!data) return {};
        dictionary = std::move(slots);
        owner = db;
        binding = counts;
    }
    Lists lists{};
    std::size_t missing = 0;
    for (std::size_t i = 0; i < terms.size(); ++i) {
        const auto* end = dictionary.get() + entries;
        const auto* entry = std::find_if(dictionary.get(), dictionary.get() + entries, [&](const Entry& e) {
            return std::string_view(e.stem.data(), e.length) == terms[i].stem;
        });
        if (entry == end) ++missing;
        else lists[i] = {data.get() + entry->first, entry->count};
    }
    // Reset only between queries. No span into recycled storage survives.
    if (entries + missing > max_entries || used + missing * rows > capacity) {
        used = entries = 0;
        lists = {};
    }
    if (!missing) return score(counts, lists, terms.size(), limit, deadline);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(nullptr, sqlite3_finalize);
    sqlite3_stmt* raw = nullptr;
    const int opened = sqlite3_prepare_v2(db, "SELECT shin_posting(chunks,?2) FROM chunks "
        "WHERE chunks MATCH ?1 ORDER BY rowid", -1, &raw, nullptr);
    statement.reset(raw);
    check(opened);
    counts.average = average;
    bind_source_token_counts(raw, 2, counts);
    for (std::size_t i = 0; i < terms.size(); ++i) {
        if (!lists[i].empty()) continue;
        const auto [stem, spelling] = terms[i];
        const std::string phrase = "\"" + std::string(spelling) + "\"";
        check(sqlite3_bind_text(raw, 1, phrase.c_str(), -1, SQLITE_TRANSIENT));
        std::size_t next = used;
        int rc;
        while ((rc = sqlite3_step(raw)) == SQLITE_ROW) {
            const auto value = sqlite3_column_int64(raw, 0);
            const auto row = static_cast<std::uint64_t>(value) >> 32;
            const auto frequency = static_cast<std::uint32_t>(value);
            if (row >= rows || !frequency || (next != used && row <= data[next - 1].row)) check(SQLITE_CORRUPT);
            if (!counts.lengths[row] || frequency > std::numeric_limits<std::uint16_t>::max()) return {};
            data[next++] = {static_cast<std::uint16_t>(row), static_cast<std::uint16_t>(frequency)};
        }
        if (rc != SQLITE_DONE) check(rc);
        check(sqlite3_reset(raw));
        // Publish only complete, nonempty lists. A missing spelling is
        // a query input and must never become part of the dictionary.
        if (next == used) continue;
        average = counts.average;
        auto& entry = dictionary[entries++];
        std::copy(stem.begin(), stem.end(), entry.stem.begin());
        entry.length = stem.size();
        entry.first = used;
        entry.count = next - used;
        lists[i] = {data.get() + used, entry.count};
        used = next;
    }
    return score(counts, lists, terms.size(), limit, deadline);
}

SourcePostings::Window SourcePostings::score(SourceTokenCounts counts, Lists& lists, std::size_t width,
                                             std::size_t limit, Deadline deadline) const {
    std::array<double, max_terms> weights{};
    for (std::size_t i = 0; i < width; ++i)
        weights[i] = source_inverse_frequency(counts.lengths.size(), lists[i].size());
    // Score a fixed block at a time, in FTS phrase order. Never allocate a
    // vocabulary-sized or corpus-by-query matrix for a broad description.
    constexpr std::size_t block = 128;
    Window best;
    best.reserve(limit);
    std::array<double, max_terms> frequencies;
    for (;;) {
        if (std::chrono::steady_clock::now() >= deadline) check(SQLITE_INTERRUPT);
        auto begin = counts.lengths.size();
        for (const auto list : lists)
            if (!list.empty()) begin = std::min<std::size_t>(begin, list.front().row);
        if (begin == counts.lengths.size()) break;
        std::array<std::array<std::uint16_t, max_terms>, block> matrix{};
        std::array<bool, block> present{};
        for (std::size_t i = 0; i < width; ++i) {
            auto& list = lists[i];
            while (!list.empty() && list.front().row < begin + block) {
                const auto offset = list.front().row - begin;
                present[offset] = true;
                matrix[offset][i] = list.front().frequency;
                list = list.subspan(1);
            }
        }
        for (std::size_t j = 0; j < block; ++j) {
            if (!present[j]) continue;
            const auto row = begin + j;
            for (std::size_t i = 0; i < width; ++i) frequencies[i] = matrix[j][i];
            const double score = source_bm25(weights.data(), frequencies.data(), static_cast<int>(width),
                                            counts.lengths[row], average);
            const Hit hit{score, counts.ids.empty() ? static_cast<sqlite3_int64>(row + 1) : counts.ids[row]};
            if (best.size() == limit) {
                if (hit >= best.front()) continue;
                std::pop_heap(best.begin(), best.end());
                best.pop_back();
            }
            best.push_back(hit);
            std::push_heap(best.begin(), best.end());
        }
    }
    std::sort_heap(best.begin(), best.end());
    return best;
}
}
