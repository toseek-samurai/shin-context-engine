#pragma once

#include <cstddef>
#include <string_view>

namespace shin {
// The destination is an independent clone. Compare every byte supplied by
// the new producer. Only matching pages can stay shared with the old inode.
// Return logical bytes retained, independent of filesystem allocation units.
template<class Write>
std::size_t patch_changed_pages(std::string_view previous, std::string_view next, Write write) {
    if (previous == next) return next.size();
    constexpr std::size_t page_bytes = 4096;
    std::size_t start = 0, retained = 0;
    // Merge adjacent changed pages. A short read or a growing image forces
    // the unmatched suffix to be written, including the partial last page.
    for (std::size_t offset = 0; offset < next.size() && offset < previous.size(); offset += page_bytes) {
        const auto page = next.substr(offset, page_bytes);
        if (page != previous.substr(offset, page.size())) continue;
        if (offset > start) write(start, next.substr(start, offset - start));
        retained += page.size();
        start = offset + page.size();
    }
    if (start < next.size()) write(start, next.substr(start));
    return retained;
}
} // namespace shin
