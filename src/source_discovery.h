#pragma once
#include "context_types.h"

namespace shin::context {
struct SnapshotLoadLimits;
struct PublicationObservation;
struct VerifiedSnapshot;
struct PreloadedSourceCache;
// Size hint only. Never reuse this opening for admission or integrity.
bool source_cache_at_least(const RuntimeOptions& options, const fs::path& directory, std::uintmax_t minimum);
// An isolated SQLite image, never a ready reader. A publisher hint may
// schedule this work, but only a committed receipt can admit the image.
std::shared_ptr<PreloadedSourceCache> preload_source_cache(
    const RuntimeOptions& options, const fs::path& directory,
    std::string (*digest)(const std::string&), std::chrono::steady_clock::time_point deadline);
// Informational profile scope, bounded for agent delivery; never a readiness
// verdict or an assertion that every project file has been searched.
Json source_discovery_scope(const Profile& profile);
// A named file constraint for comparing published selectors only. Never
// interpret a query as a filesystem path or permission to open a file.
std::string source_query_file_constraint(std::string_view query);
// Only an entire, single-identifier definition request. Never a usage,
// impact, qualified member or mixed question.
std::string source_definition_identifier(std::string_view query);
// Retain raw text/identifiers and append CamelCase components for lexical recall.
std::string source_search_projection(std::string_view text);
// The same normalized vocabulary and expansion budget used by source search.
void validate_source_discovery_query_budget(const std::string& query);
// One private, generation-bound index. Concurrent requests fail busy rather
// than queue; the owner must keep this object alive until callers finish.
class SourceDiscoveryIndex {
public:
    // A resident can borrow its current preparation admission. The caller
    // owns the publication lock and still verifies the complete content.
    // An incremental writer may instead borrow its live membership probe
    // for construction. It never becomes part of the reader or publication.
    explicit SourceDiscoveryIndex(RuntimeOptions options, const fs::path& cache_directory = {},
                                  const GenerationAdmission* preparation_admission = nullptr,
                                  const std::function<bool()>& candidate_membership = {},
                                  PreloadedSourceCache* preloaded = nullptr, std::string_view committed_seal = {});
    // Private automatic writer only. An absent or damaged prior image falls
    // back to generating all sources under the ordinary admission checks.
    static void seed_update(const RuntimeOptions& options, const fs::path& cache_directory,
                            const std::string& snapshot, const std::string& seal, VerifiedSnapshot* captured = nullptr);
    ~SourceDiscoveryIndex();
    SourceDiscoveryIndex(const SourceDiscoveryIndex&) = delete;
    SourceDiscoveryIndex& operator=(const SourceDiscoveryIndex&) = delete;
    SourceDiscoveryIndex(SourceDiscoveryIndex&&) = delete;
    SourceDiscoveryIndex& operator=(SourceDiscoveryIndex&&) = delete;

    Json query(const RuntimeOptions& binding, const std::vector<std::string>& queries);
    Json context(const RuntimeOptions& binding, const std::string& query);
    // Drop only reloadable pages of an idle reader's private SQLite image.
    // A busy index keeps its pages. No publication is opened or changed.
    void release_cached_pages() noexcept;
    // Fresh kit, one admitted publication. The caller holds its read lock.
    // Rebuild the private image even when the previous kit had the same inputs.
    void persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits);
    // Persist this prepared candidate under the identity of an identical
    // published generation. Caller holds both publication locks and authority.
    void persist_published_cache(const RuntimeOptions& destination, const fs::path& cache_directory);
    // Both publication locks remain held. Return the new admission only
    // after the full joint byte checks on both sides of cache persistence.
    std::shared_ptr<const GenerationAdmission> persist_published_copy(
        RuntimeOptions destination, const std::string& expected_snapshot, SnapshotLoadLimits limits,
        const fs::path& cache_directory,
        PublicationObservation& closing_read);
    Json preparation_metrics() const;
    // Require the exact retained immutable snapshot; verify returned sources only.
    Json query_at_snapshot(const RuntimeOptions& binding, const std::vector<std::string>& queries);
    Json context_at_snapshot(const RuntimeOptions& binding, const std::string& query);
    // Find and reparse a bounded set of candidates in this publication only.
    Json contracts_at_snapshot(const RuntimeOptions& binding, const Json& analysis);
    // No relationship expansion or corpus coverage while a replacement is built.
    Json selected_context_at_snapshot(const RuntimeOptions& binding, const std::string& query);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Explicit offline preparation/query batch. Never replaces ordinary Brief.
Json discover_source_candidates(const RuntimeOptions& options, const std::vector<std::string>& queries);
}
