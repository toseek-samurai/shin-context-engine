#pragma once
#include "shin/observer/local_changes.h"
#include "shin/observer/observer.h"
#include "generation_admission.h"
#include "generated_io.h"
#include "snapshot_verification.h"
#include "local_source_relevance.h"
#include "local_refresh_resources.h"
#include <utility>

namespace shin::observer {
// An automatic refresh may transfer its live observations within one
// invocation and one uninterrupted publication lock. Never serialized.
struct CurrentObservation {
    struct Transfer {
        std::unique_ptr<shin::generated_io::IndexLock> lock;
        std::shared_ptr<const shin::context::GenerationAdmission> admission;
        shin::context::PublicationObservation read;
    };
    std::unique_ptr<Transfer> transfer;
    bool transferred = false;
    std::unique_ptr<shin::generated_io::IndexLock> lock;
    std::optional<shin::context::VerifiedSnapshot> snapshot;
    std::unique_ptr<shin::context::AuditedWorktree> sources;
    std::function<bool()> membership;
};
Json sample_for_qualification(const Config& config, const std::string& root_identity,
                              CurrentObservation& current);
Json record_for_qualification(const Config& config, CurrentObservation& current);

// Stay within the payload storage for 8192 old map rows, before allocator or
// node overhead. The new accounting includes checkpoint dependencies and reply.
inline constexpr std::size_t kRefreshCheckpointBytes =
    8192 * sizeof(std::pair<const std::string, shin::context::WorktreeSourceState>);

inline std::vector<fs::path> local_refresh_monitor_roots(std::vector<fs::path> roots, bool scoped = false) {
#ifdef __APPLE__
    // FSEvents WatchRoot pins every ancestor of each selected path. One common
    // ancestor covers these recursive event streams with far fewer handles.
    // The predicate still filters to the original source/output/control scope;
    // authority and GenerationAdmission recheck every selected root on reuse.
    if (!scoped && !roots.empty()) {
        auto common = roots.front();
        for (const auto& root : roots)
            while (!local_path_below(root, common) && common != common.root_path()) common = common.parent_path();
        // Do not subscribe to the entire volume for unrelated source/state roots.
        if (!common.empty() && common != common.root_path()) return {common};
    }
    // A stream that lost events under a broad ancestor falls back to exact
    // scopes. A recursively watched workspace also covers its own output.
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    std::vector<fs::path> exact;
    for (const auto& root : roots)
        if (std::none_of(exact.begin(), exact.end(), [&](const auto& parent) { return local_path_below(root, parent); }))
            exact.push_back(root);
    return exact;
#else
    (void)scoped;
    return roots;
#endif
}

// Ephemeral process-owned continuation of a full background qualification. It is
// never serialized, accepted from RPC, or used as request/source-read authority.
class LocalRefreshSession {
public:
    bool reuse(const shin::context::RuntimeOptions& options, const fs::path& workspace, const std::string& key, Json& result) {
        namespace core = shin::context;
        const auto start = std::chrono::steady_clock::now();
        miss_reason_ = "no-checkpoint";
        observation_failure_.clear();
        dropped_ = nullptr;
        const auto miss = [&](const char* reason) {
            miss_reason_ = reason;
            return false;
        };
        if (!changes_ || key_ != key || !changes_->healthy()) {
            if (changes_ && !changes_->healthy()) observation_unavailable();
            else if (checkpoint_ && key_ != key) miss_reason_ = "binding-changed";
            reset_checkpoint();
            key_ = key;
            changes_.reset();
            // Reserve for opening a new monitor as well as the full Core pass.
            // Existing monitors do not need the extra allocation reserve.
            if (!local_refresh_descriptor_headroom(2 * kRefreshActiveDescriptorReserve)) return miss("descriptor-budget");
            core::RuntimeOptions watched;
            watched.root = options.root; watched.out_root = options.out_root;
            watched.profile = options.profile;
            changes_ = std::make_unique<LocalChanges>(local_refresh_monitor_roots({options.root, options.out_root, workspace}, scoped_),
                [watched = std::move(watched), workspace](const fs::path& path, bool directory) {
                    // A coalesced macOS stream also delivers uncertain ancestor
                    // events. They must invalidate the selected source subtree.
                    if (directory && local_path_below(watched.root, path)) return true;
                    const auto generated = watched.out_root / core::kGeneratedDir;
                    if (local_path_below(path, generated) || (directory && local_path_below(generated, path))) return true;
                    const auto control = generated.parent_path();
                    // Core may rewrite its derived freshness cache during a full
                    // check. It is not admission input; publication controls are.
                    if (path == control / ".shin-context-publishing" || path == control / ".shin-context-owner" ||
                        local_path_below(path, control / ".shin-context-backup")) return true;
                    for (const auto* input : {"qualification", "config", "lifecycle", "publication", "profile-revisions", "config-policy", "profile-location"}) {
                        const auto base = workspace / input;
                        if (local_path_below(path, base) || (directory && local_path_below(base, path))) return true;
                    }
                    if (path == workspace / "state.json") return true;
                    return local_source_relevant(watched, path, directory);
                });
            // WatchRoot can pin every ancestor of several roots. A failed or
            // expensive monitor must release those handles before full Core IO.
            if (!changes_->healthy()) {
                observation_unavailable();
                changes_.reset();
                return miss("observation-unavailable");
            }
            if (!local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) {
                changes_.reset();
                return miss("descriptor-budget");
            }
        }
        changes_->flush();
        attempt_epoch_ = changes_->sequence();
        if (!checkpoint_ || !changes_->healthy() || attempt_epoch_ != qualified_epoch_) {
            if (!changes_->healthy()) observation_unavailable();
            else if (checkpoint_) miss_reason_ = "filesystem-event";
            reset_checkpoint();
            return false;
        }
        try {
            const auto lock = core::lock_index_for_read(options.out_root);
            checkpoint_->verify(options);
            changes_->flush();
            if (!changes_->healthy() || changes_->sequence() != qualified_epoch_) {
                if (!changes_->healthy()) observation_unavailable();
                reset_checkpoint();
                return miss(changes_->healthy() ? "filesystem-event" : "observation-unavailable");
            }
            result = parse_json(result_);
            const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            auto& observation = result["observation"];
            observation["policy"] = "native-events-and-periodic-metadata-reconciliation";
            observation["verification_level"] = "source-inventory-and-metadata-observed";
            observation["content_reverified"] = false;
            observation["observed_at_ms"] = now_ms();
            observation["started_at_ms"] = observation.at("observed_at_ms").get<std::int64_t>() - static_cast<std::int64_t>(elapsed);
            observation["duration_ms"] = elapsed;
            result["rebuilt"] = false;
            result["prepared_new_snapshot"] = false;
            if (result.contains("recovered")) result["recovered"] = "";
            result["refresh_work"] = {{"idle_checkpoint_hit", true}, {"metadata_reconciliation_ms", elapsed},
                {"source_content_reverified", false}, {"generated_content_reverified", false}};
            if (result.dump(2).size() + 1 > 65536) {
                reset_checkpoint();
                return miss("response-budget");
            }
            return true;
        } catch (const std::exception&) {
            // The ordinary full path owns recovery and the exact refusal. A
            // metadata mismatch is never permission to accept changed content.
            reset_checkpoint();
            return miss("reconciliation-failed");
        }
    }

