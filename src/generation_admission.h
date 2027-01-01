#pragma once

#include "context_types.h"
#include "worktree_state.h"
#include "snapshot_verification.h"

namespace shin::context {

// A single, invocation-local observation. The caller keeps the publication
// lock and passes ownership from the status comparison to admission.
struct AuditedWorktree {
    WorktreeInventory inventory;
    DoctorSourceAudit audit;
};

// Fresh reads captured during observation or a checked cache transfer. Only
// the receiver holding the same publication lock may consume this observation.
struct PublicationObservation {
    VerifiedSnapshot snapshot;
    std::unique_ptr<AuditedWorktree> sources;
};

// Caller-owned totals for source-cache preparation. No state on a shared reader.
struct AdmissionTimings {
    double membership_ms = 0;
    double inputs_ms = 0;
    double outputs_ms = 0;
    unsigned membership_walks = 0;
    // Wall times within the joint transfer. The two dedicated streams
    // can overlap. A shared queue is timed once, never apportioned.
    double source_read_ms = 0;
    double artifact_read_ms = 0;
    double mixed_read_ms = 0;
    // Only the private, freshly bound route can populate this value.
    std::uintmax_t destination_load_bytes = 0;
};

// A process-local checkpoint for idle reconciliation under uninterrupted native
// observation. It carries neither source bytes nor authority to serve a reader.
class IdleGenerationCheckpoint {
public:
    using Digest = std::string (*)(const std::string&);
    struct Verification {
        MetadataScanStats scan;
        double links_ms = 0;
        double outputs_ms = 0;
    };
    Verification verify(const RuntimeOptions& options) const;
    std::size_t retained_bytes() const noexcept;

private:
    explicit IdleGenerationCheckpoint(Digest digest) : digest_(digest) {}
    Digest digest_;
    fs::path root_, out_root_;
    std::string profile_hash_, source_metadata_, retool_environment_;
    std::vector<std::pair<std::string, FileMetadata>> outputs_;
    std::vector<std::pair<std::string, bool>> links_;
    friend class GenerationAdmission;
};

// An observation is not a certificate. The caller may persist its fingerprint
// only around a successful full qualification of the same unchanged generation.
std::string generation_fingerprint(const RuntimeOptions& options, const WorktreeInventory* expected_sources = nullptr);

// Process-owned admission from a trusted, kit/policy-bound qualification receipt.
// No CLI flag imports receipts. The caller holds the publication lock throughout
// use and performs verify_content before returning or persisting a qualification.
// Observer may retain an admission in memory for background continuity only when
// healthy native events fence the full source/output closure. assess then checks
// inventory and metadata; it is not a new content audit or source-read authority.
class GenerationAdmission {
public:
    // A replacement reader can assemble its own evidence while the publisher
    // is still working. No admission is available until the committed receipt
    // matches and the current inputs and outputs pass a fresh check. Keep the
    // same publication lock across both operations. A failed attempt consumes it.
    class PendingReader {
    public:
        PendingReader(const RuntimeOptions& options, const VerifiedSnapshot& snapshot,
                      std::function<bool()> membership, std::unique_ptr<AuditedWorktree> sources,
                      const std::shared_ptr<const GeneratedSnapshot>& reader = {});
        std::shared_ptr<const GenerationAdmission> confirm(const RuntimeOptions& options,
            const VerifiedSnapshot& snapshot, const std::string& qualified_fingerprint) &&;
    private:
        std::unique_ptr<GenerationAdmission> observation_;
    };
    // Optional observations come from a fresh verified load under the same
    // publication lock, never a persisted metadata cache. They only deduplicate
    // output hashing and decoding. Full readers may lend their immutable
    // graph. Source observation and final verify_content remain required.
    // A process-local native observation may deduplicate intermediate membership
    // walks. It never skips live file metadata or the final full byte/inventory
    // fences; false/unavailable observation restores ordinary complete walks.
    static std::shared_ptr<const GenerationAdmission> reuse(
        const RuntimeOptions& options, const std::string& qualified_fingerprint,
        const VerifiedSnapshot* observed_snapshot = nullptr,
        std::function<bool()> unchanged_source_membership = {}, bool audit_automatic_sources = false,
        std::unique_ptr<AuditedWorktree> observation = {},
        const std::shared_ptr<const GeneratedSnapshot>& reader = {});
    // Compare exact live observations captured on this lock to the admitted
    // generation, including file identities. Does not accept a persisted cache.
    void verify_observed_content(const RuntimeOptions& options, const VerifiedSnapshot& snapshot,
                                 const WorktreeInventory& inventory) const;
    // Stage the qualified candidate's exact bytes, verifying the private clone
    // or streaming on filesystems without independent copy-on-write inodes.
    // Caller holds the candidate read lock and the destination writer lock.
    // The callback fences project/receipt authority before the active swap.
    std::size_t publish_staged_copy(const RuntimeOptions& candidate, const RuntimeOptions& destination,
                                    const std::function<void()>& before_commit, bool allow_clone = false) const;
    // Transfer an already qualified generation to an identical published copy.
    // Caller holds both publication locks and independently authorizes the target.
    std::shared_ptr<const GenerationAdmission> published_copy(
        const RuntimeOptions& source, const RuntimeOptions& destination) const;
    // Verify two independently admitted copies in one byte pass. Both complete
    // closures remain fenced before/after; only identical physical paths with
    // identical expectations share a read. Caller holds both publication locks.
    // If requested on a healthy automatic project, the byte pass also
    // collects the live source audit. Only a completed pass can return it.
    std::size_t verify_content_together(const RuntimeOptions& options,
        const GenerationAdmission& other, const RuntimeOptions& other_options,
        std::unique_ptr<AuditedWorktree>* capture = nullptr, AdmissionTimings* timings = nullptr) const;
    VerifiedSnapshot verify_and_load_snapshot(const RuntimeOptions& options, std::uintmax_t max_bytes,
                                              std::uintmax_t max_file_bytes) const;
    IndexFreshness assess(const RuntimeOptions& options, AdmissionTimings* timings = nullptr) const;
    // Session workers are separate from preparation. Recheck the live bytes
    // against the same admission while the session holds its publication lock.
    IndexFreshness assess_session(const RuntimeOptions& options, const WorktreeInventory& observed) const;
    void verify_content(const RuntimeOptions& options) const;
    // Final check of an already current automatic project, under the same
    // publication lock. Only a proven source race can supersede this check.
    void verify_refresh_content(const RuntimeOptions& options) const;
    std::unique_ptr<const IdleGenerationCheckpoint> idle_checkpoint(IdleGenerationCheckpoint::Digest digest) const;
    // Process-local comparison value for a complete admitted worktree. It
    // carries no permission to use a snapshot or skip selected-file checks.
    std::string source_metadata_digest(IdleGenerationCheckpoint::Digest digest) const;
    const DoctorSourceAudit* doctor_source_audit(const RuntimeOptions& options) const;
    // Equality of two independently observed automatic generations, including
    // file identities and the verified source inventory. Empty means not comparable.
    std::string audit_identity(IdleGenerationCheckpoint::Digest digest) const;
    std::uintmax_t reused_output_bytes() const noexcept { return reused_output_bytes_; }
    std::size_t reused_output_files() const noexcept { return reused_output_files_; }
    const std::string& fingerprint() const noexcept { return fingerprint_; }

private:
    bool matches_qualification(const std::string& qualified_fingerprint) const;
    explicit GenerationAdmission(const RuntimeOptions& options, const VerifiedSnapshot* observed_snapshot = nullptr,
                                 bool audit_automatic_sources = false, const WorktreeInventory* expected_sources = nullptr,
                                 std::function<bool()> unchanged_source_membership = {},
                                 std::unique_ptr<AuditedWorktree> observation = {},
                                 const WorktreeInventory* transferred = nullptr,
                                 const std::shared_ptr<const GeneratedSnapshot>& reader = {});
    // Never expose this provisional binding before joint byte verification.
    friend class SourceDiscoveryIndex;
    friend class ValidationGeneration;
    // Borrowed synchronously for a candidate's cache construction only.
    // No observer from this check is retained by either admission.
    IndexFreshness assess_candidate(const RuntimeOptions& options, AdmissionTimings& timings,
                                    const std::function<bool()>& membership) const;
    // The destination load is part of the first byte pass. No saved
    // snapshot or caller-provided fingerprint can stand in for that load.
    std::shared_ptr<const GenerationAdmission> verify_published_copy(
        const RuntimeOptions& source, const RuntimeOptions& destination,
        const std::function<VerifiedSnapshot()>& load, VerifiedSnapshot& snapshot,
        AdmissionTimings& timings, double& bind_ms) const;
    void require_common_inputs(const GenerationAdmission& other) const;
    void verify_joint_fence(const RuntimeOptions& options, const GenerationAdmission& other,
                            const RuntimeOptions& other_options, AdmissionTimings* timings) const;
    std::size_t verify_transfer_files(const RuntimeOptions& options,
        std::map<fs::path, FileFingerprint> files, std::unique_ptr<AuditedWorktree>* capture,
        AdmissionTimings* timings, const std::function<void()>& load = {}) const;
    void verify_unchanged(const RuntimeOptions& options, bool complete_inventory = false) const;
    void verify_with_membership(const RuntimeOptions& options, const std::function<bool()>& membership,
                                AdmissionTimings* timings) const;
    IndexFreshness verified_freshness() const;
    void verify_binding(const RuntimeOptions& options) const;
    void verify_sources(const RuntimeOptions& options, const std::function<bool()>& membership,
                        AdmissionTimings* timings = nullptr) const;
    void verify_outputs(const RuntimeOptions& options) const;
    void verify_snapshot_bytes(const VerifiedSnapshot& snapshot) const;
    const WorktreeInventory* prepare_sources(const RuntimeOptions& options,
                                              std::map<fs::path, FileFingerprint>& files) const;
    void append_output_files(std::map<fs::path, FileFingerprint>& files) const;
    fs::path root_, out_root_;
    std::string profile_hash_, fingerprint_, portable_fingerprint_, snapshot_;
    std::optional<DoctorSourceAudit> source_audit_;
    WorktreeInventory sources_;
    std::map<std::string, FileFingerprint> outputs_;
    std::shared_ptr<const std::string> refresh_manifest_;
    std::map<std::string, bool> links_;
    Json retool_environment_;
    bool retool_ = false;
    // Process-local native observation can deduplicate intermediate membership
    // walks only. Metadata remains live. Initial source observation and final
    // content fences enumerate the complete inventory. Never loaded from state/RPC.
    std::function<bool()> unchanged_source_membership_;
    std::uintmax_t reused_output_bytes_ = 0;
    std::size_t reused_output_files_ = 0;
    friend std::string generation_fingerprint(const RuntimeOptions&, const WorktreeInventory*);
};

} // namespace shin::context
