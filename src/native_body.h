#pragma once

#include <string>

namespace shin::context {

// Search-only offsets into one verified file. The header is incomplete.
// Neither the spelling nor the braces can establish a symbol or a call.
struct NativeBody {
    int begin = 0, name = 0, name_end = 0, open = 0, end = 0;
    std::string span_hash{};
    static constexpr unsigned per_file = 64;
    bool valid() const {
        return 0 <= begin && begin < name && name < name_end && name_end - name <= 128 &&
            name_end < open && open - begin <= 1024 && open < end && end - open >= 2 &&
            end - begin <= 64 * 1024 && end <= 1024 * 1024;
    }
};

} // namespace shin::context
