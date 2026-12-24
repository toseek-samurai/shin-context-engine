#pragma once

#include "source_concepts.h"

#include <chrono>
#include <memory>
#include <optional>
#include <utility>

namespace shin::context {

// One owner per immutable chunk table. Only positive index terms and
// (dense ordinal, frequency) pairs are retained. No source text or queries.
class SourcePostings {
public:
    static constexpr std::size_t budget = 1024 * 1024;
    static constexpr std::size_t max_terms = 16;
    struct Term { std::string_view stem, spelling; };
    using Hit = std::pair<double, sqlite3_int64>;
    using Window = std::vector<Hit>;
    using Deadline = std::chrono::steady_clock::time_point;

    // A disengaged result asks the caller to execute the original FTS query.
    // An engaged empty window proves no matches for this expression.
    std::optional<Window> first_page(sqlite3* db, SourceTokenCounts counts,
                                     std::span<const Term> terms, std::size_t limit, Deadline deadline);
    std::size_t postings() const { return used; }
    std::size_t terms() const { return entries; }
    bool allocated() const { return data != nullptr; }
private:
    static constexpr std::size_t max_key = 64;
    struct Posting { std::uint16_t row, frequency; };
    struct Entry {
        std::array<char, max_key> stem;
        std::size_t length, first, count;
    };
    static constexpr std::size_t max_entries = 256;
    static constexpr std::size_t capacity = (budget - max_entries * sizeof(Entry)) / sizeof(Posting);
    using List = std::span<const Posting>;
    using Lists = std::array<List, max_terms>;
    Window score(SourceTokenCounts counts, Lists& lists, std::size_t width,
                 std::size_t limit, Deadline deadline) const;
    std::unique_ptr<Posting[]> data;
    std::unique_ptr<Entry[]> dictionary;
    std::size_t used = 0, entries = 0;
    double average = 0;
    const sqlite3* owner = nullptr;
    SourceTokenCounts binding{};
};

// Both execution paths use the same accumulation order as SQLite.
double source_bm25(const double* weights, const double* frequencies, int count,
                   int length, double average) noexcept;
double source_inverse_frequency(sqlite3_int64 rows, sqlite3_int64 hits) noexcept;
}
