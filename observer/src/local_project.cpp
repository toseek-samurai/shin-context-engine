#include "shin/observer/local_project.h"
#include "shin/observer/local_coordinator.h"
#include "shin/observer/local_publication.h"
#include "shin/observer/local_query.h"
#include "shin/observer/local_changes.h"
#include "shin/observer/local_registry.h"
#include "shin/observer/local_package.h"
#include "shin/observer/local_identity.h"
#include "context_internal.h"
#include "execution_io.h"
#include "profile_policy.h"
#include "project_files.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "generation_admission.h"
#include "source_discovery.h"
#include "source_relations.h"
#include "incremental_sources.h"
#include "incremental_index.h"
#include "snapshot_verification.h"
#include "worktree_state.h"
#include "validation_generation.h"
#include "local_refresh_guard.h"
#include "local_refresh_deadline.h"
#include "local_refresh_dispatch.h"
#include "local_context_delivery.h"
#include "local_profile_revision.h"
#include "local_partial_context.h"
#include "local_route_guard.h"
#include "local_index_rebuild.h"
#include "local_refresh_session.h"
#include "local_edit_index.h"
#include <array>
#include <chrono>
#include <cstdlib>
#include <future>
#include <thread>
#include <regex>
#include <uv.h>

namespace shin::observer {
std::optional<RefreshCpu> RefreshCpu::sample() noexcept {
    uv_rusage_t usage{};
    if (uv_getrusage(&usage) != 0) return {};
    const auto ms = [](const uv_timeval_t& t) { return t.tv_sec * 1000.0 + t.tv_usec / 1000.0; };
    return RefreshCpu{ms(usage.ru_utime), ms(usage.ru_stime)};
}

namespace {
namespace core = shin::context;

bool overlaps(const fs::path& a, const fs::path& b) {
    const auto [left, right] = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
    return left == a.end() || right == b.end();
}

template<class Invoke> Json core_result(Invoke&& invoke) {
    // Core's CLI adapter is already used by ready; keep stream capture scoped
    // to this one-shot, single-threaded frontend, never a Server handler.
    std::ostringstream output;
    auto* previous = std::cout.rdbuf(output.rdbuf());
    int code = -1;
    try { code = invoke(); }
    catch (...) { std::cout.rdbuf(previous); throw; }
    std::cout.rdbuf(previous);
    auto result = core::parse_json_text(output.str(), "native command result");
    if (!result.is_object() || !result.contains("ok") || !result.at("ok").is_boolean() ||
        result.at("ok").get<bool>() != (code == 0))
        throw Error("native-result-invalid", "Native command result is inconsistent.");
    return result;
}

void add_doctor_notices(Json& result, const Json& doctor) {
    result["documentation_warnings"] = doctor.at("counts").at("broken_links");
}

void copy_bootstrap_notices(Json& result, const Json& readiness) {
    result["documentation_warnings"] = readiness.value("documentation_warnings", Json(0));
}

struct SourceWatch {
    std::shared_ptr<LocalChanges> changes;
    std::uint64_t epoch = 0;

    bool unchanged() const {
        return changes && changes->healthy() && changes->sequence() == epoch;
    }

    std::function<bool()> hint() const {
        if (!changes) return {};
        return [watch = *this] {
            return watch.changes->membership_since(watch.epoch) == LocalChanges::Membership::quiet;
        };
    }
};

SourceWatch watch_sources(const core::RuntimeOptions& options);
std::function<bool()> source_membership_observation(const core::RuntimeOptions& options) {
    return watch_sources(options).hint();
}

// One candidate only. A slow drain can defer the first hint, but it must
// never supply one. Only the independent opening audit establishes a baseline.
struct ValidationObservation {
    using Membership = LocalChanges::Membership;
    const SourceWatch& source;
    const LocalRefreshSession* attempt;
    unsigned timeouts = 0, pending = 0, confirmed = 0, changed = 0, unavailable = 0;
    unsigned peer_busy = 0, peer_changed = 0;

    Membership probe(LocalChanges::DrainBudget budget = LocalChanges::DrainBudget::full) {
        const auto state = source.changes ? source.changes->membership_since(source.epoch, budget) : Membership::unavailable;
        switch (state) {
        case Membership::quiet: break;
        case Membership::changed: ++changed; break;
        case Membership::unavailable: ++unavailable; break;
        case Membership::timed_out: ++timeouts; break;
        case Membership::pending: ++pending; break;
        }
        return state;
    }

    bool can_open_audit() {
        const auto state = probe();
        // start_refresh reads and compares the full inventory without any
        // event shortcut. A busy watch may recover during that read.
        return state == Membership::quiet || state == Membership::pending || state == Membership::timed_out;
    }

    bool quiet() {
        const auto state = probe();
        if (state != Membership::pending) return state == Membership::quiet;
        // An earlier call is still draining. Spend this call's single
        // wait on the independent watch that predates the opening read.
        if (!attempt) return false;
        const auto peer = attempt->confirm_sources();
        if (peer == Membership::timed_out || peer == Membership::pending) ++peer_busy;
        if (peer == Membership::changed) ++peer_changed;
        if (peer != Membership::quiet || !source.unchanged()) return false;
        ++confirmed;
        return true;
    }

