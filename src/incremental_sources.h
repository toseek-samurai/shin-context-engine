#pragma once

#include "source_relations.h"

namespace shin::context {

// An automatic update has exactly one immutable input (the previous, sealed
// generation) and one scratch output. The independent validation pass may
// reuse the former, never anything the candidate has just computed.
struct SourceCacheSeed;
struct VerifiedSnapshot;
struct FactPublicationPlan;
class IncrementalSources {
    friend struct FactPublicationPlan;
    struct SegmentBytes;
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
        std::shared_ptr<const std::string> extraction, document, bindings;
        FactSegment facts;
        // Search projection in the private FTS image, ordered by path then span.
        std::int64_t first = 0;
        std::size_t count = 0, bytes = 0, indexed = 0, fallback = 0;
        // Invocation-local only. Never loaded from or written to the image.
        bool document_owner = false;
        std::string projection;
    };
    using Files = std::map<std::string, File>;
    // A mapped dictionary is needed only during the lexical merge. Heap
    // inputs borrow their bytes from this invocation as before.
    struct TermView {
        std::shared_ptr<const char> mapping;
        std::string_view bytes;
    };
    // Call after the final consumers of all rows. Only unmatched facts need
    // to survive into term collection and JSON rendering.
    FactPublicationPlan plan_facts(std::vector<FactRow>& rows);
    // Verify a whole source-only group before releasing any row. Keep its
    // owner and all remaining consumers' inputs through the global merge.
    void project_sealed_facts(std::size_t index, const std::string& path,
                              std::vector<FactRow>& rows);
    // The lexical buffer can be released before retained facts are joined.
    // Do not install either seal until the complete fact layout is checked.
    struct TermSeal { std::size_t bytes; std::string hash; };
    TermSeal seal_terms(const std::string& terms) const;
    void seal_segments(const std::string& facts, TermSeal terms);
    void load_segments(const fs::path& root, std::size_t fact_bytes, std::size_t term_bytes,
                       const std::string& fact_hash, const std::string& term_hash,
                       VerifiedSnapshot* captured = nullptr);
    // Under the old publication lock, replace verified heap buffers with
    // identical, private copy-on-write files where the volume supports it.
    std::size_t share_segments(const fs::path& root, const fs::path& staging);
    void release_segments();
    TermView previous_terms() const;
    std::string facts_sha256, terms_sha256;
    std::size_t fact_bytes = 0, term_bytes = 0;
    std::size_t retained_segments = 0;
    std::size_t reused_fact_segments = 0, reused_fact_rows = 0, reused_fact_bytes = 0;
    std::size_t copied_postings = 0, remapped_postings = 0;
    std::size_t retained_term_records = 0, retained_term_bytes = 0;
    void begin(const SourceFactPathResult& paths);
    void document(const Profile& profile, const SourceDoc& doc, std::vector<SectionRow>& sections,
                  DocumentFactBuildResult& facts, StructuredDataCounts& counts);
    std::size_t reused_documents = 0;
    // A hit restores file-local observations. A pinned read always recomputes
    // its own search evidence, including during independent validation.
    bool reuse(std::size_t index, const SourceFactPathResult& paths, std::string_view hash,
                     SourceFactSource& source, bool vocabulary, bool large,
                     std::vector<FactRow>& rows, SourceRelationInputs& inputs, std::size_t& chunks);
    void remember(std::size_t index, bool vocabulary, bool large,
                  const SourceMembership::Observations& dependencies,
                  const std::vector<FactRow>& rows, const SourceRelationInputs& inputs,
                  const SourceFactSource& source, std::size_t chunks);
    void finish();
    // Reuse only pre-resolution module and native call bindings from a
    // sealed image. The common graph join and its limits run on every pass.
    void bind(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
              const std::vector<std::string>& configurations, std::vector<SourceRelationInputs>& inputs,
              const std::set<std::string>& partial);
    std::string prior_environment, binding_environment;
    std::size_t reused_bindings = 0, retained_descriptors = 0;
    std::size_t reused() const { return reused_.load(); }

    static constexpr std::size_t max_extractions = 64U * 1024 * 1024;
    static constexpr std::size_t max_file = 4U * 1024 * 1024;
    const Hash digest;
    std::shared_ptr<SourceCacheSeed> seed;
    Files previous, next;
    std::string seal;
private:
    struct PrivateSegment;
    struct SegmentBytes {
        std::string heap;
        std::shared_ptr<const PrivateSegment> clone;
        void append(std::string& out, std::size_t offset, std::size_t bytes) const;
    };
    SegmentBytes prior_facts_, prior_terms_;
    std::size_t prior_rows_ = 0;
    // Only while the extraction workers are active. Both maps are stable
    // for this interval. Equal paths alone never authorize reuse.
    struct Output {
        Files::value_type* owner;
        const File* prior;
    };
    std::vector<Output> output_;
    std::atomic<std::size_t> retained_{0}, reused_{0};
};

// One ordered layout for owner lookup, lexical postings and JSON output.
// Borrows the sealed input and next file directory until rendering ends.
struct FactPublicationPlan {
    struct Range {
        // Working slice for fresh rows only. The published range always
        // comes from output().first/count, including for a retained file.
        std::size_t begin, end;
        IncrementalSources::Files::value_type* owner;
        std::size_t prior_offset = 0, prior_bytes = 0;
        const std::string& path() const { return owner->first; }
        IncrementalSources::FactSegment& output() const { return owner->second.facts; }
    };
    std::vector<Range> ranges;
    std::size_t published_rows = 0;
    std::vector<int> old_to_new;
    // Dense input row -> final publication ID when some ranges are reused.
    std::vector<int> fresh_ids;
    std::string join(std::string fresh) const;
private:
    friend class IncrementalSources;
    const IncrementalSources::SegmentBytes* input_ = nullptr;
    std::size_t retained_bytes_ = 0;
};

// A private, per-build journal. One ordered join maps the sealed input
// to the independently scanned candidate. It owns no text, and cannot
// survive mutation of either file directory. A null plan is a flat build.
struct SourceIndexPlan {
    using File = IncrementalSources::File;
    struct Entry {
        File* output = nullptr;
        const File* prior = nullptr;
        bool unchanged() const;
    };
    std::vector<Entry> files;
    std::vector<const File*> removed;
    bool incremental = false;
    explicit SourceIndexPlan(IncrementalSources& delta, bool use_seed);
private:
    bool assign_ranges();
};
}
