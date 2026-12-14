#pragma once
#include "context_types.h"
#include <span>

namespace shin::context {
// A private derived artifact slot with a cross-process writer lock.
class SourceCache {
public:
    using ReadRange = std::function<void(std::size_t, std::span<char>)>;
    using ReadImage = std::function<void(std::size_t, const ReadRange&)>;

    // Cleanup callers preserve pending artifacts outside their explicit plan.
    SourceCache(const fs::path& directory, const std::string& key, bool recover_pending = true);
    ~SourceCache();
    SourceCache(const SourceCache&) = delete;
    SourceCache& operator=(const SourceCache&) = delete;
    // The reader is valid only during the visit. Verify the opened file again
    // before accepting the caller's copy. Missing or oversized images are misses.
    bool read_image(const ReadImage& visit) const;
    std::optional<std::string> load() const {
        std::optional<std::string> result;
        read_image([&](std::size_t size, const ReadRange& read) {
            auto& bytes = result.emplace(size, '\0');
            read(0, std::span(bytes));
        });
        return result;
    }
    void save(std::string_view bytes) const;
    // The writer and the detached-storage verifier must agree on the
    // private schema. Prior images may be reclaimed, never used as readers.
    static constexpr auto format = "shin.source-cache.v4";
    static constexpr auto segment_schema =
        "CREATE TABLE source_segments(id INTEGER PRIMARY KEY, payload BLOB NOT NULL)";
    static constexpr std::size_t maximum_bytes = 256U * 1024U * 1024U;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