    void record(Json& work) const {
        if (timeouts) work["validation_drain_timeouts"] = timeouts;
        if (pending) work["validation_drain_pending"] = pending;
        if (confirmed) work["validation_peer_checks"] = confirmed;
        if (peer_busy) work["validation_peer_busy"] = peer_busy;
        if (peer_changed) work["validation_peer_changed"] = peer_changed;
        if (changed) work["validation_source_events"] = changed;
        if (unavailable) work["validation_watch_unavailable"] = unavailable;
    }
};

Json bootstrap_readiness(const core::RuntimeOptions& input_options,
                         const std::function<void(const std::string&)>& progress = {},
                         std::unique_ptr<core::AuditedWorktree>* closed = nullptr,
                         std::uint64_t initial_generations = core::generation_execution_count()) {
    auto options = input_options;
    options.generation_admission.reset();
    if (!closed) options.validation_generation = std::make_shared<core::ValidationGeneration>(options);
    Json freshness_ms;
    Json result = {{"ok", false}, {"scope", "local-integrity-and-currentness"},
                   {"project_quality", options.profile.automatic_project_files ? "automatic" : "not-configured"}, {"local_link_policy", "diagnostic"}, {"gates", Json::array()}};
    try {
        const auto lock = core::lock_index_for_read(options.out_root);
        auto add = [&](const char* name, auto&& invoke) {
            refresh_progress(progress, (std::string("validation-") + name).c_str());
            if (options.validation_checkpoint) options.validation_checkpoint();
            const auto started = core::SteadyClock::now();
            auto detail = core_result(invoke);
            const bool ok = local_gate_ready(true, name, detail);
            if (std::string_view(name) == "doctor")
                add_doctor_notices(result, detail);
            // Use the same gate envelope as canonical validation so bounded
            // diagnostics retain real bootstrap failures rather than empty gates.
            result["gates"].push_back({{"id", name}, {"status", ok ? "passed" : "failed"},
                {"result", std::move(detail)}, {"attempted", true}, {"elapsed_ms", core::elapsed_ms_since(started)}});
            return ok;
        };
        bool ok = add("profile-check", [&] { return core::run_profile_check(options, {"--strict"}); });
        ok = add("check", [&] { return core::run_check(options); }) && ok;
        ok = add("doctor", [&] { return core::run_doctor(options, {"--strict"}); }) && ok;
        ok = add("vacuum", [&] { return core::run_vacuum(options, {"--strict"}); }) && ok;
        refresh_progress(progress, "validation-freshness");
        const auto checkpoint = core::SteadyClock::now();
        if (options.validation_checkpoint) options.validation_checkpoint();
        const auto comparison = core::SteadyClock::now();
        const auto freshness = core::assess_index_freshness(options, true);
        freshness_ms = {{"checkpoint", std::chrono::duration<double, std::milli>(comparison - checkpoint).count()},
                        {"comparison", core::elapsed_ms_since(comparison)}};
        result["freshness"] = core::index_freshness_json(freshness);
        if (closed) *closed = options.validation_generation->finish_refresh(options);
        result["ok"] = ok && freshness.current;
    } catch (const core::CliError& error) {
        if (options.validation_checkpoint && error.code() == "file-changed-during-verification") throw;
        result["error"] = {{"code", error.code()}, {"message", error.what()}};
        result["gates"].push_back({{"id", "bootstrap"}, {"status", "failed"}, {"error", result.at("error")}});
    }
    result["preparation"] = options.validation_generation->metrics();
    if (freshness_ms.is_object()) {
        auto& preparation = result["preparation"];
        if (preparation.contains("closing_ms")) freshness_ms.update(preparation.at("closing_ms"));
        preparation["freshness_ms"] = std::move(freshness_ms);
    }
    result["preparation"]["generation_runs"] = core::generation_execution_count() - initial_generations;
    return result;
}

// Only an independent closing byte pass can transfer its audit to admission.
// Without it the original full inventory and output verification still runs.
std::shared_ptr<const core::GenerationAdmission> admit_validation(
    const core::RuntimeOptions& options, const Config& config, const std::string& before,
    const std::function<bool()>& membership, std::unique_ptr<core::AuditedWorktree> closed) {
    // Without a transferable inventory we read every input again. Collect
    // the audit on that independent pass too: a verified automatic project
    // needs its own identity even when the optional monitor was unavailable.
    if (!closed) return core::GenerationAdmission::reuse(
        options, before, nullptr, membership, options.profile.automatic_project_files);
    const auto lock = core::lock_index_for_read(options.out_root);
    const auto snapshot = core::load_refresh_snapshot(options.out_root, config.max_snapshot_bytes, config.max_file_bytes);
    return core::GenerationAdmission::reuse(options, before, &snapshot, membership, true, std::move(closed));
}

struct PublishedQualification {
    // Returned only after publication, cache transfer and the source/authority
    // fences complete. There is no separate, potentially inconsistent cache flag.
    std::shared_ptr<const core::GenerationAdmission> admission;
    Json validation;
    Json work;
    CurrentObservation observation;
};

PublishedQualification publish_refreshed(const core::RuntimeOptions& options, const Config& config, const fs::path& workspace,
                       const fs::path& home, const std::string& expected_worktree,
                       const std::function<void()>& verify_authority, LocalPublication* grant = nullptr,
                       const std::optional<SnapshotRepairBase>& repair = {},
                       const std::function<void()>& accept_revision = {},
                       const std::function<void(const std::string&)>& progress = {},
                       const std::string& marker = {}, const Json& previous = nullptr,
                       std::unique_ptr<core::AuditedWorktree> expected = {},
                       const LocalRefreshSession* attempt = nullptr, SourceWatch source_watch = {},
                       std::unique_ptr<core::CandidateReads> candidate_reads = {}) {
    refresh_progress(progress, "observation");
    // Only a complete, live observation from this tick can seed the expected
    // inventory. Generation independently re-reads and compares it below.
    const auto inventory = expected ? std::move(expected->inventory) : core::observe_worktree(options);
    expected.reset();
    if (!core::worktree_observation_complete(inventory))
        throw Error("refresh-incomplete-source", "Incomplete source observation cannot replace the active index.");
    if (core::worktree_id(options, inventory) != expected_worktree)
        throw Error("refresh-superseded", "Source changed after the coalesced observation.");
    std::uintmax_t source_bytes = 0;
    inventory.for_each_file([&](const auto& entry, const core::WorktreeSourceState* document) {
        const auto& file = entry.second;
        if (document && (document->byte_count != file.byte_count || document->content_hash != file.content_hash ||
                         document->metadata != file.metadata))
            core::throw_source_changed_during_verification("verify-source-metadata");
        if (file.byte_count > config.max_snapshot_bytes - source_bytes)
            throw Error("refresh-source-budget", "Source exceeds the bounded local refresh budget.");
        source_bytes += file.byte_count;
    });
    const auto output_identity = directory_identity(options.out_root, true);
    std::string base;
    {
        const auto lock = core::lock_index_for_read(options.out_root);
        if (repair) {
            if (inspect_snapshot_repair(config, repair->snapshot) != *repair)
                throw Error("refresh-base-changed", "Damaged publication changed before preparation.");
            base = repair->snapshot;
        } else {
            const bool seed = !grant && previous.is_object() && options.incremental_sources;
            auto published = core::load_refresh_snapshot(options.out_root, config.max_snapshot_bytes,
                                                         config.max_file_bytes, {}, seed);
            base = published.snapshot_id;
            if (seed && previous.at("snapshot_id") == base &&
                previous.at("manifest_sha256") == digest(published.manifest_content()))
                core::SourceDiscoveryIndex::seed_update(options, config.state_dir / "source-cache", base,
                                                        previous.at("source_image_seal"), &published);
        }
    }
    LocalStorageReservation storage(home, options.out_root, 2 * config.max_snapshot_bytes + 512ULL * 1024 * 1024,
                                    {}, grant ? StorageUse::exclusive : StorageUse::private_refresh);
    RefreshCandidate candidate(workspace);
    const bool incremental = !grant && !repair && options.incremental_sources && options.incremental_sources->seed;
#ifdef __APPLE__
    if (incremental) {
        const auto lock = core::lock_index_for_read(options.out_root);
        options.incremental_sources->share_segments(options.out_root, candidate.path);
    }
#endif
    shin::generated_io::StagingReuse staged;
    auto prepared_options = options;
    prepared_options.out_root = candidate.path;
    const auto source_fence = [&] { core::require_worktree_stable(options, inventory); };
    // Count the first bounded drain even if it times out before staging.
    // A pending drain cannot authorize reuse or admit the candidate.
    ValidationObservation validation{source_watch, nullptr};
    refresh_progress(progress, "candidate-build");
    std::size_t saved_reads = 0;
    unsigned staging_probes = 0;
    {
        prepare_with_source_fence(verify_authority, source_fence, [&] {
            core::CandidateReadProvider supply;
            if (candidate_reads && incremental && source_watch.unchanged()) {
                supply = stage_candidate_reads(*candidate_reads, *source_watch.changes, source_watch.epoch,
                    [&](LocalChanges::DrainBudget budget) {
                        ++staging_probes;
                        return validation.probe(budget);
                    });
            }
            if (!supply) candidate_reads.reset();
            // Only the private candidate can see incomplete output. Each
            // clone is patched against this rendering in full. Never keep
            // the active publication locked during extraction or encoding.
            shin::generated_io::publish_staged_snapshot(candidate.path, core::kGeneratedDir, [&](const fs::path& stage) {
                std::uintmax_t total = 0;
                core::generate_candidate_files(options.profile, options.root, options.incremental_sources.get(), supply,
                    [&](const std::string& path, const std::string& bytes) {
                        if (bytes.size() > config.max_file_bytes || bytes.size() > config.max_snapshot_bytes - total)
                            throw Error("refresh-output-budget", "Candidate exceeds the local publication budget.");
                        total += bytes.size();
                        const auto lock = incremental ? core::lock_index_for_read(options.out_root) : nullptr;
                        const auto matched = shin::generated_io::stage_generated_file(
                            stage, core::kGeneratedDir, path, bytes, incremental ? options.out_root : fs::path{});
                        staged.bytes += matched.bytes;
                        staged.files += matched.files;
                    });
            });
        });
        if (candidate_reads) saved_reads = candidate_reads->reused_files;
        candidate_reads.reset();
    }
    // Keep the subscription and its original epoch across staging, never the
    // observation lock or its verdict. The opening audit still reads all inputs.
    // A queued change is caught by the drain below, even after this cheap check.
    const bool reuse_watch = incremental && source_watch.unchanged();
    if (!grant && !reuse_watch) {
        source_watch = {};
        source_watch = watch_sources(options);
    }
    refresh_progress(progress, "candidate-inputs");
    const auto cpu_start = RefreshCpu::sample();
    std::vector<std::string> validation_args{"--strict", "--summary"};
    if (grant && !marker.empty()) {
        validation_args.push_back("--marker");
        validation_args.push_back(marker);
    }
    const auto observed = source_watch.hint();
    const bool audit_inventory = incremental && options.profile.automatic_project_files && validation.can_open_audit();
    std::unique_ptr<core::AuditedWorktree> closed;
    const auto initial_generations = core::generation_execution_count();
    const auto before_validation = prepare_with_source_fence(verify_authority, source_fence, [&] {
        if (!audit_inventory) return core::generation_fingerprint(prepared_options, &inventory);
        prepared_options.validation_generation = core::ValidationGeneration::for_refresh(
            prepared_options, [&validation] { return validation.quiet(); });
        auto fingerprint = prepared_options.validation_generation->start_refresh(prepared_options, inventory);
        validation.attempt = attempt;
        return fingerprint;
    });
    if (!grant) {
        // Without a watch even the first gate needs a live comparison to
        // the staged inventory. Regenerating against a later edit is wasted work.
        prepared_options.validation_checkpoint = [&] {
            verify_authority();
            if (!observed || !validation.quiet()) source_fence();
        };
    }
    const auto cpu = RefreshCpu::since(cpu_start);
    refresh_progress(progress, "candidate-validation");
    auto checked = prepare_with_source_fence(verify_authority, source_fence, [&] {
        return grant ? core_result([&] { return validate_refresh_candidate(prepared_options, config.profile_dir,
                           validation_args, verify_authority, source_fence, progress); }) :
                       bootstrap_readiness(prepared_options, progress, audit_inventory ? &closed : nullptr, initial_generations);
    });
    prepared_options.validation_checkpoint = {};
    prepared_options.validation_generation.reset();
    if (incremental) options.incremental_sources->release_segments();
    if (!local_retrieval_ready(checked)) {
        // A verdict on moving input is not a stable quality rejection. Authority
        // changes still take precedence over retryable source observation races.
        verify_authority();
        core::require_worktree_stable(options, inventory);
        throw Error("refresh-validation-failed", "Candidate validation failed; the previous index is preserved.",
                    validation_diagnostic(checked));
    }
    refresh_progress(progress, "validation-generation");
    const bool audited_candidate = closed && validation.attempt;
    prepared_options.generation_admission = admit_validation(
        prepared_options, config, before_validation, observed, std::move(closed));
    if (!prepared_options.generation_admission)
        throw Error("qualification-inputs-changed", "Candidate dependencies changed during strict validation.");
    refresh_progress(progress, grant ? "candidate-source-cache" : "source-cache");
    std::unique_ptr<core::SourceDiscoveryIndex> prepared_source_index;
    ValidationObservation cache_watch{source_watch, validation.attempt};
    prepare_with_source_fence(verify_authority, source_fence, [&] {
        std::function<bool()> membership;
        if (audited_candidate) membership = [&cache_watch] { return cache_watch.quiet(); };
        prepared_source_index = std::make_unique<core::SourceDiscoveryIndex>(
            prepared_options, fs::path{}, nullptr, membership);
    });
    core::require_worktree_stable(options, inventory);
    verify_authority();
    // Normal publishers share this writer lock. Readers remain on the old
    // generation during preparation; publish_snapshot owns the short index lock.
    refresh_progress(progress, "publication");
    shin::generated_io::IndexLock writer(options.out_root, shin::generated_io::LockMode::exclusive,
                                         shin::generated_io::LockTarget::writer, grant ? grant->token() : "");
    {
        const auto lock = core::lock_index_for_read(options.out_root);
        if (directory_identity(options.out_root, true) != output_identity ||
            (repair ? inspect_snapshot_repair(config, base) != *repair :
                core::load_refresh_snapshot(options.out_root, config.max_snapshot_bytes, config.max_file_bytes).snapshot_id != base))
            throw Error("refresh-base-changed", "The active generation changed during preparation.");
    }
    verify_authority();
    const auto source_lock = core::lock_index_for_read(candidate.path);
    const auto candidate_snapshot = core::load_refresh_snapshot(candidate.path, config.max_snapshot_bytes, config.max_file_bytes).snapshot_id;
    const auto cloned = prepared_options.generation_admission->publish_staged_copy(prepared_options, options, [&] {
        source_fence();
        verify_authority();
        if (accept_revision) accept_revision();
        if (grant) grant->preparing(base, candidate_snapshot,
            accept_revision && grant->approved_profile_hash() != options.profile.config_hash ? options.profile.config_hash : "");
    }, incremental);
    if (grant) grant->committed(candidate_snapshot);
    // Transfer only the exact validated byte/dependency closure. The destination
    // remains protected by its writer fence; neither this proof nor its hash grants rights.
    auto destination_lock = core::lock_index_for_read(options.out_root);
    core::PublicationObservation closing_read;
    auto admission = prepare_with_source_fence(verify_authority, source_fence, [&] {
        const auto cache = grant ? workspace / "source-cache" : config.state_dir / "source-cache";
        if (incremental) {
            refresh_progress(progress, "source-cache-transfer");
            return prepared_source_index->persist_published_copy(options, candidate_snapshot,
                {config.max_snapshot_bytes, config.max_file_bytes}, cache, closing_read);
        }
        if (core::load_refresh_snapshot(options.out_root, config.max_snapshot_bytes, config.max_file_bytes).snapshot_id != candidate_snapshot)
            throw Error("query-snapshot-changed", "Published head differs from its strictly validated candidate.");
        auto published_options = options;
        published_options.generation_admission = prepared_options.generation_admission->published_copy(prepared_options, options);
        refresh_progress(progress, "source-cache-transfer");
        prepared_source_index->persist_published_cache(published_options, cache);
        return published_options.generation_admission;
    });
    const auto metrics = prepared_source_index->preparation_metrics();
    Json work{{"candidate_reused_files", staged.files}, {"candidate_reused_bytes", staged.bytes},
        {"candidate_saved_reads", saved_reads},
        {"publication_cloned_files", cloned}, {"source_files", metrics.at("files")}, {"source_bytes", metrics.at("source_bytes")},
        {"source_chunks", metrics.at("chunks")}, {"source_cache_builds", metrics.at("index_builds")},
        {"source_reused_files", metrics.at("reused_files")}, {"source_reused_chunks", metrics.at("reused_chunks")},
        {"source_reused_extractions", metrics.at("reused_extractions")},
        {"source_reused_documents", metrics.at("reused_documents")},
        {"source_read_scan_ms", metrics.at("read_scan_ms")}, {"source_chunking_ms", metrics.at("chunking_ms")},
        {"source_index_ms", metrics.at("sql_index_ms")}, {"source_persist_ms", metrics.at("persist_ms")}};
    if (staging_probes == 2) work["candidate_drain_retried"] = true;
    validation.record(work);
    if (cpu) {
        work["input_user_ms"] = cpu->user_ms;
        work["input_system_ms"] = cpu->system_ms;
    }
    if (checked.contains("preparation") && checked.at("preparation").contains("candidate_inputs"))
        work.update(checked.at("preparation").at("candidate_inputs"));
    if (checked.contains("preparation") && checked.at("preparation").contains("freshness_ms"))
        work["validation_freshness_ms"] = checked.at("preparation").at("freshness_ms");
    if (reuse_watch) work["validation_watch_reused"] = true;
    if (cache_watch.confirmed) work["source_peer_checks"] = cache_watch.confirmed;
    if (cache_watch.peer_busy) work["source_peer_busy"] = cache_watch.peer_busy;
    if (cache_watch.peer_changed) work["source_peer_changed"] = cache_watch.peer_changed;
    if (const auto& segments = options.incremental_sources) {
        work["retained_source_segments"] = segments->retained_segments;
        work["reused_binding_segments"] = segments->reused_bindings;
        work["retained_source_descriptors"] = segments->retained_descriptors;
        work["reused_fact_segments"] = segments->reused_fact_segments;
        work["reused_fact_rows"] = segments->reused_fact_rows;
        work["reused_fact_bytes"] = segments->reused_fact_bytes;
        work["copied_term_records"] = segments->copied_postings;
        work["retained_term_records"] = segments->retained_term_records;
        work["retained_term_bytes"] = segments->retained_term_bytes;
        work["remapped_fact_postings"] = segments->remapped_postings;
    }
    for (const auto* key : {"cache_update_bytes", "cache_retained_bytes", "freshness_ms", "membership_ms",
                            "membership_walks", "inputs_ms", "outputs_ms", "terminology_ms", "routing_ms",
                            "transfer_ms", "transfer_load_ms", "transfer_bind_ms", "transfer_joint_bytes",
                            "transfer_verify_ms", "transfer_before_ms", "transfer_after_ms",
                            "transfer_snapshot_ms", "transfer_inputs_ms", "transfer_walks",
                            "transfer_source_read_ms", "transfer_artifact_read_ms", "transfer_mixed_read_ms"})
        work[std::string("source_") + key] = metrics.at(key);
    for (const auto* key : {"generation_runs", "reuses", "full_passes", "verified_source_files", "verified_source_bytes"})
        if (checked.contains("preparation")) work[std::string("validation_") + key] = checked.at("preparation").at(key);
    if (checked.contains("preparation"))
        work["validation_metadata_only_files"] = checked.at("preparation").value("metadata_only_files", 0ULL);
    for (const auto& gate : checked.value("gates", Json::array()))
        if (gate.value("attempted", false) && gate.contains("elapsed_ms"))
            work["validation_" + gate.at("id").get<std::string>() + "_ms"] = gate.at("elapsed_ms");
    verify_authority();
    remember_index_generation(workspace, candidate_snapshot);
    CurrentObservation observation;
    if (closing_read.sources && observed && observed()) {
        observation.membership = observed;
        observation.transfer = std::make_unique<CurrentObservation::Transfer>(
            std::move(destination_lock), admission, std::move(closing_read));
    }
    return PublishedQualification{std::move(admission), std::move(checked), std::move(work), std::move(observation)};
}

void prepare_source_cache(const core::RuntimeOptions& options, const fs::path& directory,
                          const std::optional<core::SnapshotLoadLimits>& fresh_kit) {
    if (fresh_kit) {
        // Recreate even a byte-identical cache: an unchanged source/snapshot is
        // not evidence that a previous kit applied today's analysis rules.
        core::SourceDiscoveryIndex prepared(options, {}, options.generation_admission.get());
        prepared.persist_prepared_cache(directory, *fresh_kit);
    } else {
        core::SourceDiscoveryIndex prepared(options, directory, options.generation_admission.get());
    }
}

struct SourceCachePreparation {
    fs::path directory;
    std::optional<core::SnapshotLoadLimits> fresh_kit;
    const PublishedQualification* published = nullptr;
};

struct CompletionFences {
    std::function<void()> authority;
    std::function<void()> source;
    std::function<void()> after_cache;
};

struct ExpectedGeneration {
    std::string snapshot;
    const char* mismatch_message;
};

// Finish the cache/currentness sequence on the caller's held publication lock.
// Each route supplies its existing authority fences. Saving a binding, enabling
// publication and recording qualification remain separate authority decisions.
std::string complete_generation_preparation(const core::RuntimeOptions& options,
        const SourceCachePreparation& cache, const CompletionFences& fences = {},
        const std::optional<ExpectedGeneration>& expected = {}) {
    prepare_with_source_fence([&] { if (fences.authority) fences.authority(); },
        [&] { if (fences.source) fences.source(); }, [&] {
            if (!cache.published) prepare_source_cache(options, cache.directory, cache.fresh_kit);
        });
    if (fences.after_cache) fences.after_cache();
    const auto freshness = core::assess_index_freshness(options, true);
    core::require_current_index_or_throw(freshness);
    if (expected && expected->snapshot != freshness.snapshot_id)
        throw Error("query-snapshot-changed", expected->mismatch_message);
    return freshness.snapshot_id;
}

bool source_generation_current(const fs::path& workspace, const fs::path& index, const std::string& prepared) {
    if (current_index_generation(workspace, prepared)) return true;
    if (!current_index_generation(workspace)) return false;
    // An interrupted receipt can lag an already published current generation.
    // A rollback can instead restore an older generation. Compare the manifest
    // identity without decoding its historical data; normal readers still run
    // all integrity, source and safety checks. The ordinary idle path stays tiny.
    const auto manifest = index / core::kGeneratedDir / "manifest.json";
    if (!present(manifest)) return false;
    const auto publication = core::lock_index_for_read(index);
    return current_index_generation(workspace,
        core::fnv1a64(read_text(manifest, 256U * 1024U * 1024U, false)));
}

void verify_binding(const Json& binding, const fs::path& root, const std::string& identity,
                    const fs::path& workspace, const std::string& origin = {}, bool check_registry = true) {
    std::set<std::string> fields = {"schema_version", "root", "root_identity", "workspace_identity",
        "profile_dir", "profile_config_hash", "core_version", "generator_version", "prepared_snapshot"};
    if (binding.contains("source_selection")) {
        fields.insert("source_selection");
        fields.insert("source_kit");
        if (binding.at("source_selection") != "automatic-project-files")
            throw Error("binding-invalid", "Unknown managed source selection.");
    }
    if (!origin.empty()) {
        fields.insert("enrollment_key");
        fields.insert("data_identity");
        if (binding.value("enrollment_key", "") != origin ||
            binding.value("data_identity", "") != directory_identity(workspace / "automatic", true))
            throw Error("binding-identity-changed", "Private preparation belongs to another enrollment or directory.");
    }
    if (!binding.is_object() || binding.size() != fields.size())
        throw Error("binding-invalid", "Local binding schema is invalid; preserve it for review.");
    for (const auto& key : fields)
        if (!binding.contains(key) || !binding.at(key).is_string())
            throw Error("binding-invalid", "Local binding fields are invalid.");
    if (!source_engine_identity(binding.at("core_version")))
        throw Error("refresh-engine-changed", "Project engine identity is malformed; preserve its binding for review.");
    if (binding.at("schema_version") != "shin.local-project-binding.v1" ||
        binding.at("root") != root.string() || binding.at("root_identity") != identity ||
        binding.at("workspace_identity") != directory_identity(workspace, true))
        throw Error("binding-identity-changed", "Project directory or private binding identity changed.");
    const fs::path registry = binding.at("profile_dir").get<std::string>();
    if (!registry.is_absolute() || registry.lexically_normal() != registry || (check_registry && package_profile_registry(registry) != registry))
        throw Error("binding-invalid", "Bound profile registry is not an existing canonical directory.");
}

Json observer_configuration(const fs::path& workspace, const fs::path& root, const fs::path& registry) {
    const auto id = digest(root.string()).substr(0, 48);
    return {{"schema_version", "shin.observer-config.v2"}, {"observer_id", "observer-" + id},
        {"source_host_id", "offline-local"}, {"project_id", "project-" + id}, {"workspace_id", "workspace-" + id},
        {"root", root.string()}, {"profile", "generic-source"}, {"profile_dir", registry.string()},
        {"out_dir", (workspace / "index").string()}, {"state_dir", (workspace / "observer").string()},
        {"poll_interval_ms", 1000}, {"max_snapshot_bytes", 256U * 1024U * 1024U},
        {"max_file_bytes", 256U * 1024U * 1024U},
        {"outbox", {{"enabled", false}, {"max_entries", 128}, {"max_bytes", 192 * 1024}}}};
}

bool matches_bootstrap_configuration(const Json& document, const Json& expected, bool fresh_kit = false) {
    if (document == expected) return true;
    if (!fresh_kit || !document.is_object()) return false;
    // The kit owns bootstrap operational defaults. Only their values may be
    // replaced; project paths, identity and offline authority stay pinned.
    auto identity = document;
    for (const auto* field : {"poll_interval_ms", "max_snapshot_bytes", "max_file_bytes"})
        if (identity.contains(field)) identity[field] = expected.at(field);
    return identity == expected;
}

void add_query_context(LocalContextDelivery& delivery, const core::RuntimeOptions& options, const Config& config,
                       const std::string& query, const fs::path& cache = {}) {
    const auto started = core::SteadyClock::now();
    auto brief = core_result([&] { return core::run_brief(options,
        {"--projection", "compact", "--limit", "4", "--require-current", "--", query}); });
    const auto source = query_source(config, query, true, cache, options.generation_admission);
    const auto snapshot = source.at("source_context").at("snapshot_id");
    const auto freshness = core::assess_index_freshness(options, true);
    core::require_current_index_or_throw(freshness);
    if (brief.at("snapshot_id") != snapshot || freshness.snapshot_id != snapshot.get<std::string>())
        throw Error("query-snapshot-changed", "Publication changed during the query.");
    delivery.query(std::move(brief), source.at("source_context"), core::source_discovery_scope(options.profile));
    delivery.summarize(core::elapsed_ms_since(started));
}

void add_followup_context(LocalContextDelivery& delivery, const Config& config, const LocalProjectRequest& request,
                          const core::RuntimeOptions& options,
                          const Json& prepared_snapshot) {
    if (request.snapshot != prepared_snapshot.get<std::string>())
        throw Error("source-snapshot-mismatch", "Follow-up must use the current prepared snapshot returned by query.");
    if (request.command == "inspect") {
        const auto source = inspect_source(config, request.path, request.snapshot, options.generation_admission,
                                           request.inspect_symbol, request.inspect_cursor, request.inspect_analysis);
        delivery.followup(source.at("source_inspection"));
    } else {
        const auto source = read_source(config, source_read_selection(request).dump(), options.generation_admission);
        delivery.followup(source.at("source_read"), request.source_range);
    }
}

bool attached_binding(const std::optional<Json>& binding) {
    return binding && binding->is_object() &&
           binding->value("schema_version", Json(nullptr)) == "shin.local-route-binding.v1";
}

void require_route_separation(const Config& config, const fs::path& file,
                              const fs::path& root, const fs::path& home) {
    if (config.root != root) throw Error("route-root-mismatch", "Observer configuration belongs to another project root.");
    for (const auto& path : {config.profile_dir, config.out_dir, config.state_dir, file})
        if (overlaps(home, path)) throw Error("unsafe-home", "CLI state must be separate from every canonical route path.");
}

Json marker_identity(const Json& document) {
    return {{"project_id", document.at("project").at("id")},
        {"root_policy", document.at("project").at("rootPolicy")},
        {"profile", document.at("profile")}, {"index", document.at("index")},
        {"agent", document.at("agent")}, {"quality_gates", document.at("qualityGates")}};
}

std::string marker_route_key(Json binding) {
    for (const auto* key : {"prepared_snapshot", "core_version", "generator_version"}) binding.erase(key);
    return digest(binding.dump());
}

bool configuration_approved(const fs::path& workspace, const Json& binding, const std::string& hash,
                            bool allow_empty = false) {
    if (binding.at("observer_config_hash") == hash) return true;
    const auto directory = workspace / "config-policy";
    if (!present(directory)) return false;
    StateStore reader(directory, false);
    const auto saved = reader.load();
    if (!saved && allow_empty) {
        for (const auto& entry : fs::directory_iterator(directory))
            if (entry.path().filename() != "observer.lock" && entry.path().filename() != "state.pending")
                throw Error("config-identity-conflict", "Uncommitted configuration approval contains unowned entries.");
        return false;
    }
    if (!saved || !saved->is_object() || saved->size() != 3 ||
        saved->value("schema_version", Json(nullptr)) != "shin.local-config-policy.v1" ||
        saved->value("route_key", Json(nullptr)) != marker_route_key(binding) ||
        !saved->contains("approved_config_hash") || !saved->at("approved_config_hash").is_string())
        throw Error("config-identity-conflict", "Configuration approval is not bound to this route.");
    const auto approved = saved->at("approved_config_hash").get<std::string>();
    if (approved.size() != 64 || approved.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw Error("config-identity-conflict", "Configuration approval revision is invalid.");
    return approved == hash;
}

void verify_marker_identity(const fs::path& workspace, const Json& binding, const std::string& text,
                            bool capture_original) {
    const auto identity = marker_identity(parse_json(text));
    const auto directory = workspace / "marker-policy";
    const auto key = marker_route_key(binding);
    std::optional<Json> saved;
    if (present(directory)) {
        StateStore reader(directory, false);
        saved = reader.load();
        if (saved && (!saved->is_object() || saved->size() != 4 ||
            saved->value("schema_version", Json(nullptr)) != "shin.local-marker-policy.v1" ||
            saved->value("route_key", Json(nullptr)) != key ||
            saved->value("original_marker_hash", Json(nullptr)) != binding.at("marker_hash")))
            throw Error("marker-identity-conflict", "Original marker policy is not bound to this route.");
        if (!saved) for (const auto& entry : fs::directory_iterator(directory))
            if (entry.path().filename() != "observer.lock" && entry.path().filename() != "state.pending")
                throw Error("marker-identity-conflict", "Uncommitted marker policy contains unowned entries.");
    }
    if (saved) {
        if (saved->at("identity") != identity)
            throw Error("marker-identity-conflict", "Marker project, profile, index, entry or gates changed.");
        return;
    }
    // Old bindings contain only a hash, not the original marker's identity.
    // Capture it only from matching original bytes; never infer it from a revision.
    if (!capture_original || binding.at("marker_hash") != digest(text))
        throw Error("marker-identity-unavailable", "Approve or reconnect the unchanged original marker before revising it.");
    ensure_private_directory(directory);
    StateStore writer(directory, true);
    writer.recover_pending();
    if (writer.load()) throw Error("marker-identity-conflict", "Marker policy changed during capture.");
    writer.save({{"schema_version", "shin.local-marker-policy.v1"}, {"route_key", key},
        {"original_marker_hash", binding.at("marker_hash")}, {"identity", identity}});
}


bool damaged_derived_content(const Error& error) {
    // StateStore has already checked ownership, links and bounds before these
    // content errors. Never reinterpret an unsafe path or I/O failure as a miss.
    return error.code == "invalid-json" || error.code == "json-too-large" || error.code == "state-too-large";
}

std::optional<Json> load_qualification(const fs::path& workspace) {
    const auto directory = workspace / "qualification";
    if (!present(directory)) return std::nullopt;
    StateStore cache(directory, false);
    auto saved = cache.load();
    if (!saved) return std::nullopt;
    const auto hex = [](const Json& value, std::size_t size) {
        return value.is_string() && value.get_ref<const std::string&>().size() == size &&
            value.get_ref<const std::string&>().find_first_not_of("0123456789abcdef") == std::string::npos;
    };
    if (!saved->is_object() || saved->size() != 9u + saved->contains("source_image_seal") ||
        (saved->contains("source_image_seal") && !hex(saved->at("source_image_seal"), 64)) ||
        saved->value("schema_version", Json(nullptr)) != "shin.local-qualification.v3" ||
        saved->value("policy", Json(nullptr)) != "verified-generation-live-safety-v3" ||
        !saved->contains("generation_fingerprint") || !saved->at("generation_fingerprint").is_string() ||
        !saved->at("generation_fingerprint").get_ref<const std::string&>().starts_with("fnv1a64:") ||
        !hex(saved->at("generation_fingerprint").get<std::string>().substr(8), 16) ||
        !saved->contains("key") || !hex(saved->at("key"), 64) ||
        !saved->contains("snapshot_id") || !saved->at("snapshot_id").is_string() ||
        saved->at("snapshot_id").get_ref<const std::string&>().size() != 24 ||
        !saved->at("snapshot_id").get_ref<const std::string&>().starts_with("fnv1a64:") ||
        !hex(saved->at("snapshot_id").get<std::string>().substr(8), 16) ||
        !saved->contains("manifest_sha256") || !hex(saved->at("manifest_sha256"), 64) ||
        !saved->contains("qualified_at_ms") || !saved->at("qualified_at_ms").is_number_integer() ||
        saved->at("qualified_at_ms") <= 0 ||
        !saved->contains("quality_warning") ||
        !(saved->at("quality_warning").is_null() || (saved->at("quality_warning").is_object() &&
          saved->at("quality_warning").value("state", Json()) == "degraded" && saved->at("quality_warning").dump().size() <= 8192)) ||
        !saved->contains("resource") || !saved->at("resource").is_object() ||
        saved->at("resource").size() != 3 || saved->at("resource").dump().size() > 8192)
        throw Error("qualification-invalid", "Stored quality qualification must be recomputed.");
    const auto& resource = saved->at("resource");
    const auto& quality = saved->at("quality_warning");
    if (!quality.is_null() && (quality.size() != 2 || !quality.contains("diagnostic") ||
        !quality.at("diagnostic").is_object() || bounded_validation_diagnostic(quality.at("diagnostic")) != quality.at("diagnostic")))
        throw Error("qualification-invalid", "Stored quality diagnostics are invalid.");
    if (!resource.contains("resource_check") || !resource.at("resource_check").is_object() ||
        !resource.contains("warnings") || !resource.at("warnings").is_array() || resource.at("warnings").size() > 8 ||
        !resource.contains("warning_budget") || !resource.at("warning_budget").is_object())
        throw Error("qualification-invalid", "Stored resource diagnostics are invalid.");
    return saved;
}

SourceWatch watch_sources(const core::RuntimeOptions& options) {
    try {
        if (!local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) return {};
        auto policy = options;
        policy.incremental_sources.reset();
        policy.generation_admission.reset(); policy.generated_snapshot.reset();
        policy.validation_generation.reset(); policy.validation_checkpoint = {};
        auto changes = std::make_shared<LocalChanges>(std::vector<fs::path>{options.root},
            [policy = std::move(policy)](const fs::path& path, bool directory) {
                return local_source_relevant(policy, path, directory);
            }, std::function<void()>{}, std::vector<fs::path>{}, LocalChanges::Start::optional);
        if (!changes->begin_observation()) return {};
        const auto epoch = changes->sequence();
        return {std::move(changes), epoch};
    } catch (...) { return {}; } // Optional reuse; full native verification remains the fallback.
}

// A comparison hint for a single service lifetime, never a readiness verdict.
// Both sides derive it independently from the committed binding and receipt,
// including the actual qualification time and the published cache seal.
std::string live_check_identity(const core::RuntimeOptions& options, const Json& binding, const Config& config,
                                std::uint64_t revision, const Json& receipt) {
    if (!options.generation_admission || !options.profile.automatic_project_files ||
        !options.profile.bootstrap_only || options.profile.id != "generic-source" ||
        !options.profile.agent_start_paths.empty() || !receipt.at("quality_warning").is_null() ||
        binding.value("prepared_snapshot", "") != receipt.at("snapshot_id").get_ref<const std::string&>()) return {};
    const auto audit = options.generation_admission->audit_identity(digest);
    if (audit.empty()) return {};
    return digest(Json::array({receipt.at("key"), binding, config.binding, revision, receipt, audit}).dump());
}

Json qualified_readiness(core::RuntimeOptions& options, const std::vector<std::string>& args,
                         const Config& config, const fs::path& workspace, const Json& binding,
                         const std::string& key,
                         const std::optional<PublishedQualification>& candidate = {}, RefreshMeasurements* metrics = nullptr,
                         std::shared_ptr<const core::GeneratedSnapshot>* reader_snapshot = nullptr, bool fresh_generation = false,
                         const std::function<void(const std::string&)>& progress = {},
                         CurrentObservation* current = nullptr, LocalLiveQualification* live = nullptr,
                         std::uint64_t revision = 0, bool prepare_source_graph = false) {
    RefreshMeasurements local;
    auto& m = metrics ? *metrics : local;
    m.progress = progress;
    refresh_progress(progress, "qualification-cache");
    options.generation_admission.reset();
    if (reader_snapshot) reader_snapshot->reset();
    if (live) {
        live->verified.clear();
        live->reused = false;
        live->committed_cache_seal.clear();
        live->parallel_audit_used = false;
        live->cold_cache.reset();
        live->cache_overlap_ms = 0;
        live->source_audit_ms = 0;
    }
    const auto membership = current ? current->membership :
        (reader_snapshot || ((candidate || fresh_generation) && options.incremental_sources)) ?
            source_membership_observation(options) : std::function<bool()>{};
    std::optional<Json> saved;
    std::optional<core::VerifiedSnapshot> observed;
    std::shared_ptr<const core::GeneratedSnapshot> materialized;
    // A live reader owns the publication lock throughout this call. Early
    // source work stays private until the complete artifact stream, route
    // and receipt have passed the same gates as a sequential opening.
    const bool cold = live && reader_snapshot && !current && !candidate && options.profile.automatic_project_files;
    using CacheProbe = std::pair<std::shared_ptr<core::PreloadedSourceCache>, double>;
    std::optional<core::ScopedWorkerLimit> verification_limit;
    std::future<CacheProbe> cache_probe;
    std::unique_ptr<core::AuditedWorktree> reader_sources;
    std::exception_ptr audit_failure;
    const auto read_sources = [&](const core::SnapshotSourceNames& names) {
        const auto started = core::SteadyClock::now();
        auto result = std::make_unique<core::AuditedWorktree>();
        result->inventory = core::observe_worktree(options, &result->audit, membership, &names);
        live->source_audit_ms = core::elapsed_ms_since(started);
        reader_sources = std::move(result);
    };
    const auto observe_snapshot = [&] {
        m.measure("qualification_snapshot_ms", [&] {
            if (current) {
                observed = std::move(current->snapshot);
                if (reader_snapshot) materialized = std::move(current->reader);
            } else if (reader_snapshot) {
                core::RuntimeOptions route;
                route.root = options.root;
                route.out_root = options.out_root;
                route.profile_dir = options.profile_dir;
                route.profile = options.profile;
                core::ReaderSourceAudit audit;
                if (cold && !cache_probe.valid() && live->allow_parallel_audit && membership && saved &&
                    local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) {
                    audit = [&](const auto& id, const auto& manifest, const auto& names) {
                        // A changed publication takes the ordinary recovery path.
                        // Artifact errors take precedence over source errors.
                        try {
                            if (saved->at("snapshot_id") != id || saved->at("manifest_sha256") != digest(manifest)) return;
                            read_sources(names);
                            live->parallel_audit_used = true;
                        } catch (...) { audit_failure = std::current_exception(); }
                    };
                }
                materialized = core::GeneratedSnapshot::load_for_qualification(std::move(route),
                    {config.max_snapshot_bytes, config.max_file_bytes}, observed.emplace(), audit);
            } else {
                observed = core::load_verified_snapshot(config.out_dir, config.max_snapshot_bytes, config.max_file_bytes);
            }
        });
    };
    bool invalid = false;
    if (candidate) {
        if (current && current->lock && current->sources && current->snapshot)
            candidate->admission->verify_observed_content(options, *current->snapshot, current->sources->inventory);
        else candidate->admission->verify_content(options);
        observe_snapshot();
        const auto& snapshot = *observed;
        Json resource = {{"resource_check", Json::object()}, {"warnings", Json::array()}, {"warning_budget", Json::object()}};
        for (const auto* field : {"resource_check", "warnings", "warning_budget"})
            if (candidate->validation.contains(field)) resource[field] = candidate->validation.at(field);
        saved = Json{{"key", key}, {"snapshot_id", snapshot.snapshot_id},
            {"manifest_sha256", digest(snapshot.manifest_content())},
            {"generation_fingerprint", candidate->admission->fingerprint()},
            {"qualified_at_ms", now_ms()}, {"resource", std::move(resource)},
            {"quality_warning", local_quality_warning(candidate->validation)}};
    }
    try { if (!candidate && !fresh_generation) saved = load_qualification(workspace); }
    catch (const Error& error) {
        if (!damaged_derived_content(error) && error.code != "qualification-invalid") throw;
        invalid = true;
    }
    if (saved && saved->at("key") == key) {
        // Use the one helper offered by an idle service. Only a private,
        // read-only image can be prepared speculatively. A failed probe
        // leaves the ordinary verified restore and recovery path intact.
        const auto readers = cold && live->allow_cache_overlap ?
            core::worker_count_for_items(core::kMaxVerificationReaders) : 1u;
        if (readers > 1 && saved->contains("source_image_seal") &&
            saved->at("snapshot_id") == binding.at("prepared_snapshot") &&
            local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve) &&
            core::source_cache_at_least(options, config.state_dir / "source-cache", core::kConcurrentSnapshotBytes)) {
            try {
                cache_probe = std::async(std::launch::async, [route = options, dir = config.state_dir / "source-cache"] {
                    const auto start = core::SteadyClock::now();
                    try {
                        auto image = core::preload_source_cache(route, dir, digest, start + std::chrono::seconds(20));
                        return CacheProbe{std::move(image), core::elapsed_ms_since(start)};
                    } catch (const core::CliError&) {
                    } catch (const fs::filesystem_error&) {
                    } catch (const Error&) {}
                    return CacheProbe{};
                });
                // Reserve the helper from the existing verification budget,
                // including a caller's tighter limit on a busy machine.
                verification_limit.emplace(readers - 1);
            } catch (const std::system_error&) {}
        }
        // Only a private qualification for this exact kit, route and byte-level
        // generation can replace regeneration. Safety remains a live check.
        if (!observed) observe_snapshot();
        const auto& snapshot = *observed;
        if (saved->at("snapshot_id") == snapshot.snapshot_id &&
            saved->at("manifest_sha256") == digest(snapshot.manifest_content())) {
            options.generation_admission = m.measure("qualification_generation_ms", [&] {
                if (current && current->pending_reader) {
                    if (!current->lock || !live || !live->await_publication || !materialized ||
                        materialized->id() != snapshot.snapshot_id || candidate || current->sources)
                        throw Error("project-updating", "Reader evidence lost its publication binding.");
                    return std::move(*current->pending_reader).confirm(options, snapshot,
                        saved->at("generation_fingerprint"));
                }
                if (audit_failure) std::rethrow_exception(audit_failure);
                if (cold && !reader_sources) read_sources(snapshot.source_facts);
                return core::GenerationAdmission::reuse(options, saved->at("generation_fingerprint"),
                    &snapshot, membership, options.profile.automatic_project_files,
                    current ? std::move(current->sources) : std::move(reader_sources),
                    cold && prepare_source_graph ? materialized : nullptr);
            });
          // A normal reader can race a save just like the startup reader.
          // Its committed receipt still names this manifest but no longer
          // matches the audited inputs. Only the publisher can requalify them.
          // Do not regenerate the old index in a reader or report a permanent
          // failure while the service is replacing it.
          if (!options.generation_admission && live && reader_snapshot && !candidate &&
              options.profile.automatic_project_files && options.profile.bootstrap_only &&
              binding.value("prepared_snapshot", "") == snapshot.snapshot_id)
              throw Error("project-updating", "Reader inputs no longer match the qualified generation.");
          if (options.generation_admission) {
            m.values["qualification_reused_output_bytes"] = options.generation_admission->reused_output_bytes();
            m.values["qualification_reused_output_files"] = options.generation_admission->reused_output_files();
            auto checks = Json::array({{{"id", "verified-generation"}, {"ok", true}}});
            Json notices{{"documentation_warnings", 0}};
            const auto check = [&](const char* id, const char* metric, auto&& invoke) {
                auto value = m.measure(metric, [&] { return core_result(invoke); });
                const bool ready = local_gate_ready(options.profile.bootstrap_only, id, value);
                if (std::string_view(id) == "doctor")
                    add_doctor_notices(notices, value);
                checks.push_back({{"id", id}, {"ok", ready}});
                return ready;
            };
            // A service-local identity can deduplicate only the structural
            // doctor verdict. Both processes still verify every artifact, the
            // full inventory, exclusions, links, source hashes and profile.
            // Publication, manual routes and the first check always run doctor.
            std::string identity;
            if (live && !candidate && (current || reader_snapshot))
                identity = live_check_identity(options, binding, config, revision, *saved);
            bool ok = check("profile-check", "qualification_profile_ms", [&] { return core::run_profile_check(options, {"--strict"}); });
            const bool same = !identity.empty() && identity == live->prior;
            if (live && live->await_publication && !same)
                throw Error("project-updating", "Preload does not match the publisher's current qualification.");
            if (same) {
                const auto& manifest = materialized ? materialized->manifest() : snapshot.manifest;
                notices["documentation_warnings"] = manifest.value("broken_local_link_count", 0);
                checks.push_back({{"id", "doctor"}, {"ok", true}, {"reused", true}});
            } else {
                ok = check("doctor", "qualification_doctor_ms", [&] {
                    return core::run_doctor(options, {"--strict"});
                }) && ok;
            }
            if (binding.value("marker", Json("")) != "") {
                const auto adopted = m.measure("qualification_adoption_ms", [&] { return core_result([&] { return core::run_adoption_check(options.root, config.profile_dir,
                    {"--marker", binding.at("marker").get<std::string>(), "--strict"}); }); });
                const bool aligned = adopted.at("ok") == true && adopted.at("profile").at("id") == options.profile.id &&
                    adopted.at("index").at("key") == options.out_root.filename().string();
                checks.push_back({{"id", "adoption-check"}, {"ok", aligned}});
                ok = aligned && ok;
            }
            if (ok) {
                Json result{{"schema_version", "shin.local-qualified-readiness.v1"}, {"ok", saved->at("quality_warning").is_null()}, {"ready", saved->at("quality_warning").is_null()},
                {"retrieval_ready", true}, {"quality_warning", saved->at("quality_warning")},
                {"freshness", m.measure("qualification_freshness_ms", [&] {
                    return core::index_freshness_json(options.generation_admission->assess(options));
                })},
                {"snapshot_id", snapshot.snapshot_id}, {"diagnostic_ids", Json::array()}, {"live_checks", checks},
                {"quality_reuse", {{"reused", !candidate.has_value()}, {"cache_status", candidate ? "published-candidate" : "hit"}, {"scope", "exact-qualified-generation"},
                    {"qualified_at_ms", saved->at("qualified_at_ms")}}},
                {"qualified_resources", saved->at("resource")},
                {"summary", {{"attempted", checks.size()}, {"passed", checks.size()}, {"failed", 0},
                    {"validation_passed", saved->at("quality_warning").is_null()}, {"worktree_current", true}}}};
                result.update(notices);
                if (live) { live->verified = std::move(identity); live->reused = same; }
                if (cache_probe.valid()) {
                    refresh_progress(progress, "reader-cache-join");
                    auto [image, elapsed] = cache_probe.get();
                    verification_limit.reset();
                    if (image) {
                        live->cold_cache = std::move(image);
                        live->cache_overlap_ms = elapsed;
                    }
                }
                if (live && (live->cold_cache || (same && live->await_publication)))
                    live->committed_cache_seal = saved->value("source_image_seal", "");
                if (reader_snapshot) *reader_snapshot = std::move(materialized);
                return result;
            }
          }
        }
    }
    // A startup reader can join the verified current generation only. Its
    // publisher owns regeneration, recovery and the exact refusal otherwise.
    if (live && (!live->startup_snapshot.empty() || live->await_publication))
        throw Error("project-updating", "Startup qualification requires the background worker.");
    options.generation_admission.reset();
    if (options.validation_checkpoint) options.validation_checkpoint();
    std::string before;
    std::exception_ptr capture_error;
    // A missing receipt and a new kit both require independent generation.
    // Keep its inventory local to this invocation, as for a staged refresh.
    auto validation = options;
    const bool share_inventory = options.profile.bootstrap_only && options.profile.automatic_project_files &&
        !candidate && !observed && current && current->lock && current->snapshot && current->sources &&
        membership && membership();
    std::unique_ptr<core::AuditedWorktree> closed;
    try {
        before = m.measure("qualification_fingerprint_ms", [&] {
            if (!share_inventory) return core::generation_fingerprint(options);
            validation.validation_generation = core::ValidationGeneration::for_refresh(options, membership);
            return validation.validation_generation->start_qualification(options,
                {std::move(*current->snapshot), std::move(current->sources)});
        });
    } catch (const core::CliError&) { capture_error = std::current_exception(); }
    auto result = m.measure("qualification_ready_ms", [&] { return options.profile.bootstrap_only ?
        bootstrap_readiness(validation, progress, share_inventory && !capture_error ? &closed : nullptr) :
        core_result([&] { return core::run_ready(options, config.profile_dir, args); }); });
    validation.validation_generation.reset();
    if (options.profile.bootstrap_only) result["ready"] = result.at("ok");
    result["quality_warning"] = local_quality_warning(result);
    if (local_retrieval_ready(result)) {
        if (capture_error) std::rethrow_exception(capture_error);
        options.generation_admission = m.measure("qualification_generation_ms", [&] {
            return admit_validation(options, config, before, membership, std::move(closed));
        });
        if (!options.generation_admission)
            throw Error("qualification-inputs-changed", "Generation inputs changed during full qualification.");
    }
    result["quality_reuse"] = {{"reused", false}, {"scope", "exact-qualified-generation"},
        {"cache_status", invalid ? "invalid" : saved ? "miss" : "missing"}};
    return result;
}

Json save_qualification(const fs::path& workspace, const Json& binding, const Config& config,
                        const std::string& snapshot, const Json& readiness, const std::string& key,
                        const core::RuntimeOptions& options,
                        const std::optional<std::string>& marker_hash = std::nullopt) {
    if (!options.generation_admission)
        throw Error("qualification-missing", "No generation was admitted by the completed qualification.");
    if (options.out_root != config.out_dir)
        throw Error("query-snapshot-changed", "Qualification output differs from the configured publication.");
    const auto verified = options.generation_admission->verify_and_load_snapshot(
        options, config.max_snapshot_bytes, config.max_file_bytes);
    if (verified.snapshot_id != snapshot)
        throw Error("query-snapshot-changed", "Publication changed before saving its quality qualification.");
    const auto directory = workspace / "qualification";
    ensure_private_directory(directory);
    StateStore cache(directory, true);
    cache.recover_pending();
    Json resource = {{"resource_check", Json::object()}, {"warnings", Json::array()}, {"warning_budget", Json::object()}};
    if (readiness.contains("qualified_resources")) resource = readiness.at("qualified_resources");
    for (const auto& step : readiness.value("steps", Json::array())) {
        if (step.at("id") != "validate" || !step.at("result").is_object()) continue;
        for (const auto* field : {"resource_check", "warnings", "warning_budget"})
            if (step.at("result").contains(field)) resource[field] = step.at("result").at(field);
    }
    if (qualification_key(binding, options.profile.config_hash, marker_hash) != key)
        throw Error("qualification-engine-changed", "The executable changed while qualifying this snapshot; restart with one matched kit.");
    Json receipt{{"schema_version", "shin.local-qualification.v3"}, {"key", key},
        {"generation_fingerprint", options.generation_admission->fingerprint()},
        {"snapshot_id", snapshot}, {"manifest_sha256", digest(verified.manifest_content())}, {"qualified_at_ms", now_ms()},
        {"policy", "verified-generation-live-safety-v3"}, {"resource", std::move(resource)},
        {"quality_warning", readiness.value("quality_warning", Json())}};
    if (options.incremental_sources && !options.incremental_sources->seal.empty())
        receipt["source_image_seal"] = options.incremental_sources->seal;
    cache.save(receipt);
    return receipt;
}

Json attached_project(const LocalProjectRequest& request, const fs::path& root, const fs::path& home,
                      const fs::path& workspace, StateStore& store, const std::optional<Json>& loaded,
                      const LocalProjectLifecycle& lifecycle) {
    const bool attach = request.command == "attach" || request.command == "init";
    const bool refresh = request.command == "_refresh";
    if (loaded) {
        const std::set<std::string> fields = {"schema_version", "root", "root_identity", "workspace_identity",
            "observer_config", "observer_config_hash", "observer_binding_key", "profile_config_hash",
            "index_identity", "marker", "marker_hash", "core_version", "generator_version", "prepared_snapshot"};
        if (!attached_binding(loaded) || loaded->size() != fields.size())
            throw Error("binding-mode-conflict", "A different binding already exists; automatic replacement is disabled.");
        for (const auto& key : fields)
            if (!loaded->contains(key) || !loaded->at(key).is_string())
                throw Error("binding-invalid", "Attached route binding fields are invalid.");
        if (!source_engine_identity(loaded->at("core_version")))
            throw Error("refresh-engine-changed", "Canonical engine identity is malformed; preserve its binding for review.");
        if (loaded->at("root") != root.string() || loaded->at("root_identity") != directory_identity(root) ||
            loaded->at("workspace_identity") != directory_identity(workspace, true))
            throw Error("binding-identity-changed", "Attached directory identity changed.");
    }
    if (attach) check_local_identity(home,root);
    fs::path file;
    if (loaded) file = loaded->at("observer_config").get<std::string>();
    else if (request.observer_config) file = fs::absolute(*request.observer_config).lexically_normal();
    else throw Error("invalid-arguments", "attach requires an Observer configuration.");
    if (request.observer_config && fs::absolute(*request.observer_config).lexically_normal() != file)
        throw Error("route-config-conflict", "An attached project cannot silently switch Observer configurations.");
    const auto config_text = read_text(file, 65536, true);
    const auto config = config_from_json(parse_json(config_text), file);
    require_route_separation(config, file, root, home);
    const auto conventional = core::find_existing_adoption_marker(root);
    const auto supplied = request.marker ? std::optional(core::normalize_repository_file_argument(root, *request.marker, "--marker")) : std::nullopt;
    const std::string marker = loaded ? loaded->at("marker").get<std::string>() : supplied.value_or(conventional.value_or(""));
    if ((supplied && *supplied != marker) || (conventional && *conventional != marker))
        throw Error("route-marker-conflict", "The selected marker differs from the canonical route marker.");
    const auto marker_hash = marker.empty() ? "" : digest(read_text(root / marker, 1024 * 1024, false));
    core::RuntimeOptions options;
    options.root = root;
    options.out_root = config.out_dir;
    options.profile_dir = config.profile_dir;
    options.profile = core::make_profile(config.profile, config.profile_dir);
    if (options.profile.bootstrap_only)
        throw Error("route-not-permanent", "Attach requires a permanent profile with its original quality gates.");
    Json binding = {{"schema_version", "shin.local-route-binding.v1"}, {"root", root.string()},
        {"root_identity", directory_identity(root)}, {"workspace_identity", directory_identity(workspace, true)},
        {"observer_config", file.string()}, {"observer_config_hash", digest(config_text)},
        {"observer_binding_key", config.binding_key}, {"profile_config_hash", options.profile.config_hash},
        {"index_identity", directory_identity(config.out_dir)}, {"marker", marker}, {"marker_hash", marker_hash},
        {"core_version", SHIN_VERSION}, {"generator_version", core::kGeneratorVersion}, {"prepared_snapshot", ""}};
    if (loaded) {
        for (const auto* key : {"observer_binding_key", "index_identity"})
            if (loaded->at(key) != binding.at(key))
                throw Error("route-revision-conflict", "Canonical policy or route identity changed; review is required, not automatic reattachment.");
        if (request.command == "config-accept") {
            if (request.config_revision.size() != 64 ||
                request.config_revision.find_first_not_of("0123456789abcdef") != std::string::npos)
                throw Error("invalid-config-revision", "Use the exact lowercase SHA256 configuration revision.");
            if (request.config_revision != binding.at("observer_config_hash").get<std::string>())
                throw Error("config-revision-changed", "The reviewed configuration revision is no longer current.");
            // The binding key pins all paths, identities and outbox policy. Only
            // operational bounds/polling can change, with publication revoked.
            LocalPublication previous(workspace, *loaded, config);
            if (previous.phase() != "read-only" && previous.phase() != "revoked")
                throw Error("config-requires-release", "Run refresh-release before approving operational settings.");
            if (previous.approved_profile_hash() != options.profile.config_hash ||
                previous.approved_marker_hash() != marker_hash)
                throw Error("route-revision-conflict", "Configuration approval cannot change profile or marker policy.");
            const bool changed = !configuration_approved(workspace, *loaded, request.config_revision, true);
            if (store.load() != loaded || read_text(file, 65536, true) != config_text ||
                core::make_profile(config.profile, config.profile_dir).config_hash != options.profile.config_hash ||
                core::find_existing_adoption_marker(root) != conventional ||
                (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash) ||
                directory_identity(root) != binding.at("root_identity").get<std::string>() ||
                directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
                directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>() ||
                directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>() ||
                LocalPublication(workspace, *loaded, config).phase() != previous.phase())
                throw Error("refresh-authority-changed", "Route changed before configuration approval.");
            if (changed) {
                const auto directory = workspace / "config-policy";
                ensure_private_directory(directory);
                StateStore approval(directory, true);
                approval.recover_pending();
                approval.save({{"schema_version", "shin.local-config-policy.v1"},
                    {"route_key", marker_route_key(*loaded)}, {"approved_config_hash", request.config_revision}});
            }
            auto result = envelope(request.command, true);
            result.update({{"original_config_hash", loaded->at("observer_config_hash")}, {"approved_config_hash", request.config_revision},
                {"changed", changed}, {"local_ready", false}, {"readiness_assessed", false},
                {"index_mutated", false}, {"data_preserved", true}, {"next_action", "shin-ce init"}});
            return result;
        }
        if (!configuration_approved(workspace, *loaded, binding.at("observer_config_hash")))
            throw Error("route-revision-conflict", "Canonical configuration changed; explicit config-accept after refresh-release is required.");
        binding = *loaded;
    }
    // The old generator is only an opaque binding identity, never input data.
    const bool rebuildable_binding = rebuildable_source_generator(binding.at("generator_version").get<std::string>());
    if (refresh && (!loaded || !rebuildable_binding))
        throw Error("refresh-engine-changed", "Review the installed kit and run init once after an engine upgrade.");
    LocalPublication grant(workspace, binding, config, request.manage_index);
    if (!grant.active() && grant.phase() != "read-only" && grant.phase() != "revoked" && !request.manage_index)
        throw Error("refresh-grant-incomplete", "Finish managed init or refresh-release before using this route.");
    if (grant.active()) grant.verify();
    if (request.command == "marker-accept") {
        if (!loaded || !grant.active()) throw Error("refresh-grant-required", "Marker approval requires this route's active publisher grant.");
        if (request.marker_revision.size() != 64 ||
            request.marker_revision.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw Error("invalid-marker-revision", "Use the exact lowercase SHA256 marker revision.");
        if (marker.empty() || request.marker_revision != marker_hash)
            throw Error("marker-revision-changed", "The requested marker revision is not the current canonical revision.");
        if (grant.approved_profile_hash() != options.profile.config_hash)
            throw Error("route-revision-conflict", "Approve the canonical profile separately before marker approval.");
        const auto checked = core_result([&] { return core::run_adoption_check(root, config.profile_dir,
            {"--marker", marker, "--strict"}); });
        if (checked.at("ok") != true || checked.at("profile").at("id") != config.profile ||
            checked.at("index").at("key") != config.out_dir.filename().string())
            throw Error("invalid-marker-revision", "Strict adoption checks or canonical profile/index alignment failed.");
        const auto marker_text = read_text(root / marker, 1024 * 1024, false);
        if (store.load() != loaded || read_text(file, 65536, true) != config_text || digest(marker_text) != marker_hash ||
            core::make_profile(config.profile, config.profile_dir).config_hash != options.profile.config_hash ||
            core::find_existing_adoption_marker(root) != conventional ||
            directory_identity(root) != binding.at("root_identity").get<std::string>() ||
            directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
            directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>())
            throw Error("refresh-authority-changed", "Route authority changed before marker approval.");
        verify_marker_identity(workspace, binding, marker_text, true);
        const auto previous = grant.approved_marker_hash();
        grant.accept_marker(request.marker_revision);
        auto result = envelope(request.command, true);
        result.update({{"profile", config.profile}, {"previous_marker_hash", previous},
            {"approved_marker_hash", request.marker_revision}, {"changed", previous != request.marker_revision},
            {"local_ready", false}, {"readiness_assessed", false}, {"index_mutated", false},
            {"data_preserved", true}, {"next_action", "wait-for-local-refresh"}});
        return result;
    }
    std::optional<std::string> reviewed_profile_text;
    if (request.command == "profile-review" ||
        (request.command == "profile-accept" && !request.profile_review_token.empty())) {
        if (!loaded || !grant.active()) throw Error("refresh-grant-required", "Profile review requires the existing publisher grant.");
        if (grant.approved_marker_hash() != marker_hash)
            throw Error("route-revision-conflict", "Marker changes require a separate review.");
        LocalProfileRevision revision(workspace, binding, grant);
        const auto approved_hash = grant.approved_profile_hash();
        const auto approved = revision.approved(approved_hash);
        const auto text = read_text(options.profile.config_source, 1024 * 1024, false);
        if (core::fnv1a64(text) != options.profile.config_hash)
            throw Error("profile-review-changed", "Profile changed; review the new revision.");
        reviewed_profile_text = text;
        auto review = profile_review_summary(approved, text);
        const auto checked = core_result([&] { return core::run_profile_check(options, {"--strict"}); });
        review["valid"] = checked.at("ok");
        if (checked.at("ok") != true) review["can_accept"] = false;
        review["revision"] = options.profile.config_hash;
        // Bind consent to exact bytes AND existing authority, not only the
        // compatibility FNV revision. Never expose the publisher token itself.
        review["review_token"] = digest(Json::array({grant.token(), binding, config_text, marker_hash,
            approved_hash, approved.value_or(""), text}).dump());
        if (store.load() != loaded || read_text(file, 65536, true) != config_text ||
            read_text(options.profile.config_source, 1024 * 1024, false) != text ||
            (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash))
            throw Error("profile-review-changed", "Route changed; review the new revision.");
        grant.verify();
        if (directory_identity(root) != binding.at("root_identity").get<std::string>() ||
            directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
            directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>())
            throw Error("profile-review-changed", "Project identity changed during review.");
        if (request.command == "profile-review") {
            auto result = envelope(request.command, true);
            result.update({{"root", root.string()}, {"profile_review", std::move(review)},
                {"index_mutated", false}, {"readiness_assessed", false}});
            return result;
        }
        if (!review.at("can_accept").get<bool>() || request.profile_review_token != review.at("review_token").get<std::string>())
            throw Error("profile-review-changed", "The reviewed changes are no longer eligible; review again.");
    }
    if (request.command == "profile-accept") {
        if (!loaded || !grant.active()) throw Error("refresh-grant-required", "Profile approval requires this route's active publisher grant.");
        if (grant.approved_marker_hash() != marker_hash)
            verify_marker_identity(workspace, binding, read_text(root / marker, 1024 * 1024, false), false);
        if (request.profile_revision != options.profile.config_hash)
            throw Error("profile-revision-changed", "The requested profile revision is not the current canonical revision.");
        const auto checked = core_result([&] { return core::run_profile_check(options, {"--strict"}); });
        if (checked.at("ok") != true) throw Error("invalid-profile-revision", "Profile configuration checks failed.");
        const auto accepted_text = read_text(options.profile.config_source, 1024 * 1024, false);
        if ((reviewed_profile_text && *reviewed_profile_text != accepted_text) ||
            core::fnv1a64(accepted_text) != request.profile_revision)
            throw Error("profile-revision-changed", "Profile changed during approval.");
        // Approving policy never recovers or changes a publication. Preserve
        // any pending snapshot intent for the normal refresh/recovery path.
        if (store.load() != loaded || read_text(file, 65536, true) != config_text ||
            (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash) ||
            directory_identity(root) != binding.at("root_identity").get<std::string>() ||
            directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
            directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>() ||
            read_text(options.profile.config_source, 1024 * 1024, false) != accepted_text)
            throw Error("refresh-authority-changed", "Route authority changed before profile approval.");
        const auto previous = grant.approved_profile_hash();
        LocalProfileRevision revision(workspace, binding, grant);
        if (accepted_text.size() <= 96 * 1024) revision.remember(previous, accepted_text);
        grant.accept_profile(request.profile_revision);
        auto result = envelope(request.command, true);
        result.update({{"profile", config.profile}, {"previous_profile_hash", previous},
            {"approved_profile_hash", request.profile_revision}, {"changed", previous != request.profile_revision},
            {"local_ready", false}, {"readiness_assessed", false}, {"index_mutated", false},
            {"data_preserved", true}, {"next_action", "wait-for-local-refresh"}});
        return result;
    }
    if (grant.approved_marker_hash() != marker_hash)
        throw Error("route-revision-conflict", "Canonical marker revision changed; explicit marker-accept is required.");
    if (!attach && !refresh && grant.active() &&
        !current_index_generation(workspace, binding.at("prepared_snapshot").get<std::string>())) {
        if (grant.approved_profile_hash() != options.profile.config_hash)
            throw Error("route-revision-conflict", "Project profile changed; review it before preparing this kit.");
        throw Error("project-updating", "This kit is building fresh project context from source.");
    }
    const auto require_running = [&] {
        if (refresh && request.maintenance_stop && request.maintenance_stop())
            throw Error("refresh-stopped", "Local preparation was stopped.");
    };
    require_running();
    const auto managed_authority = [&] {
        require_running();
        grant.verify();
        if (store.load() != loaded || read_text(file, 65536, true) != config_text ||
            core::make_profile(config.profile, config.profile_dir).config_hash != options.profile.config_hash ||
            core::find_existing_adoption_marker(root) != conventional ||
            (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash) ||
            directory_identity(root) != binding.at("root_identity").get<std::string>() ||
            directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>())
            throw Error("refresh-authority-changed", "Granted configuration, policy or directory changed before publication.");
    };
    const auto verify_route = [&](const std::optional<Json>& expected) {
      if (read_text(file, 65536, true) != config_text ||
        !configuration_approved(workspace, binding, digest(config_text)) ||
        core::make_profile(config.profile, config.profile_dir).config_hash != options.profile.config_hash ||
        (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash))
        throw Error("route-revision-conflict", "Canonical policy or configuration changed; no automatic reattachment.");
      if (local_project_lifecycle(workspace) != lifecycle ||
        core::find_existing_adoption_marker(root) != conventional ||
        directory_identity(root) != binding.at("root_identity").get<std::string>() ||
        directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>() ||
        directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>() ||
        (!attach && !refresh && !grant.active() && store.writer_present()) || store.load() != expected)
        throw Error("binding-changed", "Canonical route changed before returning the result.");
    };
    auto quality_binding = binding;
    quality_binding["observer_config_hash"] = digest(config_text);
    const auto quality_key = qualification_key(quality_binding, options.profile.config_hash, marker_hash,
                                               refresh && request.refresh_session);
    std::shared_ptr<LocalRefreshSession> idle_session;
    if (refresh && request.refresh_session && grant.active() && !grant.pending_snapshot() && loaded &&
        current_index_generation(workspace, binding.at("prepared_snapshot").get<std::string>()) &&
        grant.last_snapshot() == binding.at("prepared_snapshot").get<std::string>() &&
        grant.approved_profile_hash() == options.profile.config_hash &&
        !shin::generated_io::publication_in_progress(config.out_dir)) {
        managed_authority();
        recover_refresh_candidate(workspace);
        // Validate approved policy evidence before taking the continuation. The
        // expensive publication reconciliation remains on every full path.
        const auto approved = LocalProfileRevision(workspace, binding, grant).approved(grant.approved_profile_hash());
        if (approved) {
            if (!*request.refresh_session) *request.refresh_session = std::make_shared<LocalRefreshSession>();
            idle_session = *request.refresh_session;
            Json cached;
            if (idle_session->reuse(options, workspace, digest(quality_key + binding.dump() + grant.token() +
                    std::to_string(lifecycle.revision)), cached, {}, request.maintenance_change)) {
                managed_authority();
                verify_route(loaded);
                guard_ancestor_bindings(root, home);
                return cached;
            }
        }
    }
    const auto repair = refresh && grant.active() ? (managed_authority(), grant.reconcile()) : std::optional<SnapshotRepairBase>{};
    LocalProfileRevision revision(workspace, binding, grant);
    const auto profile_text = read_text(options.profile.config_source, 1024 * 1024, false);
    if (core::fnv1a64(profile_text) != options.profile.config_hash)
        throw Error("profile-revision-changed", "Profile changed during admission.");
    auto approved_text = grant.active() ? revision.approved(grant.approved_profile_hash()) : std::nullopt;
    bool automatic_revision = grant.approved_profile_hash() != options.profile.config_hash;
    if (automatic_revision && (!grant.active() || !approved_text ||
        !safe_profile_membership_change(root, *approved_text, profile_text) ||
        core::inspect_profile_policy(root, config.profile_dir, config.profile, options.profile.config_hash).at("ok") != true))
        throw Error("route-revision-conflict", "Protected profile policy changed or its approved baseline is unavailable; explicit profile-accept is required.");
    if (!automatic_revision && refresh && grant.active() && !approved_text && profile_text.size() <= 96 * 1024) {
        revision.remember(grant.approved_profile_hash(), profile_text);
        approved_text = profile_text;
    }
    bool missing_members = false;
    if (grant.active() && approved_text && !automatic_revision) {
        for (const auto* members : {&options.profile.root_files, &options.profile.source_fact_roots})
            for (const auto& path : *members) {
                std::error_code error;
                const auto entry = fs::symlink_status(root / path, error);
                if ((!error || error == std::errc::no_such_file_or_directory) && !fs::exists(entry)) missing_members = true;
            }
    }
    bool partial_allowed = automatic_revision || missing_members;
    // The publisher grant keeps its original route identity across an index
    // rebuild. Retrieval independently requires the current generated format.
    if ((grant.active() && !rebuildable_binding) ||
        (refresh && !grant.active() && binding.at("core_version") != SHIN_VERSION))
        throw Error("refresh-engine-changed", "The granted generator identity is malformed or the external publisher uses another engine.");
    if (!attach && !refresh && !grant.active() && store.writer_present())
        throw Error("project-busy", "Project initialization is in progress.");
    if (refresh) recover_refresh_candidate(workspace);
    bool published = false;
    bool repaired = false;
    std::optional<PublishedQualification> published_qualification;
    Json managed_observation;
    bool source_limit_partial = false;
    if (!refresh && !partial_allowed && approved_text && grant.active() &&
        options.profile.config_hash == grant.approved_profile_hash() && present(workspace / "watch")) {
        managed_observation = retained_source_limit_observation(config, workspace, binding.at("root_identity"), options.profile.config_hash);
        partial_allowed = source_limit_partial = !managed_observation.is_null();
    }
    const auto partial_response = [&](Json diagnostic = Json()) -> Json {
        if (!current_index_generation(workspace, binding.at("prepared_snapshot").get<std::string>()))
            throw Error("project-updating", "This kit requires a fresh generation before retaining partial context.");
        if (diagnostic.is_null() && !source_limit_partial) diagnostic = revision.rejection(options.profile.config_hash, "");
        if (!partial_allowed || !approved_text || !grant.active())
            throw Error("profile-baseline-invalid", "Partial context requires an approved profile baseline.");
        managed_authority();
        const auto approved_hash = grant.approved_profile_hash();
        const auto prior = core::load_verified_snapshot(config.out_dir, config.max_snapshot_bytes, config.max_file_bytes);
        if (prior.snapshot_id != grant.last_snapshot())
            throw Error("refresh-base-changed", "Retained publication is not the approved publisher head.");
        auto approved_profile = approved_membership_profile(options.profile, *approved_text);
        const auto authority = [config = Config(config), workspace = workspace, binding = Json(binding), root = root, home = home,
                                marker = marker, marker_hash = marker_hash, file = file, config_text = config_text,
                                conventional = conventional, approved_hash = approved_hash,
                                proposed_hash = options.profile.config_hash, lifecycle = lifecycle] {
            StateStore current(workspace, false);
            LocalPublication retained(workspace, binding, config);
            retained.verify();
            if (!retained.active() || retained.approved_profile_hash() != approved_hash ||
                local_project_lifecycle(workspace) != lifecycle ||
                read_text(file, 65536, true) != config_text ||
                !configuration_approved(workspace, binding, digest(config_text)) ||
                core::make_profile(config.profile, config.profile_dir).config_hash != proposed_hash ||
                (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash) ||
                core::find_existing_adoption_marker(root) != conventional || current.load() != std::optional<Json>(binding) ||
                directory_identity(root) != binding.at("root_identity").get<std::string>() ||
                directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
                directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>() ||
                directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>())
                throw Error("route-revision-conflict", "Partial context authority changed.");
            guard_ancestor_bindings(root, home);
        };
        auto result = envelope(request.command, true);
        result.update(retained_context_status(config, prior.snapshot_id, approved_hash, options.profile.config_hash, diagnostic,
            source_limit_partial ? managed_observation : Json()));
        if (!diagnostic.is_null()) result["candidate_diagnostic"] = diagnostic;
        if (refresh) {
            result.update({{"command", "watch-tick"}, {"phase", "partial"}, {"rebuilt", false},
                {"refresh_authority", "local-canonical"}, {"workspace_identity", binding.at("workspace_identity")}});
            if (!managed_observation.is_null()) result["observation"] = managed_observation;
            return result;
        }
        auto reader = std::make_shared<LocalQuerySession>(config, workspace, workspace / "source-cache", result,
                                                       authority, &approved_profile);
        if (request.query_session) *request.query_session = reader;
        return reader->execute(request);
    };
    if (partial_allowed && !refresh) return partial_response();
    if (refresh && grant.active()) {
        const auto& authority = managed_authority;
        authority();
        const bool fresh_kit = !current_index_generation(workspace, grant.last_snapshot());
        refresh_stage(request, "observation");
        managed_observation = sample_worktree(config, binding.at("root_identity"), repair.has_value() || fresh_kit,
                                             request.maintenance_progress);
        if (!partial_allowed && !repair && approved_text &&
            options.profile.config_hash == grant.approved_profile_hash() && source_observation_limited(managed_observation))
            partial_allowed = source_limit_partial = true;
        auto pending_tick = envelope("watch-tick", true);
        pending_tick.update({{"index", config.out_dir.string()}, {"observation", managed_observation},
            {"rebuilt", false}, {"recovery_pending", repair.has_value()},
            {"refresh_authority", "local-canonical"}, {"workspace_identity", binding.at("workspace_identity")}});
        if (managed_observation.at("status") != "current" && managed_observation.at("status") != "stale" &&
            !((repair || fresh_kit) && managed_observation.at("status") == "unpublished")) {
            if (partial_allowed) {
                const auto error = source_observation_error(managed_observation);
                return partial_response(error.value("diagnostic", Json{{"schema_version", "shin.validation-diagnostic.v1"},
                    {"gates", Json::array({{{"id", "source-observation"}, {"reasons", Json::array({error.at("code")})}}})}}));
            }
            pending_tick.update({{"ok", false}, {"phase", "blocked"}});
            pending_tick["error"] = source_observation_error(managed_observation);
            return pending_tick;
        }
        if (fresh_kit || managed_observation.at("snapshot_current") != true) {
            if (request.maintenance_worktree != managed_observation.at("worktree_id").get<std::string>()) {
                pending_tick["phase"] = "coalescing";
                if (partial_allowed) return partial_response();
                return pending_tick;
            }
            const auto rejected = partial_allowed ? revision.rejection(options.profile.config_hash, request.maintenance_worktree) : Json();
            if (!rejected.is_null()) return partial_response(rejected);
            try {
            published_qualification = publish_refreshed(options, config, workspace, home, request.maintenance_worktree, authority, &grant, repair, [&] {
                if (!automatic_revision) return;
                managed_authority();
                revision.remember(grant.approved_profile_hash(), profile_text);

            }, request.maintenance_progress, marker);
            automatic_revision = false;
            } catch (const Error& error) {
                if (!automatic_revision && !missing_members) throw;
                managed_authority();
                const auto diagnostic = error.diagnostic.is_null() ? Json{{"schema_version", "shin.validation-diagnostic.v1"},
                    {"gates", Json::array({{{"id", "candidate"}, {"error_code", validation_identifier(error.code)}}})}} : error.diagnostic;
                revision.reject(options.profile.config_hash, request.maintenance_worktree, diagnostic);
                return partial_response(diagnostic);
            } catch (const core::CliError& error) {
                if (!automatic_revision && !missing_members) throw;
                managed_authority();
                const Json diagnostic{{"schema_version", "shin.validation-diagnostic.v1"},
                    {"gates", Json::array({{{"id", "candidate"}, {"error_code", validation_identifier(error.code())}}})}};
                revision.reject(options.profile.config_hash, request.maintenance_worktree, diagnostic);
                return partial_response(diagnostic);
            }
            published = true;
            repaired = repair.has_value();
            managed_observation = sample_worktree(config, binding.at("root_identity"));
        }
    }
    const auto verify_refresh_source = [&] {
        if (!refresh || !grant.active()) return;
        managed_authority();
        const auto current = sample_worktree(config, binding.at("root_identity"));
        if ((current.at("status") == "current" || current.at("status") == "stale") &&
            (current.at("snapshot_current") != true ||
             current.at("worktree_id") != managed_observation.at("worktree_id")))
            throw Error("refresh-superseded", "Source changed during refresh qualification.");
    };
    return prepare_with_source_fence([&] {
        if (refresh && grant.active()) managed_authority();
    }, verify_refresh_source, [&]() -> Json {
    verify_refresh_source();
    std::vector<std::string> args = {"--strict"};
    if (!marker.empty()) args.insert(args.end(), {"--marker", marker});
    // Keep the quality decision, cache preparation and delivered context on one
    // publication, including between Core commands with their own read locks.
    auto publication = core::lock_index_for_read(config.out_dir);
    const auto admission_started = core::SteadyClock::now();
    refresh_stage(request, "qualification");
    RefreshMeasurements qualification_metrics;
    std::shared_ptr<const core::GeneratedSnapshot> reader_snapshot;
    if (refresh && grant.active()) options.validation_checkpoint = verify_refresh_source;
    auto readiness = qualified_readiness(options, args, config, workspace, quality_binding, quality_key,
        published_qualification, &qualification_metrics, request.query_session ? &reader_snapshot : nullptr, false,
        request.maintenance_progress);
    options.validation_checkpoint = {};
    const double admission_ms = core::elapsed_ms_since(admission_started);
    const auto observer = observer_status(config);
    const auto& state = observer.at("state");
    const bool sampled = !state.is_null() && state.at("root_identity") == binding.at("root_identity");
    const bool canonical_ready = readiness.at("ready") == true;
    const bool runtime_ready = local_retrieval_ready(readiness);
    if (!runtime_ready && !refresh && !partial_allowed && approved_text && grant.active() &&
        options.profile.config_hash == grant.approved_profile_hash() &&
        sample_retained_source_limit(config, binding.at("root_identity"), options.profile.config_hash, managed_observation)) {
        partial_allowed = source_limit_partial = true;
        publication.reset();
        return partial_response();
    }
    if (!runtime_ready) verify_refresh_source();
    std::string snapshot;
    if (runtime_ready) {
        const auto freshness = core::assess_index_freshness(options, true);
        core::require_current_index_or_throw(freshness);
        snapshot = freshness.snapshot_id;
        if (attach && core::load_verified_snapshot(config.out_dir, config.max_snapshot_bytes,
                                                   config.max_file_bytes).snapshot_id != snapshot)
            throw Error("query-snapshot-changed", "Publication changed during attachment preflight.");
    }
    if ((attach || (refresh && binding.at("prepared_snapshot") != snapshot)) && runtime_ready && sampled) {
        const auto* published_cache = refresh && published_qualification ? &*published_qualification : nullptr;
        if (!published_cache) refresh_stage(request, "source-cache");
        const auto source_guard = [&] {
            const auto current = sample_worktree(config, binding.at("root_identity"));
            if (current.at("status") == "stale" && current.at("worktree_id") != managed_observation.at("worktree_id"))
                throw Error("refresh-superseded", "Source changed during search preparation.");
        };
        const auto fences = refresh && grant.active() ? CompletionFences{managed_authority, source_guard, {}} : CompletionFences{};
        complete_generation_preparation(options, {workspace / "source-cache", std::nullopt, published_cache},
            fences, ExpectedGeneration{snapshot, "Publication changed during attachment."});
        // Granted route versions are immutable authority identity. Executable
        // and current artifact versions are checked by qualification instead.
        if (!grant.active()) {
            binding["core_version"] = SHIN_VERSION;
            binding["generator_version"] = core::kGeneratorVersion;
        }
        binding["prepared_snapshot"] = snapshot;
    }
    const bool local_ready = runtime_ready && sampled && binding.at("prepared_snapshot") == snapshot &&
        (grant.active() || (binding.at("core_version") == SHIN_VERSION &&
                            binding.at("generator_version") == core::kGeneratorVersion));
    auto result = envelope(request.command, local_ready);
    LocalContextDelivery delivery(result, config);
    // A standalone status request still verifies the entire published snapshot.
    if (runtime_ready && !reader_snapshot)
        (void)core::load_verified_snapshot(config.out_dir, config.max_snapshot_bytes, config.max_file_bytes);
    if (runtime_ready) result["source_scope"] = core::source_discovery_scope(options.profile);
    result.update({{"binding_kind", "existing-route"}, {"local_ready", local_ready}, {"retrieval_ready", local_ready}, {"canonical_ready", canonical_ready},
        {"readiness_scope", "selected-canonical-route"}, {"project_quality", runtime_ready ? (canonical_ready ? "declared-checks-passed" : "degraded") : "blocked"},
        {"quality_warning", readiness.value("quality_warning", Json())},
        {"state", local_ready ? "local-ready" : !runtime_ready ? "blocked-route" : !sampled ? "needs-observer-sample" : "needs-init"},
        {"root", root.string()}, {"index", config.out_dir.string()}, {"profile", config.profile},
        {"project_id", config.binding.at("project_id")}, {"workspace_id", config.binding.at("workspace_id")},
        {"profile_config_hash", options.profile.config_hash}, {"marker", marker.empty() ? Json(nullptr) : Json(marker)},
        {"observer_config", file.string()},
        {"readiness", std::move(readiness)}, {"rebuilt", false}, {"index_mutated", false}, {"observer_state_mutated", false},
        {"synchronization", "not-assessed"}, {"observer_sample_available", sampled},
        {"next_action", local_ready ? "shin-ce query" : !runtime_ready ? "repair-canonical-route" :
                        !sampled ? "sample-canonical-observer" : "shin-ce init"},
        {"refresh_management", grant.active() ? "local-service" : "external"},
        {"publication", grant.active() ? "managed" : grant.phase()}});
    if (attach) result["service_enrolled"] = false;
    const auto retrieval_started = core::SteadyClock::now();
    if (local_ready && request.command == "query")
        add_query_context(delivery, options, config, request.query, workspace / "source-cache");
    if (local_ready && (request.command == "inspect" || request.command == "read"))
        add_followup_context(delivery, config, request, options, binding.at("prepared_snapshot"));
    const double retrieval_ms = core::elapsed_ms_since(retrieval_started);
    // Managed readers hold the publication read lock and recheck every binding.
    // An unchanged maintenance writer alone must not invalidate that evidence.
    if (!attach && !refresh && grant.active()) grant.verify();
    refresh_stage(request, "final-verification");
    const auto verification_started = core::SteadyClock::now();
    if (local_ready && request.query_session) {
        const auto authority = [config = Config(config), workspace = workspace, binding = Json(binding), root = root, home = home,
                                marker = marker, marker_hash = marker_hash, file = file, config_text = config_text, conventional = conventional,
                                phase = grant.phase(), profile_hash = options.profile.config_hash, lifecycle = lifecycle,
                                profile_check = ReaderProfileCheck(config, options.profile.config_hash)] {
            if (require_local_project_active(workspace) != lifecycle)
                throw Error("project-detached", "Project lifecycle changed; prepare a new resident reader.");
            StateStore current(workspace, false);
            LocalPublication active(workspace, binding, config);
            if (active.phase() != phase) throw Error("refresh-authority-changed", "Publication authority changed.");
            if (active.approved_profile_hash() != profile_hash)
                throw Error("route-revision-conflict", "Approved profile revision changed.");
            if (active.approved_marker_hash() != marker_hash)
                throw Error("route-revision-conflict", "Approved marker revision changed.");
            if (active.active()) active.verify();
            else if (active.phase() != "read-only" && active.phase() != "revoked")
                throw Error("refresh-grant-incomplete", "Publication authority changed.");
            if (read_text(file, 65536, true) != config_text ||
                !configuration_approved(workspace, binding, digest(config_text)) ||
                !profile_check.current(config, profile_hash) ||
                (!marker.empty() && digest(read_text(root / marker, 1024 * 1024, false)) != marker_hash))
                throw Error("route-revision-conflict", "Canonical policy or configuration changed; no automatic reattachment.");
            if (current.load() != std::optional<Json>(binding) ||
                core::find_existing_adoption_marker(root) != conventional ||
                directory_identity(root) != binding.at("root_identity").get<std::string>() ||
                directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
                directory_identity(config.out_dir) != binding.at("index_identity").get<std::string>() ||
                directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>())
                throw Error("binding-changed", "Canonical authority or route changed.");
            guard_ancestor_bindings(root, home);
        };
        const LocalReaderQualification qualification{std::move(reader_snapshot),
            options.generation_admission, !request.prepare_session_only, request.maintenance_progress};
        *request.query_session = std::make_shared<LocalQuerySession>(config, workspace, workspace / "source-cache",
            result, authority, nullptr, qualification);
    }
    refresh_stage(request, "final-verification");
    if (options.generation_admission) options.generation_admission->verify_content(options);
    verify_route(loaded);
    result["phase_ms"] = {{"admission", admission_ms}, {"retrieval", retrieval_ms},
        {"final_verification", core::elapsed_ms_since(verification_started)}};
    delivery.summarize();
    if (result.dump(2).size() + 1 > 65536) throw Error("output-limit", "Attached route response exceeds the bounded view.");
    guard_ancestor_bindings(root, home);
    require_running();
    if ((attach || refresh) && local_ready) {
        store.recover_pending();
        if (!loaded || binding != *loaded) store.save(binding);
    }
    // Never wait for the writer fence while retaining the shared index lock.
    publication.reset();
    if (attach && request.manage_index && local_ready) {
        if (!marker.empty()) verify_marker_identity(workspace, binding, read_text(root / marker, 1024 * 1024, false), true);
        LocalPublication accepted(workspace, binding, config, true);
        accepted.enable(snapshot, options.profile.config_hash);
        if (profile_text.size() <= 96 * 1024)
            LocalProfileRevision(workspace, binding, accepted).remember(options.profile.config_hash, profile_text);
        if (!loaded) remember_index_generation(workspace, snapshot);
        result["publication"] = "managed";
        result["refresh_management"] = "local-service";
    }
    const auto qualify = [&] {
        if (!(attach || refresh) || !local_ready || result.at("readiness").at("quality_reuse").at("reused") == true) return;
        const auto read = core::lock_index_for_read(config.out_dir);
        LocalPublication final_grant(workspace, binding, config);
        if (final_grant.active()) final_grant.verify();
        const auto freshness = core::assess_index_freshness(options, true);
        core::require_current_index_or_throw(freshness);
        if (freshness.snapshot_id != snapshot)
            throw Error("query-snapshot-changed", "Publication changed before recording its qualification.");
        verify_route(binding);
        require_running();
        save_qualification(workspace, quality_binding, config, snapshot, result.at("readiness"), quality_key, options, marker_hash);
    };
    if (refresh) {
        auto tick = envelope("watch-tick", local_ready);
        tick.update({{"phase", local_ready ? "current" : "blocked"}, {"rebuilt", published},
            {"refresh_authority", grant.active() ? "local-canonical" : "external-publication-read-only"}, {"workspace_identity", binding.at("workspace_identity")},
            {"index", config.out_dir.string()}, {"snapshot_id", snapshot},
            {"canonical_ready", canonical_ready}, {"observer_sample_available", sampled},
            {"readiness_summary", result.at("readiness").at("summary")},
            {"quality_reuse", result.at("readiness").at("quality_reuse")},
            {"recovered", local_ready && repaired ? "primary-index" :
                local_ready && result.at("readiness").at("quality_reuse").at("cache_status") == "invalid" ? "quality-qualification" : ""},
            {"diagnostic_ids", result.at("readiness").at("diagnostic_ids")},
            {"prepared_new_snapshot", local_ready && loaded->at("prepared_snapshot") != binding.at("prepared_snapshot")},
            {"next_action", result.at("next_action")}});
        tick["quality_warning"] = result.at("quality_warning");
        tick["refresh_work"] = qualification_metrics.values;
        if (published_qualification && published_qualification->work.is_object())
            tick["refresh_work"].update(published_qualification->work);
        if (!local_ready) tick["error"] = error_json(Error("project-check-failed",
            "Canonical readiness checks failed.", readiness_diagnostic(result.at("readiness"))));
        if (!managed_observation.is_null()) tick["observation"] = managed_observation;
        if (tick.dump(2).size() + 1 > 65536) throw Error("output-limit", "Refresh result exceeds its bounded view.");
        qualify();
        if (idle_session) idle_session->remember(options, tick);
        return tick;
    }
    const auto watch_directory = workspace / "watch";
    if (present(watch_directory)) {
        result["watch"] = local_watch_status(watch_directory);
    }
    if (result.dump(2).size() + 1 > 65536) throw Error("output-limit", "Attached route response exceeds the bounded view.");
    qualify();
    return result;
    });
}
} // namespace

bool qualified_cache_image(const fs::path& data, const std::string& snapshot,
                           const std::string& profile, std::string_view bytes) {
    if (!current_index_generation(data, snapshot) || present(data / "state.pending") ||
        present(data / "qualification/state.pending")) return false;
    const auto saved = load_qualification(data);
    if (!saved || saved->at("snapshot_id") != snapshot || !saved->contains("source_image_seal")) return false;
    const auto binding = StateStore(data, false).load();
    if (!binding || binding->at("prepared_snapshot") != snapshot || binding->at("profile_config_hash") != profile ||
        saved->at("key") != qualification_key(*binding, profile)) return false;
    return saved->at("source_image_seal") == shin::context::source_image_seal(digest, bytes.size(),
        [&](std::size_t offset, std::span<char> block) {
            bytes.copy(block.data(), block.size(), offset);
        });
}

Json local_watch_status(const fs::path& directory) {
    StateStore controller(directory, false);
    Json result{{"running", controller.writer_present()}, {"state", nullptr}};
    try { result["state"] = controller.load(); }
    catch (const Error& error) {
        if (error.code != "state-changed") throw;
        // Watch progress is observational; authority is checked separately.
        result["state_error_code"] = error.code;
    }
    return result;
}

static Json local_project_impl(const LocalProjectRequest& input) {
    auto request = input;
    const bool initialize = request.command == "init";
    bool attach = request.command == "attach" || (initialize && request.observer_config.has_value());
    const bool refresh = request.command == "_refresh";
    const bool release = request.command == "refresh-release";
    const bool approve_profile = request.command == "profile-accept";
    const bool approve_marker = request.command == "marker-accept";
    const bool approve_config = request.command == "config-accept";
    const bool detach = request.command == "_detach" || request.command == "_detach-complete";
    const bool writer = initialize || attach || refresh || release || approve_profile || approve_marker || approve_config || detach;
    const bool followup = request.command == "inspect" || request.command == "read";
    if (!writer && request.command != "profile-review" && request.command != "status" && request.command != "query" && !followup)
        throw Error("invalid-arguments", "Supported local commands are init, attach, status, query, inspect and read.");
    if (followup) {
        if (request.snapshot.size() != 24 || !request.snapshot.starts_with("fnv1a64:") ||
            !std::all_of(request.snapshot.begin() + 8, request.snapshot.end(),
                [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            throw Error("invalid-source-snapshot", "Follow-up requires the exact snapshot_id returned by query.");
        if (request.path.empty() == request.record.empty() ||
            (request.command == "inspect" && !request.record.empty()) ||
            request.path.size() > 4096 || request.record.size() > 1024 ||
            request.path.find('\0') != std::string::npos || request.record.find('\0') != std::string::npos)
            throw Error("invalid-arguments", "Select one path, or one record ID for read, within the follow-up limits.");
    }
    if (request.command == "query" && (request.query.empty() || request.query.size() > 4096 ||
        request.query.find('\0') != std::string::npos))
        throw Error("invalid-query", "Query must contain 1..4096 bytes without NUL.");
    const auto root = fs::canonical(request.root);
    if (root == root.root_path()) throw Error("unsafe-root", "A filesystem root cannot be a project.");
    const auto root_identity = directory_identity(root);
    if (!request.maintenance_root_identity.empty() && request.maintenance_root_identity != root_identity)
        throw Error("refresh-root-changed", "The watched project directory was replaced.");
    const auto home = fs::absolute(request.home).lexically_normal();
    if (fs::weakly_canonical(home) != home || overlaps(home, root))
        throw Error("unsafe-home", "Private state must be outside the project, without symlink components.");
    const auto projects = home / "projects";
    const auto workspace = projects / digest(root.string());
    if (!request.maintenance_workspace_identity.empty() &&
        request.maintenance_workspace_identity != directory_identity(workspace, true))
        throw Error("refresh-workspace-changed", "The watched private workspace was replaced.");
    for (const auto& path : {home, projects})
        if (present(path)) (void)directory_identity(path, true);
    if (initialize || attach) check_local_identity(home,root,true);
    guard_ancestor_bindings(root, home);
    std::optional<Json> detected;
    std::unique_ptr<StateStore> binding_store;
    bool attached = false;
    if (present(workspace)) {
        for (const auto& path : {home, projects, workspace}) (void)directory_identity(path, true);
        // Detection and mutation share one lock: pending first publication is
        // not abandoned state while another initializer still owns the writer.
        if (writer) binding_store = std::make_unique<StateStore>(workspace, true);
        StateStore existing(workspace, false);
        detected = binding_store ? binding_store->load() : existing.load();
        guard_unbound_workspace(workspace, detected);
        attached = attached_binding(detected);
    }
    const bool packaged = packaged_managed_routes();
    const auto data_slot = workspace / "automatic";
    const auto bundled = bundled_profile_registry(current_executable_path());
    // Keep the original binding as the identity/rollback record. One private
    // slot carries the new package's selection, index, reader and qualification.
    // Its existence also fences later direct reads if enrollment is interrupted.
    if (!packaged && initialize && !attach && attached && request.profile_dir_explicit &&
        (!request.profile_dir || !fs::is_regular_file(*request.profile_dir / "generic-source.json")))
        throw Error("invalid-arguments", "A source build connects automatic projects using the kit registry with generic-source.json.");
    const bool primary_policy = detected && detected->value("source_selection", "") == "automatic-project-files";
    const bool primary_current = detected && current_automatic_primary(*detected, bundled);
    const bool private_slot = detected && !primary_current && (present(data_slot) || (packaged && primary_policy) ||
        (enrolled_source_root(root, home, workspace) &&
            (primary_policy || packaged || (present(workspace / "index-generation") && !current_index_generation(workspace)))) ||
        (initialize && !attach && (packaged || request.profile_dir_explicit)));
    const auto enrollment_key = private_slot ? local_binding_key(*detected, root, workspace) : std::string();
    if (private_slot) {
        check_local_identity(home, root);
        if (attach || approve_marker || approve_profile || approve_config || request.command == "profile-review")
            throw Error("binding-mode-conflict", "This enrollment uses automatic project files.");
        attached = false;
    }
    if (initialize && attached) attach = true;
    if (release && !attached)
        throw Error("refresh-grant-required", "Only an attached canonical route has a releasable grant.");
    if ((approve_profile || request.command == "profile-review") && !attached)
        throw Error("refresh-grant-required", "Only an attached canonical route supports profile approval.");
    if (approve_marker && !attached)
        throw Error("refresh-grant-required", "Only an attached canonical route supports marker approval.");
    if (approve_config && !attached)
        throw Error("binding-unavailable", "Only an attached canonical route supports configuration approval.");
    if (attach && request.profile_dir_explicit)
        throw Error("invalid-arguments", "Existing project settings own the profile; --profile-dir cannot override them.");
    if (initialize && request.marker && !attach)
        throw Error("invalid-arguments", "An existing project configuration is required with --marker; pass --observer-config FILE once.");
    if (attach && detected && !attached)
        throw Error("binding-mode-conflict", "Existing local bootstrap binding detected; use shin-ce init, not attach. Automatic conversion is disabled.");
    if (attach && !request.observer_config) {
        if (!detected || !attached) throw Error("invalid-arguments", "First attach requires --observer-config FILE; no configuration is guessed.");
        if (!detected->contains("observer_config") || !detected->at("observer_config").is_string())
            throw Error("binding-invalid", "Attached route configuration is missing from the binding.");
        request.observer_config = detected->at("observer_config").get<std::string>();
    }
    if (initialize || attach) {
        if (detected && !attached && !private_slot) verify_binding(*detected,root,root_identity,workspace);
        if (private_slot) ensure_private_directory(data_slot);
        guard_project_storage(home,root);
    }
    fs::path storage_target = home;
    std::uintmax_t storage_reservation = 1024ULL * 1024 * 1024;
    if (attach) {
        const auto config_file = fs::absolute(*request.observer_config).lexically_normal();
        const auto config = load_config(config_file);
        require_route_separation(config, config_file, root, home);
        guard_external_storage(home,root,config.out_dir);
        guard_external_storage(home,root,config.state_dir);
        storage_target = config.out_dir;
        storage_reservation = 2 * config.max_snapshot_bytes + 512ULL * 1024 * 1024;
    }
    if ((!writer || refresh) && !present(workspace)) {
        auto result = envelope(request.command, false);
        result.update({{"local_ready", false}, {"state", "not-initialized"}, {"next_action", "shin-ce init --offline"}});
        return result;
    }
    std::unique_ptr<LocalStorageReservation> storage_admission;
    if (initialize || attach) storage_admission = std::make_unique<LocalStorageReservation>(home,storage_target,storage_reservation,root);
    for (const auto& path : {home, projects, workspace}) {
        if (writer) ensure_private_directory(path);
        else (void)directory_identity(path, true);
    }
    if (!binding_store) binding_store = std::make_unique<StateStore>(workspace, writer);
    auto& enrollment = *binding_store;
    if (!writer && !attached && !request.query_session && enrollment.writer_present())
        throw Error("project-busy", "Project initialization is in progress.");
    auto loaded = enrollment.load();
    if (loaded != detected) throw Error("binding-changed", "Local route changed during detection; retry without replacing it.");
    guard_unbound_workspace(workspace, loaded);
    guard_ancestor_bindings(root, home);
    const auto lifecycle = local_project_lifecycle(workspace);
    if (request.maintenance_lifecycle_revision &&
        (lifecycle.phase != "active" || lifecycle.revision != *request.maintenance_lifecycle_revision))
        throw Error("project-detached", "Project lifecycle changed after update preparation was requested.");
    if (detach) {
        if (!loaded || loaded->value("root", "") != root.string() ||
            loaded->value("root_identity", "") != root_identity ||
            loaded->value("workspace_identity", "") != directory_identity(workspace, true))
            throw Error("binding-identity-changed", "Detach requires the original prepared project binding.");
        if (request.command == "_detach-complete") {
            if (lifecycle.phase != "detaching" && lifecycle.phase != "detached")
                throw Error("lifecycle-invalid", "Detach has not been prepared.");
            if (present(workspace / "watch") && StateStore(workspace / "watch", false).writer_present())
                throw Error("project-busy", "Project controller is still stopping.");
            set_local_project_lifecycle(workspace, *loaded, "detached");
        } else {
            if (lifecycle.phase != "detached") set_local_project_lifecycle(workspace, *loaded, "detaching");
            if (attached_binding(loaded) && !private_slot) (void)revoke_local_publication(workspace, *loaded);
            unenroll_local_project(home, *loaded);
        }
        auto result = envelope("detach", true);
        result.update({{"root", root.string()}, {"state", local_project_lifecycle(workspace).phase},
            {"data_preserved", true}, {"service_enrolled", false}, {"publication", "disabled"},
            {"next_action", "shin-ce init"}});
        return result;
    }
    if (lifecycle.phase != "active") {
        if (!initialize || lifecycle.phase != "detached")
            throw Error("project-detached", "Project is disconnected or still detaching; finish detach before explicit init.");
        if (!loaded || loaded->value("root", "") != root.string() || loaded->value("root_identity", "") != root_identity)
            throw Error("binding-identity-changed", "Reconnect requires the original project identity.");
    }
    if (release) {
        if (!loaded || !attached_binding(loaded)) throw Error("refresh-grant-required", "Only an attached canonical route has a releasable grant.");
        auto result = envelope("refresh-release", true);
        result.update(revoke_local_publication(workspace, *loaded));
        return result;
    }
    if (!loaded && (!writer || refresh)) throw Error("binding-unavailable", "Local project binding is missing.");
    if (attach || (attached_binding(loaded) && !private_slot)) {
        if (request.live_qualification && (!request.live_qualification->startup_snapshot.empty() ||
                                          request.live_qualification->await_publication))
            throw Error("project-updating", "Attached projects require their own admission checks.");
        auto result = attached_project(request, root, home, workspace, enrollment, loaded, lifecycle);
        if (initialize && result.at("ok") == true && lifecycle.phase == "detached") {
            const auto rebound = enrollment.load();
            if (!rebound) throw Error("binding-unavailable", "The reconnected project binding is missing.");
            set_local_project_lifecycle(workspace, *rebound, "active");
        }
        return result;
    }
    if (request.manage_index)
        throw Error("invalid-arguments", "New private projects already refresh automatically; --manage-index is only for an existing canonical route.");
    const auto data = private_slot ? data_slot : workspace;
    const auto guard_enrollment = [root, home, workspace, enrollment_key] {
        guard_ancestor_bindings(root, home);
        if (enrollment_key.empty()) return;
        const auto original = StateStore(workspace, false).load();
        if (!original || local_binding_key(*original, root, workspace) != enrollment_key)
            throw Error("binding-identity-changed", "Source enrollment changed during private preparation.");
    };
    const auto preparing = [&] {
        auto result = envelope(request.command, false);
        result.update({{"root", root.string()}, {"state", "preparing"}, {"local_ready", false},
            {"canonical_ready", false}, {"project_quality", "automatic"}, {"readiness_scope", "automatic-project-files"},
            {"next_action", "wait-for-local-refresh"}});
        return result;
    };
    std::unique_ptr<StateStore> derived_store;
    if (packaged && !bundled) throw Error("profiles-unavailable", "The package's automatic source policy is missing.");
    if (private_slot) {
        if (!initialize && !refresh && !present(data)) return preparing();
        if (writer) ensure_private_directory(data);
        derived_store = std::make_unique<StateStore>(data, writer);
        loaded = derived_store->load();
        if (!loaded && !writer) return preparing();
        if (!loaded && writer) {
            // A pending first save can be replayed. Unowned files may not be
            // mistaken for private output from this enrollment.
            derived_store->recover_pending();
            guard_unbound_workspace(data, std::nullopt);
        }
    }
    auto& store = derived_store ? *derived_store : enrollment;
    const bool new_locator = private_slot && packaged && loaded &&
        loaded->value("profile_dir", "") != bundled->string();
    if (loaded) verify_binding(*loaded, root, root_identity, workspace, enrollment_key, !new_locator);
    if (new_locator && !writer) return preparing();
    if (initialize) check_local_identity(home,root);
    const auto policy_registry = packaged ? bundled : request.profile_dir ? request.profile_dir : bundled;
    if (!loaded && !policy_registry) throw Error("profiles-unavailable", "The package's automatic source policy is missing.");
    const auto registry = loaded && !new_locator ? fs::path(loaded->at("profile_dir").get<std::string>()) :
                                  package_profile_registry(*policy_registry);
    if (overlaps(home, registry)) throw Error("unsafe-home", "Private state must be separate from the profile registry.");
    if (packaged && registry != *bundled)
        throw Error("binding-profile-conflict", "Private preparation requires this package's automatic source policy.");
    if (!packaged && loaded && request.profile_dir_explicit && request.profile_dir && package_profile_registry(*request.profile_dir) != registry)
        throw Error("binding-profile-conflict", "An existing project cannot silently switch profile registries.");
    const bool fresh_kit = !loaded || new_locator ||
        (loaded->contains("source_kit") && loaded->at("source_kit") != automatic_source_kit()) ||
        !source_generation_current(data, data / "index", loaded->at("prepared_snapshot").get<std::string>());
    // A kit cutoff (also on rollback) never decodes a previous kit's
    // publication to establish a base. Start its private generator from source.
    const bool first_refresh = refresh && (private_slot || packaged) &&
        (fresh_kit || loaded->at("prepared_snapshot") == "");
    if (request.live_qualification && !request.live_qualification->startup_snapshot.empty() &&
        (fresh_kit || !current_automatic_primary(*loaded, bundled) ||
         loaded->at("prepared_snapshot") != request.live_qualification->startup_snapshot ||
         store.writer_present() || enrollment.writer_present()))
        throw Error("project-updating", "The automatic source generation requires background admission.");
    const bool prepare = initialize || first_refresh;
    if (first_refresh)
        storage_admission = std::make_unique<LocalStorageReservation>(home, data / "index", storage_reservation, root,
                                                                     StorageUse::private_refresh);
    if ((private_slot || packaged) && !writer && fresh_kit) return preparing();
    const bool kit_policy = fresh_kit && (prepare || refresh) && bundled && *bundled == registry;
    const bool unfinished_import = prepare && loaded && loaded->at("prepared_snapshot") == "";
    // Resident qualification performs the strict project profile check after
    // generation admission. Check the bound profile definition here without
    // walking the same project before that qualification.
    const bool checking_automatic = refresh && !first_refresh && !fresh_kit && !unfinished_import;
    const auto policy_scope = (request.query_session && !writer) || checking_automatic ? core::ProfilePolicyScope::definition :
        core::ProfilePolicyScope::live_project;
    auto policy = core::inspect_profile_policy(root, registry, "generic-source",
        loaded && !unfinished_import && !kit_policy ? std::optional<std::string>(loaded->at("profile_config_hash").get<std::string>()) : std::nullopt,
        policy_scope);
    if (policy.at("ok") != true) {
        auto result = envelope(request.command, false);
        result.update({{"local_ready", false}, {"state", "invalid-policy"}, {"policy", std::move(policy)}});
        return result;
    }
    if (policy.at("fields").at("bootstrapOnly").at("value") != true ||
        policy.at("rule_sets").at("evalCases") != 0 || policy.at("rule_sets").at("packEvalCases") != 0)
        throw Error("unsupported-local-profile", "Do not bypass configured project quality gates through bootstrap.");
    Json binding = loaded ? *loaded : Json{{"schema_version", "shin.local-project-binding.v1"},
        {"root", root.string()}, {"root_identity", root_identity},
        {"workspace_identity", directory_identity(workspace, true)}, {"profile_dir", registry.string()},
        {"profile_config_hash", policy.at("revision").at("profile_config_hash")},
        {"core_version", SHIN_VERSION}, {"generator_version", core::kGeneratorVersion}, {"prepared_snapshot", ""}};
    const bool automatic = policy.at("fields").at("automaticProjectFiles").at("value") == true;
    if ((packaged || private_slot) && !automatic)
        throw Error("unsupported-local-profile", "This package requires automatic project file discovery.");
    if (new_locator) binding["profile_dir"] = registry.string();
    if (!loaded) {
        if (automatic) {
            binding["source_selection"] = "automatic-project-files";
            binding["source_kit"] = automatic_source_kit();
        }
        if (private_slot) {
            binding["enrollment_key"] = enrollment_key;
            binding["data_identity"] = directory_identity(data, true);
        }
    }
    // A source build can refresh a direct automatic binding in place. Record
    // its new kit together with the prepared snapshot, just as for the private
    // slot. Authority checks below compare the on-disk state with loaded.
    if (automatic && binding.contains("source_selection") && (prepare || refresh))
        binding["source_kit"] = automatic_source_kit();
    const bool bootstrap_policy_changed = (unfinished_import || kit_policy) &&
        binding.at("profile_config_hash") != policy.at("revision").at("profile_config_hash");
    if (bootstrap_policy_changed) binding["profile_config_hash"] = policy.at("revision").at("profile_config_hash");
    if (prepare) {
        store.recover_pending();
        if (!loaded) store.save(binding);
        for (const auto* name : {"index", "observer", "config"}) ensure_private_directory(data / name);
        StateStore config_store(data / "config", true);
        auto previous = config_store.load();
        const auto expected = observer_configuration(data, root, registry);
        if (previous && new_locator && previous->value("profile_dir", "") == loaded->at("profile_dir").get<std::string>()) {
            auto updated = *previous;
            updated["profile_dir"] = registry.string();
            if (!matches_bootstrap_configuration(updated, expected, fresh_kit))
                throw Error("binding-config-conflict", "Private configuration changed during package preparation.");
            config_store.recover_pending();
            config_store.save(expected);
            previous = expected;
        }
        if (previous && !matches_bootstrap_configuration(*previous, expected, fresh_kit))
            throw Error("binding-config-conflict", "Existing Observer configuration differs; no automatic overwrite.");
        config_store.recover_pending();
        if (!previous) config_store.save(expected);
    }
    StateStore config_reader(data / "config", false);
    auto config_document = config_reader.load();
    const auto bootstrap_policy = observer_configuration(data, root, registry);
    if (!config_document || !matches_bootstrap_configuration(*config_document, bootstrap_policy, fresh_kit))
        throw Error("binding-config-conflict", "Bound Observer configuration differs from local offline policy.");
    if (fresh_kit && (prepare || refresh) && *config_document != bootstrap_policy) {
        (void)config_from_json(*config_document, data / "config/state.json");
        StateStore configuration(data / "config", true);
        if (configuration.load() != config_document)
            throw Error("binding-config-conflict", "Bootstrap configuration changed before policy preparation.");
        configuration.recover_pending();
        configuration.save(bootstrap_policy);
        config_document = bootstrap_policy;
    }
    const auto config = config_from_json(bootstrap_policy, data / "config/state.json");
    const auto fresh_limits = fresh_kit ?
        std::make_optional(core::SnapshotLoadLimits{config.max_snapshot_bytes, config.max_file_bytes}) : std::nullopt;
    core::RuntimeOptions options;
    options.root = root;
    options.out_root = data / "index";
    // Share the resolved registry with the reader. The Homebrew opt locator
    // belongs in the persisted configuration and enrollment.
    options.profile_dir = config.profile_dir;
    options.profile = core::make_profile(config.profile, config.profile_dir);
    if (!options.profile.bootstrap_only || !options.profile.eval_cases.empty() || !options.profile.pack_eval_cases.empty())
        throw Error("unsupported-local-profile", "This local entry supports bootstrap only; use the canonical route for project quality gates.");
    if (options.profile.config_hash != binding.at("profile_config_hash").get<std::string>())
        throw Error("binding-profile-conflict", "Profile changed during local attachment.");
    if (prepare && automatic)
        options.incremental_sources = std::make_shared<core::IncrementalSources>(digest);
    const bool engine_changed = bootstrap_policy_changed || binding.at("core_version") != SHIN_VERSION ||
                                binding.at("generator_version") != core::kGeneratorVersion;
    const auto quality_key = qualification_key(binding, options.profile.config_hash, std::nullopt,
                                               refresh && request.refresh_session);
    std::shared_ptr<const core::GeneratedSnapshot> reader_snapshot;
    std::optional<PublishedQualification> published_qualification;
    const auto readiness_for_generation = [&](CurrentObservation* current = nullptr,
                                               RefreshMeasurements* metrics = nullptr) {
        refresh_stage(request, "qualification");
        return qualified_readiness(options, {}, config, data, binding, quality_key,
            published_qualification, metrics, request.query_session ? &reader_snapshot : nullptr, fresh_kit,
            request.maintenance_progress, current, request.live_qualification, lifecycle.revision,
            !request.prepare_session_only);
    };
    const auto qualify = [&](const Json& readiness) {
        if (readiness.at("ok") != true || readiness.at("quality_reuse").at("reused") != false) return;
        const auto receipt = save_qualification(data, binding, config, binding.at("prepared_snapshot"),
                                                readiness, quality_key, options);
        // Both the cold and published paths ran doctor. Only the committed
        // receipt, final binding and complete source audit can seed a reader.
        if (request.live_qualification && (!published_qualification ||
            readiness.at("quality_reuse").value("cache_status", "") == "published-candidate"))
            request.live_qualification->verified = live_check_identity(options, binding, config,
                                                                        lifecycle.revision, receipt);
    };
    if (refresh && !first_refresh) {
        const auto authority = [&] {
            if (request.maintenance_stop && request.maintenance_stop())
                throw Error("refresh-stopped", "Local refresh was stopped before publication.");
            guard_enrollment();
            if (require_local_project_active(workspace) != lifecycle)
                throw Error("project-detached", "Project lifecycle changed during refresh.");
            if (directory_identity(root) != root_identity || store.load() != loaded ||
                config_reader.load() != config_document ||
                directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
                directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>() ||
                core::make_profile("generic-source", registry).config_hash != options.profile.config_hash)
                throw Error("refresh-authority-changed", "Project, profile or configuration changed during refresh.");
        };
        const bool rebuildable_index = rebuildable_source_generator(binding.at("generator_version").get<std::string>());
        authority();
        if (engine_changed && !rebuildable_index)
            throw Error("refresh-engine-changed", "Review the installed kit and run init once after an engine upgrade.");
        recover_refresh_candidate(data);
        if (shin::generated_io::publication_in_progress(options.out_root)) {
            shin::generated_io::IndexLock recovery_writer(options.out_root, shin::generated_io::LockMode::exclusive,
                                                 shin::generated_io::LockTarget::writer);
            shin::generated_io::recover_snapshot(options.out_root, core::kGeneratedDir);
        }
        std::shared_ptr<LocalRefreshSession> idle_session;
        if (request.refresh_session && !engine_changed && !fresh_kit) {
            authority();
            if (!*request.refresh_session) *request.refresh_session = std::make_shared<LocalRefreshSession>();
            idle_session = *request.refresh_session;
            Json cached;
            if (idle_session->reuse(options, workspace, digest(quality_key + binding.dump() +
                    config_document->dump() + std::to_string(require_local_project_active(workspace).revision)),
                    cached, data, request.maintenance_change)) {
                authority();
                return cached;
            }
        }
        refresh_stage(request, "observation");
        CurrentObservation current;
        const bool capture = checking_automatic && options.profile.automatic_project_files;
        if (capture) current.stale_profile_hash = options.profile.config_hash;
        auto source_watch = capture ? watch_sources(options) : SourceWatch{};
        current.membership = source_watch.hint();
        if (current.membership && !fresh_kit && !engine_changed && !unfinished_import) {
            // Poll only the native sequence between batches. A lost stream
            // still takes the ordinary complete verification path.
            current.source_event = [source_watch] {
                return source_watch.changes->healthy() && source_watch.changes->sequence() != source_watch.epoch;
            };
            if (!request.maintenance_worktree.empty() && core::SourceReadBatch::supports_recheck())
                current.candidate_reads = std::make_unique<core::CandidateReads>(digest);
        }
        auto observation = capture ?
            sample_for_qualification(config, root_identity, current, request.maintenance_progress) :
            sample_worktree(config, root_identity, fresh_kit, request.maintenance_progress);
        std::optional<SnapshotRepairBase> repair;
        if (observation.at("status") == "error" && observation.at("reason_code").is_string() &&
            repairable_snapshot_error(observation.at("reason_code"))) {
            const auto read = core::lock_index_for_read(config.out_dir);
            repair = inspect_snapshot_repair(config, binding.at("prepared_snapshot"));
            observation = sample_worktree(config, root_identity, true, request.maintenance_progress);
        }
        auto result = envelope("watch-tick", true);
        result.update({{"index", options.out_root.string()}, {"observation", observation},
            {"rebuilt", false}, {"phase", "current"}, {"refresh_authority", "private-bootstrap"},
            {"workspace_identity", binding.at("workspace_identity")}, {"recovery_pending", repair.has_value()}});
        if (observation.at("status") != "current" && observation.at("status") != "stale" &&
            !((repair || fresh_kit) && observation.at("status") == "unpublished")) {
            result.update({{"ok", false}, {"phase", "blocked"}});
            result["error"] = source_observation_error(observation);
            return result;
        }
        bool rebuild_derived_outputs = false;
        if (!fresh_kit && observation.at("snapshot_current") == true &&
            binding.at("prepared_snapshot") == observation.at("snapshot_id")) {
            const auto read = current.lock ? nullptr : core::lock_index_for_read(options.out_root);
            const auto readiness = readiness_for_generation(current.lock ? &current : nullptr);
            if (readiness.at("ok") == true) {
                refresh_stage(request, "final-verification");
                try {
                    if (capture) options.generation_admission->verify_refresh_content(options);
                    else options.generation_admission->verify_content(options);
                } catch (const core::CliError&) {
                    // A concurrent detach or policy change outranks a source retry.
                    authority();
                    throw;
                }
                authority();
                qualify(readiness);
                copy_bootstrap_notices(result, readiness);
                if (idle_session) idle_session->remember(options, result);
                return result;
            }
            if (!capture || !needs_derived_output_rebuild(readiness))
                throw Error("refresh-not-current", "Current sources no longer qualify their generated output.",
                            validation_diagnostic(readiness));
            rebuild_derived_outputs = true;
        }
        auto expected = !current.lock ? std::move(current.sources) : nullptr;
        auto candidate_reads = expected ? std::move(current.candidate_reads) : nullptr;
        auto edits = std::move(current.selection_edits);
        const auto closed_policy = expected && !repair ? current.stale_profile_valid : std::nullopt;
        current = {}; // never hold the observation lock across a publication
        if (checking_automatic) {
            // Always reread the bound policy. Only a strict check inside the
            // just-completed closing walk can supply the live project result.
            const auto scope = closed_policy.has_value() ? core::ProfilePolicyScope::definition
                                                        : core::ProfilePolicyScope::live_project;
            if (core::inspect_profile_policy(root, registry, "generic-source",
                    options.profile.config_hash, scope).at("ok") != true || closed_policy == false)
                throw Error("invalid-policy", "The live project does not satisfy its required source policy.");
        }
        if (request.maintenance_worktree != observation.at("worktree_id").get<std::string>()) {
            if (expected && request.live_qualification && observation.at("status") == "stale" &&
                !repair && !fresh_kit && !engine_changed && core::worktree_observation_complete(expected->inventory)) {
                const auto metadata = core::worktree_metadata_payload(expected->inventory);
                if (!metadata.empty()) {
                    request.live_qualification->selection_inventory = digest(metadata);
                    request.live_qualification->selection_edits = checking_automatic
                        ? LocalEditIndex::content_proof(expected->inventory, edits) : std::move(edits);
                }
            }
            result["phase"] = "coalescing";
            return result;
        }
        store.recover_pending();
        authority();
        if (fresh_kit || rebuild_derived_outputs || observation.at("snapshot_current") != true) {
            Json previous;
            if (automatic) {
                options.incremental_sources = std::make_shared<core::IncrementalSources>(digest);
                if (!repair && !fresh_kit && !engine_changed && !unfinished_import && !rebuild_derived_outputs) {
                    try {
                        const auto saved = load_qualification(data);
                        if (saved && saved->contains("source_image_seal") && saved->at("key") == quality_key &&
                            saved->at("snapshot_id") == binding.at("prepared_snapshot") &&
                            saved->at("quality_warning").is_null()) previous = *saved;
                    } catch (const Error& error) {
                        if (!damaged_derived_content(error) && error.code != "qualification-invalid") throw;
                    }
                }
            }
            published_qualification = publish_refreshed(options, config, data, home, request.maintenance_worktree,
                authority, nullptr, repair, {}, request.maintenance_progress, {}, previous,
                previous.is_object() ? std::move(expected) : nullptr, idle_session.get(), std::move(source_watch),
                std::move(candidate_reads));
            result["rebuilt"] = true;
            result["refresh_work"] = published_qualification->work;
        }
        const bool capture_publication = capture && published_qualification && !repair && !engine_changed;
        if (capture_publication) {
            current = std::move(published_qualification->observation);
            if (!current.membership) current.membership = source_membership_observation(options);
        }
        const auto observed = capture_publication ? record_for_qualification(config, current) :
            run_observer(config, 1, [] { return false; });
        if (capture_publication) result["refresh_work"]["transfer_observation_reused"] = current.transferred;
        const auto read = current.lock ? nullptr : core::lock_index_for_read(options.out_root);
        RefreshMeasurements publication_metrics;
        const auto readiness = readiness_for_generation(current.lock ? &current : nullptr, &publication_metrics);
        for (const auto* key : {"qualification_doctor_ms", "qualification_freshness_ms"})
            if (publication_metrics.values.contains(key)) result["refresh_work"][key] = publication_metrics.values.at(key);
        if (readiness.at("ok") != true)
            throw Error("refresh-not-current", "Source changed during refresh; no current context is declared.",
                        validation_diagnostic(readiness));
        refresh_stage(request, "source-cache");
        const auto source_guard = [&] {
            const auto current = sample_worktree(config, root_identity);
            if (current.at("status") == "stale" && current.at("worktree_id") != observed.at("observation").at("worktree_id"))
                throw Error("refresh-superseded", "Source changed during search preparation.");
        };
        const auto snapshot = complete_generation_preparation(options,
            {config.state_dir / "source-cache", fresh_limits, published_qualification ? &*published_qualification : nullptr},
            {authority, source_guard, authority});
        binding["prepared_snapshot"] = snapshot;
        binding["core_version"] = SHIN_VERSION;
        binding["generator_version"] = core::kGeneratorVersion;
        store.save(binding);
        qualify(readiness);
        remember_index_generation(data, snapshot);
        result["phase"] = "current";
        result["recovered"] = repair ? "primary-index" : "";
        result["recovery_pending"] = false;
        result["snapshot_id"] = snapshot;
        result["observation"] = observed.at("observation");
        copy_bootstrap_notices(result, readiness);
        return result;
    }
    // Initial bootstrap may not have an index/lock yet; established readers
    // retain the same publication fence as attached projects.
    // Init can replace an owned outdated index; normal reads still refuse it.
    const bool usable_index = prepare && (engine_changed || fresh_kit) ? false : core::generated_index_available(options);
    auto publication = usable_index ? core::lock_index_for_read(options.out_root) : nullptr;
    // Read the new generation under the same uninterrupted publication lock
    // as normal admission. A progress notification grants no access. Only
    // the publisher's final, committed binding can admit this observation.
    std::optional<CurrentObservation> preloaded;
    std::shared_ptr<core::PreloadedSourceCache> early_cache;
    if (auto* live = request.live_qualification; live && live->await_publication) {
        if (writer || !request.query_session || request.prepare_session_only || !publication || !automatic ||
            fresh_kit || engine_changed || !current_automatic_primary(binding, bundled))
            throw Error("project-updating", "Reader preload requires an active automatic project.");
        auto& reader_input = preloaded.emplace();
        reader_input.lock = std::move(publication);
        {
            // Only the overlapping work competes with the publisher.
            core::ScopedWorkerLimit limited(2);
            refresh_stage(request, "preload-snapshot");
            reader_input.membership = source_membership_observation(options);
            reader_input.reader = core::GeneratedSnapshot::load_for_qualification(options,
                {config.max_snapshot_bytes, config.max_file_bytes}, reader_input.snapshot.emplace());
            refresh_stage(request, "preload-sources");
            reader_input.sources = std::make_unique<core::AuditedWorktree>();
            reader_input.sources->inventory = core::observe_worktree(options,
                &reader_input.sources->audit, reader_input.membership, &reader_input.snapshot->source_facts);
            if (!core::worktree_observation_complete(reader_input.sources->inventory))
                throw Error("project-updating", "Incomplete reader preload.");
            // The graph belongs only to these immutable bytes. No session,
            // cache mutation or serving authority exists before confirmation.
            refresh_stage(request, "preload-graph");
            auto route = options;
            route.generated_snapshot = reader_input.reader;
            (void)core::reader_source_graph(route);
            refresh_stage(request, "preload-generation");
            reader_input.pending_reader.emplace(options, *reader_input.snapshot, reader_input.membership,
                                                std::move(reader_input.sources), reader_input.reader);
        }
        refresh_stage(request, "publication-wait");
        auto [committed, proof] = live->await_publication([&](auto deadline) {
            // The publisher released its cache lock. No result or binding is
            // accepted here. A miss still goes through normal cache opening.
            refresh_stage(request, "preload-cache");
            try {
                early_cache = core::preload_source_cache(options, config.state_dir / "source-cache", digest, deadline);
            } catch (const core::CliError&) {
                early_cache.reset();
            } catch (const fs::filesystem_error&) {
                early_cache.reset();
            }
            refresh_stage(request, "publication-wait");
        });
        binding["prepared_snapshot"] = committed;
        guard_enrollment();
        if (proof.empty() || committed != reader_input.snapshot->snapshot_id || committed != reader_input.reader->id() ||
            store.load() != std::optional<Json>(binding) || config_reader.load() != config_document ||
            require_local_project_active(workspace) != lifecycle || !current_index_generation(data, committed) ||
            directory_identity(root) != root_identity ||
            directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>())
            throw Error("project-updating", "Preloaded reader does not match the committed publication.");
        live->prior = std::move(proof);
    }
    auto readiness = prepare && (engine_changed || fresh_kit) ? Json() :
        readiness_for_generation(preloaded ? &*preloaded : nullptr);
    if (preloaded && (!request.live_qualification->reused || !reader_snapshot))
        throw Error("project-updating", "Reader preload did not match the publisher's independent checks.");
    bool rebuilt = false;
    if (prepare) {
        if (engine_changed || fresh_kit || readiness.at("ok") != true) {
            guard_enrollment();
            if (request.maintenance_stop && request.maintenance_stop())
                throw Error("refresh-stopped", "Private preparation stopped before publication.");
            if (local_project_lifecycle(workspace) != lifecycle)
                throw Error("project-detached", "Enrollment changed before private preparation.");
            publication.reset();
            refresh_progress(request.maintenance_progress, "candidate-build");
            const auto build = core_result([&] { return core::run_build(options); });
            if (build.at("ok") != true) throw Error("build-failed", "Native project publication failed.");
            rebuilt = true;
        }
        if (!publication) publication = core::lock_index_for_read(options.out_root);
        guard_enrollment();
        if (directory_identity(root) != root_identity)
            throw Error("binding-identity-changed", "Project identity or adoption changed during init.");
        refresh_progress(request.maintenance_progress, "candidate-validation");
        if (rebuilt && options.profile.automatic_project_files) {
            CurrentObservation current;
            current.membership = source_membership_observation(options);
            (void)record_for_qualification(config, current);
            readiness = readiness_for_generation(current.lock ? &current : nullptr);
        } else {
            (void)run_observer(config, 1, [] { return false; });
            readiness = readiness_for_generation();
        }
        if (readiness.at("ok") == true) {
            refresh_progress(request.maintenance_progress, "source-cache");
            const auto snapshot = complete_generation_preparation(options,
                {config.state_dir / "source-cache", fresh_limits}, {},
                ExpectedGeneration{readiness.at("freshness").at("snapshot_id"), "Publication changed during search preparation."});
            binding["core_version"] = SHIN_VERSION;
            binding["generator_version"] = core::kGeneratorVersion;
            binding["prepared_snapshot"] = snapshot;
            if (store.load() != std::optional<Json>(binding)) store.save(binding);
            if (rebuilt) remember_index_generation(data, snapshot);
        }
    }
    const auto observer = observer_status(config);
    const bool sampled = !observer.at("state").is_null();
    if (sampled && observer.at("state").at("root_identity") != root_identity)
        throw Error("binding-identity-changed", "Observer belongs to a different project directory.");
    const bool prepared = readiness.contains("freshness") &&
        binding.at("prepared_snapshot") == readiness.at("freshness").at("snapshot_id");
    const bool ready = readiness.at("ok") == true && sampled && prepared &&
        (!engine_changed || prepare) && (!fresh_kit || prepare);
    auto result = envelope(request.command, ready);
    LocalContextDelivery delivery(result, config);
    result["source_scope"] = core::source_discovery_scope(options.profile);
    result.update({{"local_ready", ready}, {"state", ready ? "local-ready" : "needs-init"},
        {"canonical_ready", false}, {"project_quality", automatic ? "automatic" : "not-configured"},
        {"readiness_scope", automatic ? "automatic-project-files" : "local-bootstrap-not-project-quality-qualification"},
        {"project_id", config.binding.at("project_id")}, {"workspace_id", config.binding.at("workspace_id")},
        {"root", root.string()}, {"index", options.out_root.string()},
        {"profile_config_hash", binding.at("profile_config_hash")}, {"rebuilt", rebuilt},
        {"readiness", readiness}, {"synchronization", "disabled"},
        {"next_action", ready ? "shin-ce query" : "shin-ce init --offline"}});
    const auto watch_directory = workspace / "watch";
    if (present(watch_directory)) {
        result["watch"] = local_watch_status(watch_directory);
        if (!ready && result.at("watch").at("running") == true) result["next_action"] = "wait-for-local-refresh";
    }
    if (ready && request.command == "query") {
        add_query_context(delivery, options, config, request.query);
    }
    if (ready && followup) add_followup_context(delivery, config, request, options, binding.at("prepared_snapshot"));
    if (ready && request.query_session) {
        // Resident readers fence the published index and compare committed
        // authority before/after. An unchanged maintenance writer is not a
        // source change; its lock alone must not evict this generation.
        const auto authority = [config = Config(config), workspace = workspace, binding = Json(binding), root = root,
                                data, guard_enrollment, config_document = config_document,
                                data_identity = binding.at(private_slot ? "data_identity" : "workspace_identity").get<std::string>(),
                                settings_identity = directory_identity(data / "config", true),
                                output_identity = directory_identity(config.out_dir), lifecycle = lifecycle,
                                profile_check = ReaderProfileCheck(config, binding.at("profile_config_hash").get<std::string>())] {
            if (require_local_project_active(workspace) != lifecycle)
                throw Error("project-detached", "Project lifecycle changed; prepare a new resident reader.");
            guard_enrollment();
            if (!StateStore::matches_project_state(data, data_identity, binding, settings_identity, config_document) ||
                !profile_check.current(config, binding.at("profile_config_hash").get_ref<const std::string&>()) ||
                directory_identity(root) != binding.at("root_identity").get<std::string>() ||
                directory_identity(workspace, true) != binding.at("workspace_identity").get<std::string>() ||
                directory_identity(config.out_dir) != output_identity ||
                directory_identity(config.state_dir, true) != config.binding.at("state_identity").get<std::string>())
                throw Error("binding-changed", "Private authority or route changed.");
        };
        if (!preloaded && request.live_qualification)
            early_cache = std::move(request.live_qualification->cold_cache);
        const LocalReaderQualification qualification{std::move(reader_snapshot),
            options.generation_admission, !request.prepare_session_only, request.maintenance_progress,
            early_cache.get(), early_cache ? request.live_qualification->committed_cache_seal : std::string_view{}};
        *request.query_session = std::make_shared<LocalQuerySession>(config, workspace, config.state_dir / "source-cache",
            result, authority, nullptr, qualification);
    }
    // Native-only observation also lets reader races be tested at this boundary.
    refresh_progress(request.maintenance_progress, "final-verification");
    if (options.generation_admission) options.generation_admission->verify_content(options);
    guard_enrollment();
    if (local_project_lifecycle(workspace) != lifecycle || directory_identity(root) != root_identity ||
        store.load() != std::optional<Json>(binding) || config_reader.load() != config_document)
        throw Error("binding-changed", "Project binding changed before returning the result.");
    if (preloaded) {
        // A new receipt can describe the same snapshot. Confirm the exact
        // decision once more before the session leaves this invocation.
        const auto receipt = load_qualification(data);
        if (!receipt || live_check_identity(options, binding, config, lifecycle.revision, *receipt) !=
                request.live_qualification->prior)
            throw Error("project-updating", "Publication changed during reader confirmation.");
    }
    if (!prepare && !request.query_session && store.writer_present())
        throw Error("project-busy", "Project maintenance is in progress; retry the request.");
    if (result.dump(2).size() + 1 > 65536) throw Error("output-limit", "Response exceeds the bounded local view; narrow the query.");
    if (prepare && ready) qualify(readiness);
    if (initialize && ready && lifecycle.phase == "detached")
        set_local_project_lifecycle(workspace, binding, "active");
    if (first_refresh) {
        if (!ready) throw Error("refresh-validation-failed", "Automatic source preparation did not qualify.", validation_diagnostic(readiness));
        Json tick{{"ok", true}, {"command", "watch-tick"}, {"phase", "current"}, {"rebuilt", rebuilt},
            {"index", options.out_root.string()}, {"observation", observer.at("state").at("observation")},
            {"refresh_authority", "private-bootstrap"}, {"workspace_identity", binding.at("workspace_identity")},
            {"snapshot_id", binding.at("prepared_snapshot")}};
        copy_bootstrap_notices(tick, readiness);
        return tick;
    }
    return result;
}

bool local_preparation_recorded(const Json& original, const fs::path& root, const fs::path& workspace) {
    if (!original.value("prepared_snapshot", "").empty()) return true;
    // A first import may fail after recording its binding but before a
    // reader is ready. A new kit writes its own receipt in the automatic
    // slot. The original must stay untouched for rollback and stable IDs.
    if (original.value("schema_version", "") != "shin.local-project-binding.v1" ||
        original.value("source_selection", "") != "automatic-project-files") return false;
    const auto data = workspace / "automatic";
    if (!present(data)) return false;
    const auto bundled = bundled_profile_registry(current_executable_path());
    if (current_automatic_primary(original, bundled) || (packaged_managed_routes() && !bundled)) return false;
    const auto identity = directory_identity(root);
    verify_binding(original, root, identity, workspace, {}, false);
    const auto active = StateStore(data, false).load();
    if (!active || !current_automatic_primary(*active, bundled)) return false;
    verify_binding(*active, root, identity, workspace, local_binding_key(original, root, workspace));
    const auto snapshot = active->at("prepared_snapshot").get<std::string>();
    return !snapshot.empty() && active->at("generator_version") == core::kGeneratorVersion &&
           active->at("core_version") == SHIN_VERSION && current_index_generation(data, snapshot);
}

Json local_project(const LocalProjectRequest& request) {
    refresh_stage(request, "admission");
    const auto before = core::generation_execution_count();
    std::shared_ptr<LocalQuerySession> prepared;
    auto admitted = request;
    if (request.query_session) {
        request.query_session->reset();
        admitted.query_session = &prepared;
    }
    auto result = local_project_impl(admitted);
    if ((request.command == "init" || request.command == "attach") && result.at("ok") == true)
        result["identity"] = local_identity(request,true);
    result["work_performed"] = {{"full_generations", core::generation_execution_count() - before}};
    if (result.dump(2).size() + 1 > 65536)
        throw Error("output-limit", "Response exceeds the bounded local view.");
    if (request.query_session && result.at("ok") == true) {
        // The admission's final content audit needs the preparing thread's
        // classifications too. Transfer them only as the reader leaves it.
        if (prepared) prepared->take_classifications();
        *request.query_session = std::move(prepared);
    }
    return result;
}

namespace {
// Keep the early retries short. Only a settled, continuously monitored private
// index steps past the regular 15-second reconciliation delay.
constexpr std::array<unsigned, 7> kIdleDelaysMs{1000, 2000, 4000, 8000, 15000, 30000, 60000};
constexpr unsigned kRegularIdleLimit = 4;
// One early observation and one confirmation per quiet generation. Neither
// changes the two-observation publication rule or a failed check's backoff.
constexpr auto kEditConfirmation = std::chrono::milliseconds(100);

// A scheduling hint, never a readiness decision. No new kit, pending
// publication or manual grant may take the read-only startup path.
std::string startup_snapshot(const LocalProjectRequest& input, const fs::path& workspace) {
    try {
        const auto original = StateStore(workspace, false).load();
        if (!original) return {};
        const auto bundled = bundled_profile_registry(current_executable_path());
        const bool primary = current_automatic_primary(*original, bundled);
        const auto data = primary ? workspace : workspace / "automatic";
        if (!primary && !present(data)) return {};
        const auto binding = primary ? original : StateStore(data, false).load();
        if (!binding || !current_automatic_primary(*binding, bundled)) return {};
        verify_binding(*binding, input.root, input.maintenance_root_identity, workspace,
                       primary ? std::string{} : local_binding_key(*original, input.root, workspace));
        const auto snapshot = binding->at("prepared_snapshot").get<std::string>();
        if (snapshot.empty() || !current_index_generation(data, snapshot) ||
            present(workspace / "state.pending") || present(data / "state.pending") ||
            present(data / "config/state.pending") || present(data / "qualification/state.pending") ||
            present(data / "refresh/candidate") || present(data / "refresh/state.pending") ||
            shin::generated_io::publication_in_progress(data / "index")) return {};
        if (present(data / "refresh")) {
            const auto owner = StateStore(data / "refresh", false).load();
            if (!owner || *owner != Json{{"schema_version", "shin.local-refresh-candidate.v1"},
                                        {"phase", "idle"}, {"identity", ""}}) return {};
        }
        const auto receipt = load_qualification(data);
        return receipt && receipt->at("snapshot_id") == snapshot ? snapshot : std::string{};
    } catch (const std::exception&) { return {}; } // Normal admission owns recovery and typed errors.
}

class LocalWatch {
public:
    LocalWatch(LocalProjectRequest input, const std::function<bool()>& stopped, LocalRefresh execute,
               std::function<void()> wake, const LocalEnrollmentHooks& enrollment, bool defer = false)
        : request(std::move(input)), refresh(std::move(execute)), notify(std::move(wake)) {
        request.command = "_refresh";
        request.home = fs::absolute(request.home).lexically_normal();
        const auto identity = directory_identity(request.root);
        if (!request.maintenance_root_identity.empty() && request.maintenance_root_identity != identity)
            throw Error("registry-binding-changed", "Enrolled source directory identity changed.");
        request.maintenance_root_identity = identity;
        request.maintenance_stop = stopped;
        const auto workspace = request.home / "projects" / digest(request.root.string());
        const auto lifecycle = require_local_project_active(workspace);
        if (!refresh) request.refresh_session = &idle_session;
        const auto snapshot = refresh && enrollment.start_reader && enrollment.reader_starting ?
            startup_snapshot(request, workspace) : std::string{};
        if (defer && snapshot.empty()) {
            pending_lifecycle = lifecycle;
            return;
        }
        const auto admission = snapshot.empty() ? (refresh ? refresh(request) : local_project(request)) :
            Json{{"refresh_authority", "private-bootstrap"}, {"workspace_identity", directory_identity(workspace, true)}};
        install(admission, lifecycle, snapshot, enrollment);
    }

    bool enrolling() const { return pending_lifecycle.has_value(); }
    bool refreshing() const { return started.has_value(); }
    bool deferred() const { return prepared_turn.has_value(); }
    const LocalProjectRequest& project() const { return request; }
    bool begin_admission(LocalRefreshDispatch& dispatch, const RefreshIntent& intent) {
        const auto workspace = request.home / "projects" / digest(request.root.string());
        if (require_local_project_active(workspace) != *pending_lifecycle)
            throw Error("project-detached", "Project lifecycle changed before controller admission.");
        if (!dispatch.begin_refresh(request, intent)) return false;
        started = std::chrono::steady_clock::now();
        return true;
    }
    bool finish_admission(LocalRefreshDispatch& dispatch, const LocalEnrollmentHooks& enrollment) {
        auto admission = dispatch.collect_refresh(request.root);
        if (!admission) return false;
        started.reset();
        install(*admission, *pending_lifecycle, {}, enrollment);
        pending_lifecycle.reset();
        return true;
    }

private:
    void install(const Json& admission, const LocalProjectLifecycle& lifecycle, const std::string& snapshot,
                 const LocalEnrollmentHooks& enrollment) {
        const auto workspace = request.home / "projects" / digest(request.root.string());
        if (!admission.contains("refresh_authority") ||
            (admission.at("refresh_authority") != "private-bootstrap" &&
             admission.at("refresh_authority") != "external-publication-read-only" &&
             admission.at("refresh_authority") != "local-canonical"))
            throw Error("refresh-binding-required", "Initialize every local project before watching it.");
        if (!request.maintenance_workspace_identity.empty() &&
            request.maintenance_workspace_identity != admission.at("workspace_identity").get<std::string>())
            throw Error("refresh-workspace-changed", "The enrolled workspace changed during controller admission.");
        request.maintenance_workspace_identity = admission.at("workspace_identity").get<std::string>();
        StateStore binding_writer(workspace, true, request.maintenance_workspace_identity, false);
        if (require_local_project_active(workspace) != lifecycle)
            throw Error("project-detached", "Project lifecycle changed during watch admission.");
        if (directory_identity(workspace, true) != request.maintenance_workspace_identity)
            throw Error("refresh-workspace-changed", "The private workspace changed during controller admission.");
        const auto directory = workspace / "watch";
        ensure_private_directory(directory);
        controller = std::make_unique<StateStore>(directory, true);
        std::optional<Json> previous;
        bool recovered = false;
        try { previous = controller->load(); }
        catch (const Error& error) {
            if (!damaged_derived_content(error)) throw;
            recovered = true;
        }
        if (previous) {
            if (previous->is_object() && previous->contains("root") && previous->at("root").is_string() &&
                previous->at("root") != request.root.string())
                throw Error("watch-state-invalid", "Controller metadata belongs to a different project.");
            if (!previous->is_object() ||
                previous->value("schema_version", Json(nullptr)) != "shin.local-watch-state.v1" ||
                previous->value("root", Json(nullptr)) != request.root.string() ||
                !previous->contains("phase") || !previous->at("phase").is_string()) {
                previous.reset();
                recovered = true;
            }
        }
        controller->recover_pending();
        const auto admission_recovery = admission.value("recovered", "");
        const bool admission_recovered = admission_recovery == "quality-qualification" || admission_recovery == "primary-index";
        // Notifications only accelerate the next full check. A bounded periodic
        // check still covers external policy/authority files and missed events.
        changes = make_monitor();
        epoch = changes->sequence();
        state = {{"schema_version", "shin.local-watch-state.v1"}, {"root", request.root.string()},
            {"phase", "starting"}, {"ticks", 0}, {"publications", 0}, {"preparations", 0}, {"failures", 0},
            {"superseded_refreshes", 0}, {"suspended_refreshes", 0},
            {"recoveries", unsigned(recovered) + unsigned(admission_recovered)},
            {"last_recovery", recovered ? "watch-state" : admission_recovered ? admission_recovery : ""},
            {"previous_run_interrupted", previous && previous->value("phase", "") != "stopped"},
            {"last_result", admission.value("phase", "") == "partial" ? admission : Json(nullptr)},
            {"refresh_authority", admission.at("refresh_authority")},
            {"observed_at_ms", now_ms()}};
        if (!snapshot.empty()) enrollment.start_reader(request, snapshot, lifecycle.revision);
    }

public:
    bool pending(std::uint64_t samples) const {
        return controller && (samples == 0 || state.at("ticks").get<std::uint64_t>() < samples);
    }

    bool selection_retry_due(const LocalRefreshDispatch* dispatch, RefreshIntent::Clock::time_point now,
                             RefreshIntent::Clock::time_point& deadline) const {
        if (!dispatch || !may_retry_for_selection || failures || storage_retry ||
            monitor_requalification || !changes->healthy() || !dispatch->selection_waiting(request.root)) return false;
        const auto retry = last_completed + kEditConfirmation;
        if (now >= retry) return true;
        deadline = std::min(deadline, retry);
        return false;
    }

    bool ready(const LocalRefreshDispatch* dispatch, RefreshIntent::Clock::time_point& reader_deadline) {
        const auto now = std::chrono::steady_clock::now();
        if (changes->sequence() != epoch || !changes->healthy()) {
            epoch = changes->sequence();
            dirty = true;
            idle_checks = 0;
            // Loss of native notifications restores the regular scan cadence,
            // never a 20ms scan storm or indefinite suppression of refresh.
            if (!failures && !storage_retry) {
                const bool fresh_change = changes->healthy() && !changed_during_check &&
                    (state.at("phase") == "current" || state.at("phase") == "partial");
                due = std::min(due, last_completed + (fresh_change ? kEditConfirmation : std::chrono::milliseconds(1000)));
            }
        }
        // Do not move the ordinary timer. If the waiter leaves before
        // capacity is granted, withdraw only its early place in the queue.
        // A prepared turn already owns the durable checking state.
        if (now < due && !prepared_turn && !selection_retry_due(dispatch, now, reader_deadline)) {
            queued.reset();
            return false;
        }
        if (!queued && !prepared_turn) queued = now;
        return true;
    }

    RefreshIntent intent(bool interactive) const {
        if (prepared_turn) {
            auto turn = *prepared_turn;
            turn.interactive = interactive;
            if (dirty && turn.cause == RefreshCause::periodic) turn.cause = RefreshCause::change;
            return turn;
        }
        const auto& phase = state.at("phase");
        const auto cause = failures || storage_retry ? RefreshCause::retry :
            phase == "starting" ? RefreshCause::initial :
            phase == "coalescing" ? RefreshCause::publication :
            dirty ? RefreshCause::change : RefreshCause::periodic;
        return {cause, interactive, queued.value_or(RefreshIntent::Clock::time_point{})};
    }

    // Give a due watch its normal turn before retrying an admission.
    // A stale observation also gets a chance to confirm the worktree.
    // The fixed cutoff bounds this to two samples even under continuous edits.
    bool precedes_retry(std::chrono::steady_clock::time_point cutoff) const {
        if (due <= cutoff) return true;
        return previous_completed < cutoff && !storage_retry &&
               state.at("phase") == "coalescing" && !request.maintenance_worktree.empty();
    }

    void wake_for_reader() {
        // A lost reader is not a source notification. Wake an idle controller,
        // retaining its normal coalescing floor and all failure/storage backoff.
        if (controller && !failures && !storage_retry)
            due = std::min(due, last_completed + std::chrono::seconds(1));
    }

    void begin_check(std::chrono::steady_clock::time_point start, const std::function<void()>& checking,
                     RefreshIntent& turn) {
        if (!changes->healthy()) last_monitor_error = changes->failure_reason();
        if (!changes->healthy() && start >= next_monitor_retry) {
            // Recreate only the observation stream, never authority or indexes.
            // The new stream must exist before the full reconciliation below.
            next_monitor_retry = start + std::chrono::seconds(30);
            try { if (directory_identity(request.root) == request.maintenance_root_identity) {
                auto replacement = make_monitor();
                if (replacement->healthy()) {
                    changes = std::move(replacement);
                    epoch = changes->sequence();
                    idle_checks = 0;
                    monitor_requalification = true;
                    ++monitor_restarts;
                }
            } } catch (const std::exception&) {
                if (last_monitor_error.empty()) last_monitor_error = "monitor-restart-failed";
                // The normal refresh below reports identity/source errors. A
                // failed observation-stream retry must not retire its controller.
            }
        }
        tick_before = state.at("ticks").get<std::uint64_t>();
        if (storage_retry) controller->recover_pending();
        // Only a turn that started outside a burst may advance a retry.
        // Persisted checking and dispatch deferrals belong to this same turn.
        const auto& phase = state.at("phase");
        may_retry_for_selection = phase == "starting" || phase == "current" || phase == "partial";
        state["phase"] = "checking";
        const auto before_write = RefreshIntent::Clock::now();
        controller->save(state);
        turn.write_completed = RefreshIntent::Clock::now();
        turn.storage_ms = std::chrono::duration<double, std::milli>(turn.write_completed - before_write).count();
        storage_retry = false;
        state["state_persisted"] = true;
        if (checking) checking();
    }

    void sample(bool continuous, const std::function<void()>& checking, LocalRefreshDispatch* dispatch,
                RefreshIntent turn) {
        const auto start = started.value_or(std::chrono::steady_clock::now());
        if (!started && !prepared_turn) {
            queued.reset();
            dirty = false;
            begin_check(start, checking, turn);
        }
        try {
            Json tick;
            if (dispatch) {
                if (!started) {
                    // The durable checking state belongs to this turn until
                    // dispatch. A deferral must not increment ticks, lose its
                    // original queue age or write the same state again.
                    prepared_turn.reset();
                    queued.reset();
                    dirty = false;
                    if (!dispatch->begin_refresh(request, turn)) {
                        prepared_turn = turn;
                        return;
                    }
                    started = start;
                    return;
                }
                auto reply = dispatch->collect_refresh(request.root);
                if (!reply) return;
                tick = std::move(*reply);
            } else if (refresh) tick = refresh(request);
            else {
                // Standalone watch runs its worker in this process. Recompute
                // the hint each turn so it cannot leak into an idle or retry.
                request.maintenance_change = turn.cause == RefreshCause::change;
                tick = local_project(request);
            }
            if (!tick.contains("refresh_authority"))
                throw Error("refresh-policy-invalid", "Bound local policy no longer permits refresh.");
            if (failed_source_observation_tick(tick)) {
                request.maintenance_worktree.clear();
                state["refresh_authority"] = tick.at("refresh_authority");
                record_refresh_error(source_observation_error(tick.at("observation"), tick.value("error", Json())));
                tick = classified_source_observation_tick(std::move(tick), state.at("last_result"),
                                                          state.at("phase").get<std::string>());
                state["last_result"] = std::move(tick);
            } else {
                request.maintenance_worktree.clear();
                if (tick.contains("observation") && tick.at("observation").is_object() &&
                    tick.at("observation").contains("worktree_id") && tick.at("observation").at("worktree_id").is_string())
                    request.maintenance_worktree = tick.at("observation").at("worktree_id").get<std::string>();
                const bool ok = tick.at("ok").get<bool>();
                const auto recovery = tick.value("recovered", "");
                if (ok && (recovery == "quality-qualification" || recovery == "primary-index")) {
                    state["recoveries"] = state.at("recoveries").get<std::uint64_t>() + 1;
                    state["last_recovery"] = recovery;
                }
                failures = ok ? 0 : std::min(5U, failures + 1);
                state["phase"] = tick.at("phase");
                state["refresh_authority"] = tick.at("refresh_authority");
                state["publications"] = state.at("publications").get<std::uint64_t>() + (tick.at("rebuilt") == true ? 1 : 0);
                state["preparations"] = state.at("preparations").get<std::uint64_t>() +
                    (tick.value("prepared_new_snapshot", false) ? 1 : 0);
                state["last_result"] = tick;
            }
        } catch (const Error& error) {
            record_refresh_error(error_json(error));
        } catch (const core::CliError& error) {
            Json failure{{"code", error.code()}, {"message", error.what()}};
            if (!error.diagnostic().is_null()) failure["diagnostic"] = error.diagnostic();
            record_refresh_error(failure);
        } catch (const std::exception&) {
            failures = std::min(5U, failures + 1);
            state["phase"] = "blocked";
            state["last_result"] = {{"ok", false}, {"error", {{"code", "refresh-failed"},
                {"message", "Local refresh failed; inspect the owned index and available resources."}}}};
        }
        started.reset();
        if (failures) request.maintenance_worktree.clear();
        state["ticks"] = state.at("ticks").get<std::uint64_t>() + 1;
        state["failures"] = state.at("failures").get<std::uint64_t>() + (failures ? 1 : 0);
        state["observed_at_ms"] = now_ms();
        const auto& result = state.at("last_result");
        const bool monitor_stable = changes->healthy() && changes->sequence() == epoch;
        if (monitor_requalification && (state.at("phase") == "current" || state.at("phase") == "partial") && result.value("ok", false) && monitor_stable) {
            monitor_requalification = false;
            ++monitor_recoveries;
        }
        const bool idle = !monitor_requalification && (state.at("phase") == "current" || state.at("phase") == "partial") && result.value("ok", false) &&
            !result.value("rebuilt", false) && !result.value("recovery_pending", false) &&
            !result.contains("error") && changes->healthy() && changes->sequence() == epoch;
        const bool extended_idle = continuous && monitor_stable && state.at("phase") == "current" &&
            state.at("refresh_authority") == "private-bootstrap";
        const auto idle_limit = extended_idle ? static_cast<unsigned>(kIdleDelaysMs.size() - 1) : kRegularIdleLimit;
        idle_checks = idle ? std::min(idle_limit, idle_checks + 1) : 0;
        const bool confirm_edit = state.at("phase") == "coalescing" && result.value("ok", false) &&
            !request.maintenance_worktree.empty() && monitor_stable && !monitor_requalification && !confirming;
        // A read interrupted by an edit has no worktree to confirm. A
        // waiting selection can advance the first retry, never the next
        // interruption. Keep the separate stable confirmation unchanged.
        const bool interrupted = !result.value("ok", false) &&
            result.value("retry_reason", "") == "file-changed-during-verification";
        may_retry_for_selection = may_retry_for_selection && interrupted && changes->healthy() &&
            state.at("refresh_authority") == "private-bootstrap";
        confirming = state.at("phase") == "coalescing" && (confirming || !interrupted);
        changed_during_check = !monitor_stable;
        state["retry_after_ms"] = failures ?
            refresh_failure_delay_ms(result.contains("error") && result.at("error").is_object() ?
                result.at("error").value("code", "") : "", failures) :
            confirm_edit ? static_cast<unsigned>(kEditConfirmation.count()) : kIdleDelaysMs[idle_checks];
        state["change_monitor_healthy"] = changes->healthy() && !monitor_requalification;
        state["change_monitor_restarts"] = monitor_restarts;
        state["change_monitor_recoveries"] = monitor_recoveries;
        state["last_change_monitor_error"] = last_monitor_error;
        state["idle_checks"] = idle_checks;
        state["idle_max_delay_ms"] = kIdleDelaysMs[idle_limit];
        state["last_tick_duration_ms"] = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        controller->save(state);
        previous_completed = last_completed;
        last_completed = std::chrono::steady_clock::now();
        due = last_completed + std::chrono::milliseconds(state.at("retry_after_ms").get<unsigned>());
    }

    void stop() {
        if (!controller) return;
        state["phase"] = "stopped";
        controller->save(state);
        controller.reset();
    }

    void storage_failed(const Error* error = nullptr) {
        // Keep the same verified writer for known OS resource failures. Unsafe
        // or replaced storage is never reopened or silently made trusted.
        const bool retry = error && (error->code == "storage-full" || error->code == "storage-read-only" || error->code == "access-denied");
        state["phase"] = "blocked";
        state["state_persisted"] = false;
        state["last_result"] = {{"ok", false}, {"error", {{"code", retry ? error->code : "watch-state-unavailable"},
            {"message", "Controller state could not be persisted; review this project's private storage."}}}};
        if (retry) {
            storage_retry = true;
            if (state.at("ticks") == tick_before) state["ticks"] = tick_before + 1;
            failures = std::min(5U, failures + 1);
            state["failures"] = state.at("failures").get<std::uint64_t>() + 1;
            state["retry_after_ms"] = std::min(30000U, 1000U << failures);
            due = std::chrono::steady_clock::now() + std::chrono::milliseconds(state.at("retry_after_ms").get<unsigned>());
        } else controller.reset();
    }

    Json state;
    std::chrono::steady_clock::time_point due{};
private:
    std::unique_ptr<LocalChanges> make_monitor() const {
        return std::make_unique<LocalChanges>(std::vector<fs::path>{request.root},
            [root = request.root](const fs::path& path, bool directory) {
                const auto relative = path.lexically_relative(root);
                if (core::shin_internal_control_path(relative.generic_string())) return false;
                // Scheduling hints only: excluded dependency/build directories
                // remain covered by the periodic full reconciliation and the
                // reader's independent, profile-aware source verification.
                for (auto it = relative.begin(); it != relative.end(); ++it) {
                    if (!directory && std::next(it) == relative.end()) break;
                    if (core::skip_common_project_directory(it->string())) return false;
                }
                return true;
            }, notify);
    }

    void record_refresh_error(const Json& error) {
        const auto code = error.at("code").get<std::string>();
        // Do not infer transience from a generic "changed" suffix: identity,
        // authority and publication changes require their existing hard refusal.
        if (code == "writer-busy" || code == "project-busy") {
            // Another owned maintenance operation is temporary contention, not
            // a failed project check. Retire the observation token and retry
            // through ordinary qualification; never manufacture readiness.
            failures = 0;
            request.maintenance_worktree.clear();
            state["phase"] = "coalescing";
            state["last_result"] = {{"ok", false}, {"phase", "coalescing"}, {"retry_reason", code}};
        } else if (code == "file-changed-during-verification" || code == "refresh-superseded" ||
            code == "refresh-suspended") {
            failures = 0;
            request.maintenance_worktree.clear();
            state["phase"] = "coalescing";
            const auto counter = code == "refresh-suspended" ? "suspended_refreshes" : "superseded_refreshes";
            state[counter] = state.at(counter).get<std::uint64_t>() + 1;
            state["last_result"] = {{"ok", false}, {"phase", "coalescing"}, {"retry_reason", code}};
            if (error.contains("diagnostic") && !error.at("diagnostic").is_null())
                state["last_result"]["diagnostic"] = error.at("diagnostic");
        } else {
            failures = std::min(5U, failures + 1);
            state["phase"] = "blocked";
            state["last_result"] = {{"ok", false}, {"error", error}};
        }
    }

    LocalProjectRequest request;
    std::shared_ptr<LocalRefreshSession> idle_session;
    LocalRefresh refresh;
    std::optional<LocalProjectLifecycle> pending_lifecycle;
    std::optional<std::chrono::steady_clock::time_point> started;
    std::function<void()> notify;
    std::unique_ptr<StateStore> controller;
    std::unique_ptr<LocalChanges> changes;
    std::uint64_t epoch = 0;
    unsigned failures = 0, idle_checks = 0;
    std::uint64_t monitor_restarts = 0, monitor_recoveries = 0;
    bool monitor_requalification = false;
    bool dirty = false;
    bool confirming = false, changed_during_check = false;
    bool may_retry_for_selection = false;
    std::optional<RefreshIntent::Clock::time_point> queued;
    std::optional<RefreshIntent> prepared_turn;
    std::string last_monitor_error;
    std::chrono::steady_clock::time_point next_monitor_retry{};
    std::chrono::steady_clock::time_point previous_completed{}, last_completed{};
    bool storage_retry = false;
    std::uint64_t tick_before = 0;
};
} // namespace

Json watch_local_projects(const LocalProjectRequest& input, const std::vector<fs::path>& roots,
                          std::uint64_t samples, const std::function<bool()>& stopped,
                          const std::function<void()>& service_poll, const LocalEnrollmentHooks& enrollment,
                          const std::function<void(const fs::path&, const Json&)>& report,
                          const LocalRefresh& refresh, const LocalReaderDemand& reader_demand,
                          LocalCoordinator* coordinator,
                          const std::function<void(std::chrono::steady_clock::time_point)>& service_wait) {
    return run_local_watch_loop(input, roots, samples, stopped, service_poll, enrollment, report, refresh,
                                reader_demand, coordinator, service_wait, nullptr);
}

Json run_local_watch_loop(const LocalProjectRequest& input, const std::vector<fs::path>& roots,
                          std::uint64_t samples, const std::function<bool()>& stopped,
                          const std::function<void()>& service_poll, const LocalEnrollmentHooks& enrollment,
                          const std::function<void(const fs::path&, const Json&)>& report,
                          const LocalRefresh& refresh, const LocalReaderDemand& reader_demand,
                          LocalCoordinator* coordinator,
                          const std::function<void(std::chrono::steady_clock::time_point)>& service_wait,
                          LocalRefreshDispatch* dispatch) {
    if ((roots.empty() && !enrollment.read) || roots.size() > 16 || samples > 3600)
        throw Error("invalid-arguments", "Watch permits 1..16 projects and at most 3600 samples per project.");
    std::vector<fs::path> canonical;
    for (const auto& root : roots) {
        const auto path = fs::canonical(root);
        for (const auto& other : canonical)
            if (overlaps(path, other))
                throw Error("watch-root-conflict", "Watched roots must be distinct and non-overlapping, including aliases.");
        canonical.push_back(path);
    }
    // Loop lifetime covers every native producer, including admission failures.
    auto owned_coordinator = coordinator ? nullptr : std::make_unique<LocalCoordinator>();
    auto& events = coordinator ? *coordinator : *owned_coordinator;
    std::vector<std::unique_ptr<LocalWatch>> watches;
    watches.reserve(kLocalServiceProjectLimit);
    // Admit the whole explicit set before publishing any changed source.
    for (const auto& root : canonical) {
        if (stopped()) break;
        auto request = input;
        request.root = root;
        request.maintenance_worktree.clear();
        try {
            watches.push_back(std::make_unique<LocalWatch>(std::move(request), stopped, refresh, events.notifier(), enrollment));
        } catch (const Error& error) {
            // Cancellation during admission still needs normal watch shutdown
            // and delivery of the service's accepted stop acknowledgement.
            if (stopped() && (error.code == "refresh-stopped" || error.code == "service-request-cancelled")) break;
            throw;
        }
    }
    std::map<fs::path, std::pair<std::string, std::string>> admitted;
    std::map<fs::path, AdmissionRetry> retries;
    std::vector<std::unique_ptr<LocalWatch>> admissions;
    const auto report_enrollment = [&](const LocalProjectRequest& request, const std::string& error, unsigned delay = 1000) {
        if (enrollment.report) enrollment.report(request, error, delay);
    };
    const auto failed_admission = [&](const LocalProjectRequest& request, const std::string& code) {
        const auto identities = std::pair{request.maintenance_root_identity, request.maintenance_workspace_identity};
        const auto delay = admitted.contains(request.root) ? 1000U :
            retries[request.root].record(identities, code, AdmissionRetry::Clock::now());
        report_enrollment(request, code, delay);
    };
    const auto admit = [&](std::unique_ptr<LocalWatch>& watch) {
        const auto& request = watch->project();
        admitted.emplace(request.root, std::pair{request.maintenance_root_identity, request.maintenance_workspace_identity});
        try {
            report_enrollment(request, "");
            watches.push_back(std::move(watch));
        } catch (...) {
            admitted.erase(request.root);
            std::erase(canonical, request.root);
            throw;
        }
        retries.erase(request.root);
    };
    const auto sample = [&](LocalWatch& watch, RefreshIntent turn = {}) {
        const auto report_state = [&] {
            if (report) report(watch.project().root, watch.state);
        };
        try { watch.sample(samples == 0, [&] { report_state(); if (service_poll) service_poll(); }, dispatch, turn); }
        catch (const Error& error) { watch.storage_failed(&error); }
        catch (const std::exception&) { watch.storage_failed(); }
        if (!watch.refreshing() && !watch.deferred()) report_state();
    };
    std::optional<AdmissionRetry::Clock::time_point> retry_cutoff;
    auto next_enrollment = std::chrono::steady_clock::time_point{};
    std::size_t next_watch = 0;
    bool demand_served = false, admission_served = false;
    while (!stopped()) {
        for (auto it = watches.begin(); it != watches.end();) {
            const fs::path root = (*it)->state.at("root").get<std::string>();
            const auto failed = [&](const Error* error) {
                (*it)->storage_failed(error);
                auto request = input;
                request.root = root;
                try {
                    report_enrollment(request, error ? error->code : "lifecycle-unavailable");
                } catch (const std::exception&) {
                    // Keep the recorded storage failure without terminating other roots.
                    return;
                }
            };
            try {
                if (local_project_lifecycle(input.home / "projects" / digest(root.string())).phase == "active") { ++it; continue; }
                (*it)->stop();
                if (enrollment.removed) enrollment.removed(root);
            } catch (const Error& error) {
                failed(&error);
            } catch (const std::exception&) { failed(nullptr); }
            if (dispatch) dispatch->cancel_refresh(root);
            admitted.erase(root);
            std::erase(canonical, root);
            it = watches.erase(it);
        }
        const auto starting = [&](const LocalWatch& watch) {
            return enrollment.reader_starting && watch.state.at("ticks") == 0 &&
                   enrollment.reader_starting(watch.state.at("root").get<std::string>());
        };
        if (enrollment.read && std::chrono::steady_clock::now() >= next_enrollment) {
            try {
                const auto requested = enrollment.read();
                if (requested.size() > 16) throw Error("registry-invalid", "Too many project enrollments.");
                // A deferred admission is a reservation, not a grant. Discard
                // it when the binding disappears or either identity changes.
                std::erase_if(admissions, [&](const auto& watch) {
                    const auto& project = watch->project();
                    if (std::any_of(requested.begin(), requested.end(), [&](const auto& item) {
                        return item.root == project.root &&
                            item.maintenance_root_identity == project.maintenance_root_identity &&
                            item.maintenance_workspace_identity == project.maintenance_workspace_identity;
                    })) return false;
                    dispatch->cancel_refresh(project.root);
                    std::erase(canonical, project.root);
                    if (enrollment.preparing) enrollment.preparing(project.root, false);
                    if (enrollment.removed) enrollment.removed(project.root);
                    return true;
                });
                std::erase_if(retries, [&](const auto& entry) {
                    return std::none_of(requested.begin(), requested.end(), [&](const auto& request) {
                        return request.root == entry.first && entry.second.identity == AdmissionRetry::Identity{
                            request.maintenance_root_identity, request.maintenance_workspace_identity};
                    });
                });
                for (const auto& [root, identities] : admitted) {
                    (void)identities;
                    if (std::none_of(requested.begin(), requested.end(), [&](const auto& request) { return request.root == root; }))
                        throw Error("registry-removal-unsupported", "Live removal needs explicit lifecycle support; existing bindings stay pinned.");
                }
                report_enrollment({}, "");
                // A retry may rebuild a whole index and tie up a worker.
                // Reserve at most one retry per scan, earliest deadline first.
                // New registrations and changes of identity use normal admission.
                const auto now = AdmissionRetry::Clock::now();
                const auto queued = [&](const fs::path& root) {
                    return std::any_of(admissions.begin(), admissions.end(), [&](const auto& watch) {
                        return watch->project().root == root;
                    });
                };
                auto oldest = retries.end();
                for (auto it = retries.begin(); it != retries.end(); ++it) {
                    if (!queued(it->first) && (oldest == retries.end() || it->second.due < oldest->second.due))
                        oldest = it;
                }
                std::optional<fs::path> retry_root;
                if (oldest != retries.end() && oldest->second.due <= now) {
                    if (!retry_cutoff) retry_cutoff = now;
                    const bool waiting = std::any_of(watches.begin(), watches.end(), [&](const auto& watch) {
                        return watch->pending(samples) && !watch->refreshing() && !starting(*watch) &&
                               watch->precedes_retry(*retry_cutoff);
                    });
                    if (!waiting) {
                        retry_root = oldest->first;
                        retry_cutoff.reset();
                    }
                } else retry_cutoff.reset();
                for (auto request : requested) {
                    if (stopped()) break;
                    const auto identities = std::pair{request.maintenance_root_identity, request.maintenance_workspace_identity};
                    if (retries.contains(request.root) && retry_root != request.root) continue;
                    if (queued(request.root)) continue;
                    try {
                        if (const auto found = admitted.find(request.root); found != admitted.end()) {
                            if (found->second != identities) throw Error("registry-binding-changed", "An admitted identity cannot be replaced.");
                            report_enrollment(request, "");
                            continue;
                        }
                        if (canonical.size() == 16 || fs::canonical(request.root) != request.root)
                            throw Error("registry-root-conflict", "Enrolled root is no longer canonical or capacity is full.");
                        for (const auto& root : canonical)
                            if (overlaps(root, request.root)) throw Error("registry-root-conflict", "Enrolled root overlaps an active project.");
                        request.maintenance_worktree.clear();
                        if (enrollment.preparing) enrollment.preparing(request.root, true);
                        auto watch = std::make_unique<LocalWatch>(request, stopped, refresh, events.notifier(),
                                                                  enrollment, dispatch != nullptr);
                        canonical.push_back(request.root);
                        if (watch->enrolling()) {
                            admissions.push_back(std::move(watch));
                            continue;
                        }
                        admit(watch);
                    } catch (const Error& error) {
                        failed_admission(request, error.code);
                    } catch (const std::exception&) {
                        failed_admission(request, "enrollment-unavailable");
                    }
                    if (enrollment.preparing) enrollment.preparing(request.root, false);
                }
            } catch (const Error& error) {
                report_enrollment({}, error.code);
            } catch (const std::exception&) {
                report_enrollment({}, "registry-unavailable");
            }
            next_enrollment = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
        if (service_poll) service_poll();
        if (stopped()) break;
        // Install each reply on the coordinator thread before another
        // request can observe it. Never wait for the other worker here.
        for (auto it = admissions.begin(); it != admissions.end();) {
            auto& watch = **it;
            if (!watch.refreshing()) { ++it; continue; }
            const auto root = watch.project().root;
            try {
                if (!watch.finish_admission(*dispatch, enrollment)) { ++it; continue; }
                admit(*it);
            } catch (const Error& error) {
                std::erase(canonical, root);
                failed_admission(watch.project(), error.code);
            } catch (const std::exception&) {
                std::erase(canonical, root);
                failed_admission(watch.project(), "enrollment-unavailable");
            }
            if (enrollment.preparing) enrollment.preparing(root, false);
            it = admissions.erase(it);
        }
        for (const auto& watch : watches)
            if (watch->refreshing()) sample(*watch);
        bool pending = static_cast<bool>(enrollment.read);
        std::vector<LocalWatch*> due;
        const bool primary_idle = !dispatch || dispatch->primary_idle();
        auto reader_deadline = RefreshIntent::Clock::time_point::max();
        for (std::size_t offset = 0; offset < watches.size(); ++offset) {
            auto& watch = watches[(next_watch + offset) % watches.size()];
            if (watch->pending(samples)) {
                pending = true;
                if (watch->refreshing() || starting(*watch) || !watch->ready(dispatch, reader_deadline)) continue;
                const auto turn = watch->intent(false);
                // A timer cannot consume the spare. Keep its queue age for
                // the primary and consider real reader demand below.
                if (!primary_idle && turn.periodic()) continue;
                // A new reader is already checking this generation. File
                // events, demand and retries still take their normal turns.
                if (dispatch && turn.can_yield_to_reader(RefreshIntent::Clock::now()) &&
                    dispatch->reader_warming(watch->project().root)) {
                    reader_deadline = std::min(reader_deadline, turn.catch_up());
                    continue;
                }
                due.push_back(watch.get());
            }
        }
        LocalWatch* selected = nullptr;
        const auto requested = reader_demand ? reader_demand() : std::vector<fs::path>{};
        const auto next_admission = std::find_if(admissions.begin(), admissions.end(),
            [](const auto& watch) { return !watch->refreshing(); });
        // Alternate when there is competing work. A second waiting reader
        // must not wait for an unrelated primary-only turn to finish.
        const bool prefer_reader = !demand_served || (dispatch && due.empty() && next_admission == admissions.end());
        auto admission = admissions.end();
        for (const auto& root : requested) {
            if (prefer_reader && !selected && admission == admissions.end())
                admission = std::find_if(admissions.begin(), admissions.end(), [&](const auto& entry) {
                    return !entry->refreshing() && entry->project().root == root;
                });
            const auto watch = std::find_if(watches.begin(), watches.end(), [&](const auto& entry) {
                return entry->state.at("root") == root.string();
            });
            if (watch == watches.end() || !(*watch)->pending(samples) || (*watch)->refreshing() || starting(**watch)) continue;
            (*watch)->wake_for_reader();
            if (prefer_reader && !selected && admission == admissions.end() &&
                (*watch)->ready(dispatch, reader_deadline)) selected = watch->get();
        }
        const bool prioritized = selected || admission != admissions.end();
        if (!prioritized && (!admission_served || due.empty())) admission = next_admission;
        if (!selected && admission == admissions.end() && !due.empty()) {
            const auto now = RefreshIntent::Clock::now();
            selected = !dispatch ? due.front() : *std::min_element(due.begin(), due.end(),
                [now](const auto* a, const auto* b) { return a->intent(false).precedes(b->intent(false), now); });
        }
        auto turn = selected ? selected->intent(prioritized) : RefreshIntent{RefreshCause::enrollment, prioritized};
        const bool capacity = (selected || admission != admissions.end()) && (!dispatch || dispatch->available(turn));
        if (capacity && !stopped()) {
            // Alternate interactive demand with background work. Within the
            // latter alternate registrations with existing watch turns.
            bool dispatched = true;
            const bool registering = admission != admissions.end();
            if (registering) {
                const auto& project = (*admission)->project();
                try { dispatched = (*admission)->begin_admission(*dispatch, turn); }
                catch (const std::exception& error) {
                    const auto* failure = dynamic_cast<const Error*>(&error);
                    std::erase(canonical, project.root);
                    failed_admission(project, failure ? failure->code : "enrollment-unavailable");
                    if (enrollment.preparing) enrollment.preparing(project.root, false);
                    admissions.erase(admission);
                }
            } else {
                const auto position = std::find_if(watches.begin(), watches.end(), [&](const auto& entry) {
                    return entry.get() == selected;
                });
                sample(*selected, turn);
                dispatched = !selected->deferred();
                if (dispatched)
                    next_watch = (static_cast<std::size_t>(position - watches.begin()) + 1) % watches.size();
            }
            if (dispatched) {
                demand_served = prioritized;
                admission_served = registering;
            }
            if (dispatch && dispatched) continue; // Consider a second eligible project before sleeping.
        }
        if (!pending) break;
        // Timers keep the same admission, coalescing, backoff and reconciliation
        // deadlines. Notifications only request another ordinary checked turn.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        deadline = std::min(deadline, reader_deadline);
        if (enrollment.read) deadline = std::min(deadline, next_enrollment);
        const auto now = std::chrono::steady_clock::now();
        for (const auto& watch : watches)
            if (watch->pending(samples) && !watch->refreshing() && !starting(*watch) &&
                (!dispatch || watch->due > now))
                deadline = std::min(deadline, watch->due);
        if (service_wait) service_wait(deadline);
        else events.wait(deadline);
    }
    for (auto& watch : admissions) {
        dispatch->cancel_refresh(watch->project().root);
        if (enrollment.preparing) enrollment.preparing(watch->project().root, false);
    }
    for (auto& watch : watches) {
        if (dispatch) dispatch->cancel_refresh(watch->project().root);
        try { watch->stop(); }
        catch (const std::exception&) { watch->storage_failed(); }
    }
    auto result = envelope("watch", true);
    if (watches.size() == 1) result["watch"] = watches.front()->state;
    else {
        result["scheduler"] = {{"policy", dispatch ? "bounded-demand-and-due-round-robin-v3" : "serial-demand-and-due-round-robin-v2"},
            {"max_active_refreshes", dispatch ? 2 : 1},
            {"project_count", watches.size()}, {"project_limit", 16}, {"samples_per_project", samples},
            {"query_transport", "independent-local-cli"}};
        result["projects"] = Json::array();
        for (const auto& watch : watches) result["projects"].push_back(watch->state);
    }
    if (result.dump(2).size() + 1 > 65536)
        throw Error("output-limit", "Controller summary exceeds the local response limit; inspect individual project status.");
    return result;
}

Json watch_local_project(const LocalProjectRequest& input, std::uint64_t samples,
                         const std::function<bool()>& stopped) {
    return watch_local_projects(input, {input.root}, samples, stopped);
}

} // namespace shin::observer
