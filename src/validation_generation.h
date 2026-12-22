#pragma once

#include "context_types.h"
#include "worktree_state.h"
#include <mutex>

namespace shin::context {

struct AuditedWorktree;
struct PublicationObservation;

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
    const DoctorSourceAudit* refresh_audit(const RuntimeOptions& options);
    std::shared_ptr<const GeneratedOutput> acquire(const RuntimeOptions& options);
    Json metrics() const;
private:
    std::string open(const RuntimeOptions& options, const WorktreeInventory* expected,
                     PublicationObservation* observation);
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
    std::shared_ptr<const GeneratedOutput> generated_;
    std::uint64_t reuses_ = 0, invalidations_ = 0, inventory_checks_ = 0, hash_files_ = 0, hash_bytes_ = 0;
    double verification_ms_ = 0;
    std::string fallback_reason_;
};

std::shared_ptr<const GeneratedOutput> validation_generated_output(
    const RuntimeOptions& options);

} // namespace shin::context
