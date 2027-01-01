#pragma once

#include "context_types.h"

#include <bit>
#include <memory_resource>

namespace shin::context {

// One physical plan per row store. Each list contains sorted, distinct IDs for
// one query group. Aliases and phrase alternatives must be combined beforehand.
enum class CandidateStrategy { empty, single, probe, dense, sparse };

template<class Rows>
class CandidatePlan {
public:
    CandidatePlan(std::vector<const Rows*> lists, std::size_t required)
        : lists_(std::move(lists)), required_(std::max<std::size_t>(1, required)) {
        std::erase_if(lists_, [](const auto* rows) { return rows->empty(); });
        if (lists_.size() < required_) return;
        if (lists_.size() == 1) {
            strategy_ = CandidateStrategy::single;
            return;
        }
        std::sort(lists_.begin(), lists_.end(), [](auto a, auto b) { return a->size() < b->size(); });

        // To reach k of n lists, a row must occur in at least one of the
        // n-k+1 smallest. Compare the cost of looking up all their IDs in
        // every list with a pass through all postings, in comparisons.
        const auto seeds = lists_.size() - required_ + 1;
        std::uint64_t visits = 0, seed_rows = 0, probes = 0;
        int low = *lists_.front()->begin(), high = low;
        for (std::size_t i = 0; i < lists_.size(); ++i) {
            const auto& rows = *lists_[i];
            visits += rows.size();
            if (i < seeds) seed_rows += rows.size();
            probes += std::bit_width(rows.size());
            low = std::min(low, *rows.begin());
            high = std::max(high, *rows.rbegin());
        }
        if (seed_rows <= visits / probes) {
            strategy_ = CandidateStrategy::probe;
            return;
        }
        // The counter array must fit both the input ID payload and one
        // bounded candidate list. Widely separated IDs use sparse counting.
        const auto width = static_cast<std::uint64_t>(static_cast<std::int64_t>(high) - low) + 1;
        if (lists_.size() <= std::numeric_limits<std::uint8_t>::max() &&
            width <= std::min<std::uint64_t>(visits, kMaxIndexedCandidateRows) * sizeof(int)) {
            first_ = low;
            width_ = static_cast<std::size_t>(width);
            strategy_ = CandidateStrategy::dense;
        } else {
            strategy_ = CandidateStrategy::sparse;
        }
    }

    CandidateStrategy strategy() const { return strategy_; }

    void execute(CandidateIds& result) const {
        switch (strategy_) {
        case CandidateStrategy::empty: return;
        case CandidateStrategy::single:
            result.merge_sorted(lists_.front()->begin(), lists_.front()->end());
            return;
        case CandidateStrategy::probe:
            if (lists_.size() == required_) {
                // The shortest posting already supplied this vote. A full
                // intersection only needs to probe the other lists.
                for (int row : *lists_.front()) {
                    if (std::all_of(lists_.begin() + 1, lists_.end(),
                                    [row](const Rows* rows) { return contains(*rows, row); }))
                        result.insert(row);
                }
            } else {
                merge_votes(result, lists_.size() - required_ + 1, true);
            }
            return;
        case CandidateStrategy::dense: {
            std::vector<std::uint8_t> counts(width_);
            for (const auto* rows : lists_)
                for (int id : *rows) ++counts[static_cast<std::size_t>(id - first_)];
            for (std::size_t i = 0; i < width_; ++i)
                if (counts[i] >= required_) result.insert(first_ + static_cast<int>(i));
            return;
        }
        case CandidateStrategy::sparse: {
            merge_votes(result, lists_.size(), false);
            return;
        }
        }
    }

private:
    // One cursor per list, independent of the largest row ID and the
    // number of distinct candidates. Only selected rows escape the arena.
    void merge_votes(CandidateIds& result, std::size_t count, bool probe) const {
        using Iterator = decltype(lists_.front()->begin());
        struct Cursor { Iterator it, end; };
        alignas(std::max_align_t) std::byte buffer[1024];
        std::pmr::monotonic_buffer_resource arena(buffer, sizeof buffer);
        std::pmr::vector<Cursor> cursors(&arena);
        cursors.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            cursors.push_back({lists_[i]->begin(), lists_[i]->end()});
        // An intersection needs every list. Visit the shortest once and
        // advance each remaining cursor only for a possible match. No
        // later row can match once any required list has been exhausted.
        if (!probe && required_ == count) {
            for (int row : *lists_.front()) {
                bool found = true;
                for (std::size_t i = 1; i < count; ++i) {
                    auto& cursor = cursors[i];
                    while (cursor.it != cursor.end && *cursor.it < row) ++cursor.it;
                    if (cursor.it == cursor.end) return;
                    if (*cursor.it != row) {
                        found = false;
                        break;
                    }
                }
                if (found) result.insert(row);
            }
            return;
        }
        auto& heap = cursors;
        const auto later = [](const Cursor& a, const Cursor& b) { return *a.it > *b.it; };
        std::make_heap(heap.begin(), heap.end(), later);
        while (!heap.empty()) {
            const int row = *heap.front().it;
            std::size_t votes = 0;
            do {
                ++votes;
                std::pop_heap(heap.begin(), heap.end(), later);
                auto& cursor = heap.back();
                if (++cursor.it == cursor.end) heap.pop_back();
                else std::push_heap(heap.begin(), heap.end(), later);
            } while (!heap.empty() && *heap.front().it == row);
            if (probe ? matches(row) : votes >= required_) result.insert(row);
        }
    }

    bool matches(int id) const {
        std::size_t hits = 0, misses = 0;
        for (const auto* rows : lists_) {
            if (contains(*rows, id)) {
                if (++hits == required_) return true;
            } else if (++misses > lists_.size() - required_) return false;
        }
        return false;
    }
    static bool contains(const std::vector<int>& rows, int id) {
        return std::binary_search(rows.begin(), rows.end(), id);
    }
    static bool contains(const auto& rows, int id) { return rows.contains(id); }

    std::vector<const Rows*> lists_;
    std::size_t required_;
    CandidateStrategy strategy_ = CandidateStrategy::empty;
    int first_ = 0;
    std::size_t width_ = 0;
};

} // namespace shin::context
