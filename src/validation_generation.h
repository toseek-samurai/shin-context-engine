#pragma once

#include "context_types.h"
#include "worktree_state.h"
#include <memory_resource>
#include <mutex>

namespace shin::context {

struct AuditedWorktree;
struct PublicationObservation;

// A comparison can hold an exact, lossless private copy in blocks.
// Neither publication route can consume this representation.
class ExpectedFile {
public:
    static constexpr std::size_t block_size = 64 * 1024;
    ExpectedFile(std::string bytes, bool compact);
    std::size_t size() const { return size_; }
    std::size_t retained() const { return bytes_.size() + packed_.size(); }
    std::string_view plain() const;
    bool matches(std::size_t offset, std::string_view block) const;
private:
    friend struct ValidationOutput;
    void try_pack(std::string* hash = nullptr);
    void pack();
    std::size_t size_;
    std::string bytes_;
    std::pmr::string packed_;
    std::vector<std::size_t> offsets_;
};

struct ValidationOutput : GeneratedCounts {
    ValidationOutput() = default;
    explicit ValidationOutput(GeneratedOutput output, bool compact = false);
    // Hand off each artifact after its last consumer. The threshold uses
    // completed logical bytes, never a prediction or the staged manifest.
    std::string append(std::string path, std::string bytes, bool incremental);
    std::map<std::string, ExpectedFile> files;
};

struct GeneratedDrift {
    std::vector<std::string> missing_files;
    std::vector<std::string> stale_files;
    int broken_local_links = 0;

    bool current(bool diagnostic_broken_links) const noexcept {
        return missing_files.empty() && stale_files.empty() &&
               (diagnostic_broken_links || broken_local_links == 0);
    }
};

// The caller owns layout and publication checks. Every invocation compares
// the actual bytes again. Request the observed manifest ID for exact freshness.
GeneratedDrift compare_generated_files(const RuntimeOptions& options, const ValidationOutput& generated,
                                       std::string* observed_id = nullptr);

// One validate invocation may share the expected output of an independent
// generation. This is neither a freshness verdict nor a quality/publication
// certificate: every gate still inspects actual outputs and runs its checks.
class ValidationGeneration {
public:
    explicit ValidationGeneration(const RuntimeOptions& options,
        std::uintmax_t maximum_bytes = 256ULL * 1024 * 1024);
    // For a single automatic refresh only. The owner brackets the gates with
    // an independent source observation and a mandatory closing byte pass.
    static std::shared_ptr<ValidationGeneration> for_refresh(
        const RuntimeOptions& options, std::function<bool()> unchanged_membership);
    std::string start_refresh(const RuntimeOptions& options, const WorktreeInventory& expected);
    // Cold qualification already read the complete publication and source
    // inventory after generation. The caller retains the same read lock.
    std::string start_qualification(const RuntimeOptions& options, PublicationObservation observation);
    std::unique_ptr<AuditedWorktree> finish_refresh(const RuntimeOptions& options);
    // Only answers the strict profile's nonempty-source question. The
    // expected output remains private until acquire checks its dependencies.
    bool confirm_profile_sources(const RuntimeOptions& options);
    const DoctorSourceAudit* refresh_audit(const RuntimeOptions& options);
    std::shared_ptr<const ValidationOutput> acquire(const RuntimeOptions& options);
    Json metrics() const;
private:
    ValidationOutput generate_opening(const RuntimeOptions& options, const WorktreeInventory& expected,
                                     AuditedWorktree& observation);
    std::string open(const RuntimeOptions& options, const WorktreeInventory* expected,
                     PublicationObservation* observation);
    void verify_inventory(const RuntimeOptions& options, bool complete);
    bool verify_watched_inputs(const RuntimeOptions& options);
    void verify_inputs(const RuntimeOptions& options, bool closing = false);
    std::function<bool()> unchanged_membership_;
    std::optional<DoctorSourceAudit> audit_;
    std::uint64_t rechecked_metadata_files_ = 0;
    std::uint64_t full_passes_ = 0;
    bool opened_ = false, needs_close_ = false;
    void verify_binding(const RuntimeOptions& options) const;
    mutable std::mutex mutex_;
    fs::path root_, out_root_, profile_dir_;
    std::string profile_hash_;
    Profile profile_;
    std::uintmax_t maximum_bytes_;
    WorktreeInventory sources_;
    std::map<std::string, bool> links_;
    std::vector<std::string> fact_paths_;
    Json retool_environment_;
    bool retool_ = false, disabled_ = false;
    std::shared_ptr<const ValidationOutput> generated_;
    // Not available to a gate until acquire() checks its dependencies.
    std::shared_ptr<const ValidationOutput> opening_;
    Json input_timings_;
    Json closing_timings_;
    std::uint64_t reuses_ = 0, invalidations_ = 0, inventory_checks_ = 0, hash_files_ = 0, hash_bytes_ = 0;
    double verification_ms_ = 0;
    std::string fallback_reason_;
};

std::shared_ptr<const ValidationOutput> validation_generated_output(
    const RuntimeOptions& options);

} // namespace shin::context
