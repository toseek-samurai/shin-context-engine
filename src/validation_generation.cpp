#include "project_files.h"
#include "validation_generation.h"
#include "generation_admission.h"
#include "context_internal.h"
#include "generated_row_decoder.h"

namespace shin::context {
namespace {
void changed() {
    throw_index_error("validation-inputs-changed", "Validation generation inputs changed.");
}
}

ValidationGeneration::ValidationGeneration(const RuntimeOptions& options, std::uintmax_t maximum_bytes)
    : root_(options.root), out_root_(options.out_root), profile_dir_(options.profile_dir),
      profile_hash_(profile_config_hash(options.profile)), profile_(options.profile),
      maximum_bytes_(std::min(maximum_bytes, std::uintmax_t{256ULL * 1024 * 1024})) {}

void ValidationGeneration::verify_binding(const RuntimeOptions& options) const {
    if (root_ != options.root || out_root_ != options.out_root || profile_dir_ != options.profile_dir ||
        profile_ != options.profile || profile_hash_ != profile_config_hash(options.profile) ||
        profile_hash_ != profile_config_hash(make_profile(options.profile.id, options.profile_dir))) changed();
}

std::shared_ptr<ValidationGeneration> ValidationGeneration::for_refresh(
    const RuntimeOptions& options, std::function<bool()> unchanged_membership) {
    auto result = std::make_shared<ValidationGeneration>(options);
    if (options.profile.automatic_project_files && unchanged_membership) {
        result->unchanged_membership_ = std::move(unchanged_membership);
        result->audit_.emplace();
    }
    return result;
}

std::string ValidationGeneration::start_refresh(const RuntimeOptions& options, const WorktreeInventory& expected) {
    const std::lock_guard guard(mutex_);
    verify_binding(options);
    if (opened_ || generated_ || disabled_ || !audit_) changed();
    // Independent opening read after generation. This hashes every input,
    // compares it with the build's source set and collects doctor's evidence.
    GenerationAdmission baseline(options, nullptr, true, &expected);
    sources_ = std::move(baseline.sources_);
    audit_ = std::move(baseline.source_audit_);
    opened_ = true;
    return baseline.fingerprint();
}

std::unique_ptr<AuditedWorktree> ValidationGeneration::finish_refresh(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    const bool transfer = opened_ && needs_close_ && !disabled_ && generated_ && audit_;
    disabled_ = true;
    if (needs_close_) verify_inputs(options, true);
    needs_close_ = false;
    unchanged_membership_ = {};
    if (!transfer) return {};
    return std::make_unique<AuditedWorktree>(std::move(sources_), std::move(*audit_));
}

const DoctorSourceAudit* ValidationGeneration::refresh_audit(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    if (!generated_ || disabled_ || !audit_ ||
        audit_->scanned_files + audit_->excluded_files != sources_.source_facts.size()) return nullptr;
    verify_inputs(options);
    return &*audit_;
}

void ValidationGeneration::verify_inputs(const RuntimeOptions& options, bool closing) {
    const auto started = SteadyClock::now();
    const auto fence = [&](bool complete = true) {
        verify_binding(options);
        ++inventory_checks_;
        if (complete) require_worktree_stable(options, sources_);
        else require_worktree_metadata_stable(options, sources_);
        for (const auto& [path, exists] : links_)
            if (observed_link_exists(options.profile.automatic_project_files, root_, path) != exists) changed();
        if (retool_ && retool_generation_environment(root_, fact_paths_) != retool_environment_) changed();
    };
    // A quiet stream is only a hint between the complete opening and
    // closing scans. Check every selected identity, exclusion and dependency
    // even here. An event or an unhealthy stream restores full verification.
    if (!closing && unchanged_membership_ && unchanged_membership_()) {
        fence(false);
        if (unchanged_membership_()) {
            rechecked_metadata_files_ += sources_.source_facts.size();
            needs_close_ = true;
            verification_ms_ += elapsed_ms_since(started);
            return;
        }
    }
    fence();
    std::map<std::string, FileFingerprint> files;
    for (const auto* states : {&sources_.documents, &sources_.source_facts})
        for (const auto& [path, state] : *states) {
            const FileFingerprint expected{state.metadata, state.content_hash};
            const auto [entry, inserted] = files.emplace(path, expected);
            if (!inserted && (entry->second.metadata != expected.metadata ||
                              entry->second.content_hash != expected.content_hash)) changed();
        }
    std::vector<std::pair<std::string, FileFingerprint>> selected(files.begin(), files.end());
    parallel_for_indices(selected.size(), [&](std::size_t index) {
        const auto& [path, expected] = selected[index];
        const auto current = fingerprint_file(root_ / path);
        if (current.metadata != expected.metadata || current.content_hash != expected.content_hash) changed();
    });
    hash_files_ += selected.size();
    for (const auto& [path, expected] : selected) { (void)path; hash_bytes_ += expected.metadata.byte_count; }
    fence();
    verification_ms_ += elapsed_ms_since(started);
}

std::shared_ptr<const GeneratedOutput> ValidationGeneration::acquire(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    if (disabled_) return {};
    try {
        verify_binding(options);
        if (generated_) {
            verify_inputs(options);
            ++reuses_;
            return generated_;
        }
        for (const auto& extractor : options.profile.source_fact_extractors) {
            if (extractor != "language" && extractor != "retool") {
                disabled_ = true; fallback_reason_ = "unsupported-dependencies"; return {};
            }
            if (extractor == "retool" && !options.profile.automatic_project_files) retool_ = true;
        }
        if (!opened_) sources_ = observe_worktree(options, audit_ ? &*audit_ : nullptr);
        if (!worktree_observation_complete(sources_)) {
            disabled_ = true; fallback_reason_ = "incomplete-source-observation"; return {};
        }
        for (const auto& [path, state] : sources_.source_facts) { (void)state; fact_paths_.push_back(path); }
        if (retool_) retool_environment_ = retool_generation_environment(root_, fact_paths_);
        auto generated = std::make_shared<const GeneratedOutput>(generate_outputs(options.profile, root_, nullptr, options.incremental_sources.get()));
        // Dependencies come from the newly computed expectation, never from a
        // possibly stale/forged index. A previously broken target matters too.
        const auto found = generated->files.find((kGeneratedDir / "links.jsonl").generic_string());
        if (found != generated->files.end()) {
            std::istringstream stream(found->second);
            for (std::string line; std::getline(stream, line);) {
                const auto link = decode_generated_link_row(line);
                if ((link.kind == "markdown-link" || link.kind == "path-reference") &&
                    (link.status == "ok" || link.status == "broken")) {
                    const auto [entry, inserted] = links_.emplace(link.resolved_path, link.status == "ok");
                    if (!inserted && entry->second != (link.status == "ok")) changed();
                }
            }
        }
        verify_inputs(options);
        std::uintmax_t bytes = 0;
        for (const auto& [path, content] : generated->files) { (void)path; bytes += content.size(); }
        if (bytes > maximum_bytes_) {
            disabled_ = true; fallback_reason_ = "retained-byte-limit";
            return generated; // usable by this gate, never retained for later ones
        }
        generated_ = std::move(generated);
        return generated_;
    } catch (const std::bad_alloc&) { throw; }
    catch (const CliError& error) { fallback_reason_ = error.code(); }
    catch (const std::exception&) { fallback_reason_ = "observation-unavailable"; }
    // A failed observation is not a failed gate. Discard reuse permanently for
    // this invocation and let the normal independent commands produce diagnostics.
    ++invalidations_;
    disabled_ = true;
    generated_.reset();
    return {};
}

Json ValidationGeneration::metrics() const {
    const std::lock_guard guard(mutex_);
    return {{"policy", "invocation-local-expected-generation-v1"}, {"reuses", reuses_},
        {"invalidations", invalidations_}, {"inventory_checks", inventory_checks_},
        {"metadata_only_files", rechecked_metadata_files_}, {"verified_source_files", hash_files_}, {"verified_source_bytes", hash_bytes_},
        {"verification_ms", verification_ms_}, {"retained_bytes", generated_ ? generated_->generated_bytes : 0},
        {"fallback_reason", fallback_reason_}};
}

std::shared_ptr<const GeneratedOutput> validation_generated_output(const RuntimeOptions& options) {
    if (options.validation_generation)
        if (auto generated = options.validation_generation->acquire(options)) return generated;
    return std::make_shared<const GeneratedOutput>(generate_outputs(options.profile, options.root));
}
} // namespace shin::context
