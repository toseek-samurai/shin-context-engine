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
        std::vector<unsigned char> retained;
    };
    // Resolve segments after global ordering, caps and relationship decoration.
    // A fresh plan is built independently by each generation.
    SegmentPlan plan_facts(const std::vector<FactRow>& rows);
    void seal_segments(const std::string& facts, const std::string& terms);
    void load_segments(const fs::path& root, std::size_t fact_bytes, std::size_t term_bytes,
                       const std::string& fact_hash, const std::string& term_hash);
    void release_segments();
    std::string_view previous_terms() const { return prior_terms_; }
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
    std::string prior_facts_, prior_terms_;
    std::size_t prior_rows_ = 0;
    std::vector<File*> output_;
    std::atomic<std::size_t> retained_{0}, reused_{0};
};
}