    void remember(const shin::context::RuntimeOptions& options, const Json& result) {
        if (!changes_ || !options.generation_admission || !result.value("ok", false) || result.value("phase", "") != "current" ||
            result.value("recovery_pending", false) || result.value("rebuilt", false) ||
            !result.contains("observation") || !result.at("observation").value("snapshot_current", false)) return;
        changes_->flush();
        if (!changes_->healthy()) {
            observation_unavailable();
            return;
        }
        if (changes_->sequence() != attempt_epoch_) return;
        try {
            checkpoint_ = options.generation_admission->idle_checkpoint(digest);
            if (!checkpoint_) {
                dropped_ = "metadata-budget";
                return;
            }
            result_ = result.dump();
            qualified_epoch_ = attempt_epoch_;
        } catch (const std::exception&) {
            // Compaction is optional. The completed full check still stands.
            reset_checkpoint();
        }
    }
    std::size_t weight() const {
        return checkpoint_ ? sizeof(*this) + checkpoint_->retained_bytes() + result_.capacity() + key_.capacity() + 2 : 0;
    }
    const char* take_miss_reason() { return std::exchange(miss_reason_, "not-eligible"); }
    std::string take_observation_failure() { return std::exchange(observation_failure_, {}); }
    const char* dropped() const { return dropped_; }
private:
    void observation_unavailable() {
        miss_reason_ = "observation-unavailable";
        const auto reason = changes_->failure_reason();
        if (observation_failure_.empty()) observation_failure_ = reason;
        if (reason == "events-lost" || reason == "event-batch-overflow" || reason == "event-byte-budget")
            scoped_ = true;
    }
    void reset_checkpoint() {
        checkpoint_.reset();
        std::string{}.swap(result_);
    }
    std::unique_ptr<LocalChanges> changes_;
    std::unique_ptr<const shin::context::IdleGenerationCheckpoint> checkpoint_;
    std::string result_;
    std::string key_;
    std::string observation_failure_;
    std::uint64_t attempt_epoch_ = 0, qualified_epoch_ = 0;
    const char* miss_reason_ = "not-eligible";
    const char* dropped_ = nullptr;
    bool scoped_ = false;
};
}
