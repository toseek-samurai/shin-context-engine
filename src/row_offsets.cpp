#include "row_offsets.h"

namespace shin::context {

template <typename Integer>
static bool parse_decimal_integer(std::string_view text, Integer& value) noexcept {
    if (text.empty()) {
        return false;
    }
    Integer parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [next, error] = std::from_chars(begin, end, parsed);
    if (error != std::errc{} || next != end) {
        return false;
    }
    value = parsed;
    return true;
}

bool parse_row_offset_line(std::string_view view, RowOffset& out) {
    const std::size_t first_tab = view.find('\t');
    if (first_tab == std::string::npos) {
        return false;
    }
    const std::size_t second_tab = view.find('\t', first_tab + 1);
    if (second_tab == std::string::npos) {
        return false;
    }
    if (!parse_decimal_integer(view.substr(0, first_tab), out.row) ||
        !parse_decimal_integer(view.substr(first_tab + 1, second_tab - first_tab - 1), out.offset) ||
        !parse_decimal_integer(view.substr(second_tab + 1), out.bytes)) {
        return false;
    }
    return out.row >= 0 && out.offset >= 0 && out.bytes > 0;
}

std::vector<std::uint32_t> SparseRowOffsets::build() const {
    std::vector<std::uint32_t> blocks;
    if (bytes_.size() > std::numeric_limits<std::uint32_t>::max()) return {};
    for (std::size_t pos = 0, row = 0; pos < bytes_.size(); ++row) {
        const auto end = bytes_.find('\n', pos);
        RowOffset offset;
        if (end == bytes_.npos || end - pos > kMaxGeneratedOffsetIndexLineBytes ||
            !parse_row_offset_line(bytes_.substr(pos, end - pos), offset) ||
            static_cast<std::size_t>(offset.row) != row) return {};
        if (row % stride == 0) {
            if (blocks.size() == max_blocks) return {};
            blocks.push_back(static_cast<std::uint32_t>(pos));
        }
        pos = end + 1;
    }
    return blocks;
}

std::optional<std::vector<RowOffset>> SparseRowOffsets::select(const std::set<int>& ids) const {
    // A first-block lookup cannot save a scan. Avoid building a directory for it.
    if (ids.empty() || *ids.rbegin() < static_cast<int>(stride)) return std::nullopt;
    std::call_once(once_, [&] { blocks_ = build(); });
    if (blocks_.empty()) return std::nullopt;

    std::vector<RowOffset> selected;
    selected.reserve(ids.size());
    std::size_t pos = 0, next = 0;
    for (auto it = ids.lower_bound(0); it != ids.end(); ++it) {
        const auto row = static_cast<std::size_t>(*it);
        const auto block = row / stride;
        if (block >= blocks_.size()) break;
        // IDs increase. Dense runs continue forward without rereading the block.
        if (next < block * stride) {
            pos = blocks_[block];
            next = block * stride;
        }
        while (next < row && pos < bytes_.size()) {
            pos = bytes_.find('\n', pos) + 1;
            ++next;
        }
        if (pos == bytes_.size()) break;
        const auto end = bytes_.find('\n', pos);
        RowOffset offset;
        if (!parse_row_offset_line(bytes_.substr(pos, end - pos), offset) || offset.row != *it)
            throw_index_error("index-corrupt", "Generated row index disagrees with its directory.");
        selected.push_back(offset);
        next = row + 1;
        pos = end + 1;
    }
    return selected;
}

} // namespace shin::context
