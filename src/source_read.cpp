#include "context_internal.h"
#include "execution_io.h"
#include "source_read.h"

#include <algorithm>
#include <cstring>

namespace shin::context {

namespace {
std::string checked_source(const std::string& path, const std::string& expected_hash, const auto& read) {
    if (!profile_relative_path_valid(path) || fs::path(path).lexically_normal().generic_string() != path ||
        expected_hash.empty()) {
        throw_index_error("source-read-invalid-binding", "Source read requires a canonical published binding.", false);
    }
    // The common descriptor reader rejects symlinks, special files and concurrent
    // replacement before the captured bytes can be checked against the snapshot.
    std::string content = read();
    if (fnv1a64(content) != expected_hash)
        throw_index_error("source-read-hash-mismatch", "Source bytes no longer match their published binding.");
    return content;
}

} // namespace

std::string read_bound_source(const fs::path& root, const std::string& path,
                              const std::string& expected_hash, std::size_t maximum_bytes) {
    return checked_source(path, expected_hash, [&] { return read_execution_file(root, path, maximum_bytes); });
}

std::string BoundSourceReader::read(const std::string& path, const std::string& expected_hash, std::size_t maximum_bytes) {
    return checked_source(path, expected_hash, [&] {
        if (!batch_) batch_.emplace(root_, SourceReadBatch::Purpose::execution);
        return batch_->read(path, maximum_bytes);
    });
}

std::vector<std::size_t> source_line_offsets(std::string_view content, LineEnd end) {
    const auto breaks = static_cast<std::size_t>(std::count(content.begin(), content.end(), '\n'));
    std::vector<std::size_t> offsets;
    offsets.reserve(1 + breaks + (end == LineEnd::append));
    offsets.push_back(0);
    // Frequent short searches cost more than the byte loop on dense input.
    // The count needed for exact allocation gives us the density for free.
    if (breaks > content.size() / 16) {
        for (std::size_t i = 0; i < content.size(); ++i)
            if (content[i] == '\n') offsets.push_back(i + 1);
    } else {
        std::size_t at = 0;
        for (std::size_t i = 0; i < breaks; ++i) {
            const auto* next = static_cast<const char*>(std::memchr(content.data() + at, '\n', content.size() - at));
            // The count and search use the same immutable view.
            at = static_cast<std::size_t>(next - content.data()) + 1;
            offsets.push_back(at);
        }
    }
    if (end == LineEnd::append) offsets.push_back(content.size());
    return offsets;
}

std::string_view source_physical_view(std::string_view content,
                                      const std::vector<std::size_t>& offsets, int start, int end) {
    if (start < 1 || end < start || static_cast<std::size_t>(end) > offsets.size())
        throw_index_error("source-read-invalid-range", "Published range is outside its source bytes.", false);
    const auto begin = offsets[static_cast<std::size_t>(start - 1)];
    const auto finish = static_cast<std::size_t>(end) < offsets.size()
        ? offsets[static_cast<std::size_t>(end)] : content.size();
    if (begin > finish || finish > content.size())
        throw_index_error("source-read-invalid-range", "Published range is outside its source bytes.", false);
    return content.substr(begin, finish - begin);
}

std::string source_physical_range(const std::string& content,
                                  const std::vector<std::size_t>& offsets, int start, int end) {
    return std::string(source_physical_view(content, offsets, start, end));
}

}  // namespace shin::context
