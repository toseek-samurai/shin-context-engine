#pragma once
#include "context_types.h"
#include <span>

namespace shin::context {
// A private derived artifact slot with a cross-process writer lock.
class SourceCache {
public:
    using ReadRange = std::function<void(std::size_t, std::span<char>)>;
    using ReadImage = std::function<void(std::size_t, const ReadRange&)>;
    using Write = std::function<void(std::string_view)>;
    using WriteImage = std::function<void(const Write&)>;

    // Cleanup callers preserve pending artifacts outside their explicit plan.
    // A speculative reader must not even create the directory or lock file.
    enum class Open { recover, preserve_pending, existing };
    SourceCache(const fs::path& directory, const std::string& key, Open mode = Open::recover);
    ~SourceCache();
    SourceCache(const SourceCache&) = delete;
    SourceCache& operator=(const SourceCache&) = delete;
    // The reader is valid only during the visit. Verify the opened file again
    // before accepting the caller's copy. Missing or oversized images are misses.
    bool read_image(const ReadImage& visit) const;
    // A detached copy-on-write file can outlive the slot and its lock.
    // The caller must still validate the SQLite image and its publication.
    struct ReaderImage {
        std::size_t size;
        ReadRange read;
    };
    std::optional<ReaderImage> clone_for_reader(SteadyClock::time_point deadline) const;
    std::optional<std::string> load() const {
        std::optional<std::string> result;
        read_image([&](std::size_t size, const ReadRange& read) {
            auto& bytes = result.emplace(size, '\0');
            read(0, std::span(bytes));
        });
        return result;
    }
    // Publish only after the producer returns successfully and has supplied
    // the exact announced size. The writer is valid only inside the callback.
    // Only a same-kit incremental producer opts in. A clone is a write
    // optimization, never an input to the producer or a verification result.
    struct Update {
        std::size_t image_bytes = 0;
        std::size_t retained_bytes = 0;
    };
    void save_image(std::size_t size, const WriteImage& produce, Update* update = nullptr) const;
    void save(std::string_view bytes) const {
        save_image(bytes.size(), [&](const Write& write) { write(bytes); });
    }
    // The writer and the detached-storage verifier must agree on the
    // private schema. Prior images may be reclaimed, never used as readers.
    static constexpr auto format = "shin.source-cache.v5";
    static constexpr auto segment_schema =
        "CREATE TABLE source_segments(id INTEGER PRIMARY KEY, payload BLOB NOT NULL)";
    static constexpr std::size_t maximum_bytes = 256U * 1024U * 1024U;
private:
    struct Impl;
    bool read_only_;
    std::unique_ptr<Impl> impl_;
};
}
