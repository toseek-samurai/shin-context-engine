#include "shin/observer/observer.h"
#include "local_refresh_session.h"
#include "local_refresh_guard.h"
#include "local_edit_index.h"
#include "context_internal.h"
#include "worktree_state.h"
#include "profile_policy.h"
#include "project_files.h"
#include "snapshot_verification.h"
#include "generated_io.h"
#include "shin/observer_protocol.h"
#include <chrono>
#include <exception>

namespace shin::observer {
namespace core = shin::context;

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Runs on the observer thread, where both the monitor and the classification
// cache live. Keep failures private until the publication check has finished
// so a damaged index still takes the normal repair route.
struct OpeningAudit {
    core::DoctorSourceAudit findings;
    core::WorktreeInventory inventory;
    std::unique_ptr<core::CandidateReads> candidate_reads;
    std::exception_ptr failure;
    bool started = false;

    std::function<void()> during_verification(const core::RuntimeOptions& options,
        const CurrentObservation& current, const std::function<void(const std::string&)>& progress) {
        if (!options.profile.automatic_project_files || !current.membership ||
            !core::has_large_project_classification(options.root) ||
            !local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) return {};
        return [this, &options, &current, &progress] {
            started = true;
            refresh_progress(progress, "observation-inventory");
            try { inventory = core::observe_worktree(options, &findings, current.membership, nullptr,
                                                     candidate_reads.get(), current.source_event); }
            catch (...) { failure = std::current_exception(); }
        };
    }
};

static Json sample(const Config& config, const std::string& root_identity, bool source_only,
                   CurrentObservation* current, const std::function<void(const std::string&)>& progress) {
    const auto start = std::chrono::steady_clock::now();
    auto transfer = current ? std::move(current->transfer) : nullptr;
    OpeningAudit opening;
    if (current) {
        // The caller may reuse the holder. A failed attempt must leave no
        // earlier inventory, publication lock or edit proof to consume.
        current->pending_reader.reset();
        opening.candidate_reads = std::move(current->candidate_reads);
        current->reader.reset();
        current->sources.reset();
        current->snapshot.reset();
        current->lock.reset();
        current->selection_edits.clear();
        current->transferred = false;
        current->stale_profile_valid.reset();
    }
    Json result{{"status", "error"}, {"reason_code", nullptr}, {"started_at_ms", now_ms()},
        {"snapshot_id", nullptr}, {"worktree_id", nullptr}, {"snapshot_current", nullptr},
        {"profile_config_hash", nullptr}, {"source_counts", nullptr}, {"changes", nullptr}, {"details_omitted", 0},
        {"policy", "periodic-profile-content-comparison"}, {"verification_level", "local-source-observed"},
        {"source_mutated", false}, {"index_mutated", false}, {"git_required", false}, {"readiness_assessed", false}};
    std::string stage = "root-unavailable";
    std::string diagnostic_stage, operation;
    const auto detail = [&](const char* category) {
        return shin::observer_protocol::bounded_observation_diagnostic(Json{
            {"schema_version", "shin.source-observation-diagnostic.v1"},
            {"stage", diagnostic_stage}, {"operation", operation}, {"category", category}});
    };
    try {
        const auto verify_root = [&] {
            if (directory_identity(config.root) != root_identity)
                throw Error("root-identity-changed", "Source directory binding changed.");
        };
        verify_root();
        stage = "profile-unavailable";
        directory_identity(config.profile_dir);
        const auto profile_file = config.profile_dir / (config.profile + ".json");
        const auto profile_bytes = read_text(profile_file, 1024 * 1024, false);
        core::RuntimeOptions options{.root = config.root, .out_root = config.out_dir, .profile_dir = config.profile_dir,
            .profile = core::make_profile(config.profile, config.profile_dir), .force_index = true,
            .force_source_scan = false, .generated_snapshot = {}};
        if (options.profile.config_hash != core::fnv1a64(profile_bytes))
            throw Error("profile-changed", "Profile changed during observation.");
        result["profile_config_hash"] = options.profile.config_hash;

        refresh_progress(progress, "observation-snapshot");
        stage = "snapshot-unavailable";
        std::error_code error;
        const auto output_status = fs::symlink_status(config.out_dir, error);
        if (error && error != std::errc::no_such_file_or_directory)
            throw Error(stage, "Cannot observe the local publication.");
        std::unique_ptr<shin::generated_io::IndexLock> lock;
        std::optional<core::VerifiedSnapshot> snapshot;
        std::string output_identity;
        if (fs::exists(output_status)) {
            output_identity = directory_identity(config.out_dir);
            const auto generated = fs::symlink_status(config.out_dir / core::kGeneratedDir, error);
            if (error && error != std::errc::no_such_file_or_directory)
                throw Error(stage, "Cannot observe the local publication.");
            if (!source_only && (fs::exists(generated) || shin::generated_io::publication_in_progress(config.out_dir))) {
                // Consume the closing read once, on the uninterrupted read
                // lock. Never use it across a lost stream or a different route.
                if (transfer && transfer->lock && transfer->admission && transfer->read.sources &&
                    transfer->read.snapshot.out_root == options.out_root && options.profile.automatic_project_files &&
                    current->membership && current->membership()) {
                    lock = std::move(transfer->lock);
                    snapshot = std::move(transfer->read.snapshot);
                } else {
                    transfer.reset();
                    lock = core::lock_index_for_read(config.out_dir);
                    snapshot = current
                        ? core::load_refresh_snapshot(config.out_dir, config.max_snapshot_bytes, config.max_file_bytes,
                                                      opening.during_verification(options, *current, progress))
                        : core::load_verified_snapshot(config.out_dir, config.max_snapshot_bytes, config.max_file_bytes);
                }
            }
        }
        stage = "source-observation-failed";
        diagnostic_stage = "source-inventory"; operation = "observe-source";
        if (opening.failure) std::rethrow_exception(opening.failure);
        if (!opening.started) refresh_progress(progress, "observation-inventory");
        const bool audit = current && snapshot && options.profile.automatic_project_files;
        auto& inventory = opening.inventory;
        auto& findings = opening.findings;
        if (audit && transfer) {
            findings = std::move(transfer->read.sources->audit);
            inventory = std::move(transfer->read.sources->inventory);
        } else if (!opening.started) {
            inventory = audit ? core::observe_worktree(options, &findings, current->membership, &snapshot->source_facts,
                                                       opening.candidate_reads.get(), current->source_event) :
                                core::observe_worktree(options);
        }
        refresh_progress(progress, "observation-comparison");
        diagnostic_stage = "source-identity"; operation = "build-identity";
        if (!snapshot) result["worktree_id"] = core::worktree_id(options, inventory);
        result["source_counts"] = {{"documents", inventory.documents.size()}, {"source_facts", inventory.source_facts.size()},
            {"candidate_files", inventory.source_fact_candidate_files}, {"capped_files", inventory.source_fact_capped_files},
            {"skipped_files", std::count_if(inventory.source_facts.begin(), inventory.source_facts.end(),
                [](const auto& file) { return file.second.status != "scanned"; })}};
        const bool complete = core::worktree_observation_complete(inventory);
        result["status"] = complete ? "unpublished" : "incomplete";
        result["reason_code"] = complete ? Json("index-unavailable") : Json("incomplete-source-observation");
        std::string selection_edits;
        if (snapshot) {
            diagnostic_stage = "snapshot-comparison"; operation = "compare-snapshot";
            const auto comparison = core::compare_worktree(options, snapshot->manifest, inventory,
                audit ? LocalEditIndex::max_edits : 1);
            result["worktree_id"] = comparison.at("worktree").at("worktree_id");
            if (audit && complete) {
                // Only a complete set of edits to existing, scanned sources
                // can authorize a private delta. Never send paths on the wire.
                const auto& summary = comparison.at("summary");
                if (comparison.at("details_omitted") == 0 &&
                    summary.at("total_changes") == summary.at("source_facts_changed") &&
                    !comparison.at("details").empty()) {
                    Json entries = Json::array();
                    for (const auto& edit : comparison.at("details"))
                        entries.push_back(Json::array({edit.at("path"), edit.at("worktree").at("content_hash")}));
                    selection_edits = digest(entries.dump());
                }
            }
            result["snapshot_id"] = snapshot->snapshot_id;
            const bool format_current = snapshot->generator_version == core::kGeneratorVersion;
            result["snapshot_current"] = complete && comparison.at("current").get<bool>() && format_current;
            result["changes"] = comparison.at("summary");
            // Paths and snippets stay in explicit Core retrieval, not persistent Observer telemetry.
            result["details_omitted"] = comparison.at("summary").at("total_changes");
            if (complete) {
                result["status"] = result["snapshot_current"] == true ? "current" : "stale";
                result["reason_code"] = result["snapshot_current"] == true ? Json(nullptr) :
                    Json(format_current ? "worktree-not-current" : "index-format-upgrade");
            }
        }
        refresh_progress(progress, "observation-stability");
        diagnostic_stage = "source-stability"; operation = "verify-inventory";
        std::optional<bool> closed_policy;
        if (audit && transfer) transfer->admission->verify_observed_content(options, *snapshot, inventory);
        else if (audit && complete && result.at("status") == "stale" && config.profile == "generic-source" &&
                 !current->stale_profile_hash.empty() && current->stale_profile_hash == options.profile.config_hash) {
            const auto check = core::validate_profile_at_close(options, inventory);
            closed_policy = !check.counts.errors && !check.counts.warnings;
        } else core::require_worktree_stable(options, inventory);
        stage = "profile-unavailable";
        diagnostic_stage = "profile-verification"; operation = "verify-profile";
        if (read_text(profile_file, 1024 * 1024, false) != profile_bytes)
            throw Error("profile-changed", "Profile changed during observation.");
        diagnostic_stage.clear(); operation.clear();
        stage = "snapshot-unavailable";
        if (!output_identity.empty() && directory_identity(config.out_dir) != output_identity)
            throw Error(stage, "Publication directory changed during observation.");
        stage = "root-unavailable";
        verify_root();
        if (audit && complete) {
            current->sources = std::make_unique<core::AuditedWorktree>(std::move(inventory), std::move(findings));
            current->selection_edits = std::move(selection_edits);
            current->stale_profile_valid = closed_policy;
            // A stale observation can supply only the expected source set for
            // a build. Its head must never be admitted or locked across a swap.
            if (result.at("snapshot_current") == true) {
                current->snapshot = std::move(snapshot);
                current->lock = std::move(lock);
                current->transferred = transfer != nullptr;
            } else if (!transfer && closed_policy == true)
                current->candidate_reads = std::move(opening.candidate_reads);
        }
    } catch (const Error& error) {
        result["status"] = "error";
        result["reason_code"] = error.code == "root-identity-changed" || error.code == "profile-changed" ||
            error.code == "access-denied" || error.code == "storage-full" || error.code == "storage-read-only" ? error.code : stage;
        const auto diagnostic = detail(error.code == "access-denied" ? "access-denied" :
            error.code == "profile-changed" ? "entry-changed" : "io-error");
        if (!diagnostic.is_null()) result["diagnostic"] = diagnostic;
        result["snapshot_current"] = nullptr;
    } catch (const core::CliError& error) {
        result["status"] = "error";
        result["reason_code"] = error.code();
        const auto diagnostic = shin::observer_protocol::bounded_observation_diagnostic(error.diagnostic());
        if (!diagnostic.is_null()) result["diagnostic"] = diagnostic;
        result["snapshot_current"] = nullptr;
    } catch (const std::bad_alloc&) {
        result["status"] = "error";
        result["reason_code"] = stage;
        const auto diagnostic = detail("resource-exhausted");
        if (!diagnostic.is_null()) result["diagnostic"] = diagnostic;
        result["snapshot_current"] = nullptr;
    } catch (const std::exception&) {
        result["status"] = "error";
        result["reason_code"] = stage;
        const auto diagnostic = detail("unexpected-error");
        if (!diagnostic.is_null()) result["diagnostic"] = diagnostic;
        result["snapshot_current"] = nullptr;
    }
    if (result.at("status") == "error") {
        for (const auto* key : {"snapshot_id", "worktree_id", "snapshot_current", "profile_config_hash", "source_counts", "changes"})
            result[key] = nullptr;
        result["details_omitted"] = 0;
    }
    result["observed_at_ms"] = now_ms();
    result["duration_ms"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}

Json sample_worktree(const Config& config, const std::string& root_identity, bool source_only,
                     const std::function<void(const std::string&)>& progress) {
    return sample(config, root_identity, source_only, nullptr, progress);
}
Json sample_for_qualification(const Config& config, const std::string& root_identity, CurrentObservation& current,
                              const std::function<void(const std::string&)>& progress) {
    return sample(config, root_identity, false, &current, progress);
}
} // namespace shin::observer
