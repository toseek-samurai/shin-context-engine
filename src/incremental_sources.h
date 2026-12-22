#pragma once

#include "source_relations.h"

namespace shin::context {

// An automatic update has exactly one immutable input (the previous, sealed
// generation) and one scratch output. The independent validation pass may
// reuse the former, never anything the candidate has just computed.
struct SourceCacheSeed;
class IncrementalSources {
public:
    using Hash = std::function<std::string(const std::string&)>;
    explicit IncrementalSources(Hash hash) : digest(std::move(hash)) {}

    // Logical slices in the existing published artifacts. The sealed private
    // directory stores no second copy of those artifacts. Offsets come from
    // the path-ordered lengths, never from a project or a client.
    struct FactSegment {
        std::string identity;
        std::size_t count = 0, bytes = 0;
        std::size_t first = 0, offset = 0;
    };
    struct File {
        std::string sha256, content_hash;
        std::shared_ptr<const std::string> extraction, document;
        FactSegment facts;
        // Search projection in the private FTS image, ordered by path then span.
        std::int64_t first = 0;
        std::size_t count = 0, bytes = 0, indexed = 0, fallback = 0;
        bool redacted = false;
        // Invocation-local only. Never loaded from or written to the image.
        bool document_owner = false;
        std::string projection;
    };
    using Files = std::map<std::string, File>;
    struct SegmentPlan {
        struct Range {
            std::size_t begin, end;
            FactSegment* output;
            std::string_view retained;
        };
        std::vector<Range> ranges;
        std::vector<int> old_to_new;
        // Dense input row -> final publication ID when some ranges are reused.
        std::vector<int> fresh_ids;
    };
    // Call after the final consumers of all rows. Only unmatched facts need
    // to survive into term collection and JSON rendering.
    SegmentPlan plan_facts(std::vector<FactRow>& rows);
    // Once current extraction and description binding are complete, a
    // source-only owner may already have its final, independently verified
    // segment. Keep the ordering, provenance and glossary inputs until merge.
    void project_sealed_facts(std::size_t index, const std::string& path,
                              std::vector<FactRow>& rows);
    void seal_segments(const std::string& facts, const std::string& terms);
    void load_segments(const fs::path& root, std::size_t fact_bytes, std::size_t term_bytes,
                       const std::string& fact_hash, const std::string& term_hash);
    // Under the old publication lock, replace verified heap buffers with
    // identical, private copy-on-write views where the volume supports it.
    std::size_t share_segments(const fs::path& root, const fs::path& staging);
    void release_segments();
    std::string_view previous_terms() const { return prior_terms_.view(); }
    std::string facts_sha256, terms_sha256;
    std::size_t fact_bytes = 0, term_bytes = 0;
    std::size_t retained_segments = 0;
    std::size_t reused_fact_segments = 0, reused_fact_rows = 0, reused_fact_bytes = 0;
    std::size_t copied_postings = 0, remapped_postings = 0;
    void begin(const SourceFactPathResult& paths);
    void document(const Profile& profile, const SourceDoc& doc, std::vector<SectionRow>& sections,
                  DocumentFactBuildResult& facts, StructuredDataCounts& counts);
    std::size_t reused_documents = 0;
    bool reuse(std::size_t index, const SourceFactPathResult& paths, const std::string& hash,
               const SourceFactSource& source, bool vocabulary, bool large,
               std::vector<FactRow>& rows, SourceRelationInputs& inputs, std::string& terms,
               std::size_t& chunks);
    void remember(std::size_t index, bool vocabulary, bool large,
                  const SourceMembership::Observations& dependencies,
                  const std::vector<FactRow>& rows, const SourceRelationInputs& inputs,
                  const std::string& terms, std::size_t chunks);
    void finish();
    std::size_t reused() const { return reused_.load(); }

    static constexpr std::size_t max_extractions = 64U * 1024 * 1024;
    static constexpr std::size_t max_file = 4U * 1024 * 1024;
    const Hash digest;
    std::shared_ptr<SourceCacheSeed> seed;
    Files previous, next;
    std::string seal;
private:
    struct SegmentBytes {
        std::string heap;
        std::shared_ptr<const char> clone;
        std::size_t length = 0;
        std::string_view view() const {
            return clone ? std::string_view(clone.get(), length) : std::string_view(heap);
        }
    };
    SegmentBytes prior_facts_, prior_terms_;
    std::size_t prior_rows_ = 0;
    std::vector<File*> output_;
    std::atomic<std::size_t> retained_{0}, reused_{0};
};
}
