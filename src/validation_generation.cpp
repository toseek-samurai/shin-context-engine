#include "project_files.h"
#include "validation_generation.h"
#include "generation_admission.h"
#include "incremental_sources.h"
#include "context_internal.h"
#include "generated_row_decoder.h"
#include <exception>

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
    return open(options, &expected, nullptr);
}

std::string ValidationGeneration::start_qualification(const RuntimeOptions& options, PublicationObservation observation) {
    if (!observation.sources || !worktree_observation_complete(observation.sources->inventory)) changed();
    return open(options, nullptr, &observation);
}

std::string ValidationGeneration::open(const RuntimeOptions& options, const WorktreeInventory* expected,
                                       PublicationObservation* observation) {
    const std::lock_guard guard(mutex_);
    verify_binding(options);
    if (opened_ || generated_ || disabled_ || !audit_) changed();
    input_timings_ = nullptr;
    auto sources = observation ? std::move(observation->sources) : nullptr;
    std::shared_ptr<const GeneratedOutput> opening;
    if (expected && worktree_observation_complete(*expected)) {
        sources = std::make_unique<AuditedWorktree>();
        opening = std::make_shared<const GeneratedOutput>(generate_opening(options, *expected, *sources));
        if (static_cast<std::uintmax_t>(opening->generated_bytes) > maximum_bytes_) opening.reset();
        // Both passes have finished rendering. Keep the old segments only
        // when acquire() still needs to build an uncached expectation.
        else if (options.incremental_sources) options.incremental_sources->release_segments();
    }
    // Admission checks the complete observed inventory against the original,
    // hashes the staged artifacts and closes with another full inventory.
    const auto admission = SteadyClock::now();
    GenerationAdmission baseline(options, observation ? &observation->snapshot : nullptr, true, expected, {},
                                 std::move(sources));
    if (!input_timings_.is_null()) input_timings_["input_admit_ms"] = elapsed_ms_since(admission);
    sources_ = std::move(baseline.sources_);
    audit_ = std::move(baseline.source_audit_);
    opening_ = std::move(opening);
    opened_ = true;
    return baseline.fingerprint();
}

std::unique_ptr<AuditedWorktree> ValidationGeneration::finish_refresh(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    const auto release = SteadyClock::now();
    const bool transfer = opened_ && needs_close_ && !disabled_ && generated_ && audit_;
    disabled_ = true;
    opening_.reset();
    // Closing verifies the audited inputs and dependency set. The last
    // output comparison has already finished, including on a failed gate.
    generated_.reset();
    if (needs_close_) {
        const auto release_ms = elapsed_ms_since(release);
        verify_inputs(options, true);
        closing_timings_["release"] = release_ms;
    }
    needs_close_ = false;
    unchanged_membership_ = {};
    if (!transfer) return {};
    return std::make_unique<AuditedWorktree>(std::move(sources_), std::move(*audit_));
}

bool ValidationGeneration::confirm_profile_sources(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    if (!opening_ || !opened_ || disabled_ || !options.validation_checkpoint ||
        !options.profile.bootstrap_only || !audit_ || !audit_->scanned_files ||
        audit_->scanned_files != sources_.source_facts.size()) return false;
    // start_refresh independently compared the complete selection, including
    // content, caps and roles. A cold qualification has no staged opening.
    return verify_watched_inputs(options);
}

const DoctorSourceAudit* ValidationGeneration::refresh_audit(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    if (!generated_ || disabled_ || !audit_ ||
        audit_->scanned_files != sources_.source_facts.size()) return nullptr;
    verify_inputs(options);
    return &*audit_;
}

void ValidationGeneration::verify_inventory(const RuntimeOptions& options, bool complete) {
    verify_binding(options);
    ++inventory_checks_;
    if (complete) require_worktree_stable(options, sources_);
    else require_worktree_metadata_stable(options, sources_);
    for (const auto& [path, exists] : links_)
        if (observed_link_exists(options.profile.automatic_project_files, root_, path) != exists) changed();
    if (retool_ && retool_generation_environment(root_, fact_paths_) != retool_environment_) changed();
}

bool ValidationGeneration::verify_watched_inputs(const RuntimeOptions& options) {
    // A quiet stream is only a hint between the complete opening and
    // closing scans. Check every selected identity, exclusion and dependency
    // even here. An event or an unhealthy stream restores full verification.
    const auto started = SteadyClock::now();
    if (!unchanged_membership_ || !unchanged_membership_()) return false;
    verify_inventory(options, false);
    if (!unchanged_membership_()) return false;
    rechecked_metadata_files_ += sources_.source_facts.size();
    needs_close_ = true;
    verification_ms_ += elapsed_ms_since(started);
    return true;
}

void ValidationGeneration::verify_inputs(const RuntimeOptions& options, bool closing) {
    const auto started = SteadyClock::now();
    if (!closing && verify_watched_inputs(options)) return;
    verify_inventory(options, true);
    const auto checked = SteadyClock::now();
    // Both inventories stay immutable under mutex_ through the worker join.
    // Merge in path order without copying all path names, hashes and stamps.
    std::vector<const WorktreeInventory::Selection::value_type*> selected;
    selected.reserve(sources_.source_facts.size() + sources_.documents.size());
    sources_.for_each_file([&](const auto& entry, const WorktreeSourceState* other) {
        if (other && (other->metadata != entry.second.metadata ||
                      other->content_hash != entry.second.content_hash)) changed();
        selected.push_back(&entry);
    });
    // The closing byte pass shares admission's file-reader ceiling even
    // when the host advertises many more hardware threads.
    parallel_for_indices(selected.size(), [&](std::size_t index) {
        const auto& [path, expected] = *selected[index];
        const auto current = fingerprint_file(root_ / path);
        if (current.metadata != expected.metadata || current.content_hash != expected.content_hash) changed();
    }, kMaxVerificationReaders);
    ++full_passes_;
    hash_files_ += selected.size();
    for (const auto* entry : selected) hash_bytes_ += entry->second.metadata.byte_count;
    const auto hashed = SteadyClock::now();
    verify_inventory(options, true);
    const auto ended = SteadyClock::now();
    const auto ms = [](auto span) { return std::chrono::duration<double, std::milli>(span).count(); };
    verification_ms_ += ms(ended - started);
    if (closing)
        closing_timings_ = {{"before", ms(checked - started)}, {"bytes", ms(hashed - checked)},
                            {"after", ms(ended - hashed)}};
}

std::shared_ptr<const GeneratedOutput> ValidationGeneration::acquire(const RuntimeOptions& options) {
    const std::lock_guard guard(mutex_);
    if (disabled_) return {};
    std::exception_ptr superseded;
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
        if (retool_) {
            fact_paths_.reserve(sources_.source_facts.size());
            for (const auto& source : sources_.source_facts) fact_paths_.push_back(source.first);
            retool_environment_ = retool_generation_environment(root_, fact_paths_);
        }
        auto generated = std::move(opening_);
        if (!generated) generated = std::make_shared<const GeneratedOutput>(
            generate_outputs(options.profile, root_, nullptr, options.incremental_sources.get()));
        // Dependencies come from the newly computed expectation, never from a
        // possibly stale/forged index. A previously broken target matters too.
        const auto found = generated->files.find((kGeneratedDir / "links.jsonl").generic_string());
        if (found != generated->files.end()) {
            std::string_view remaining = found->second;
            while (!remaining.empty()) {
                const auto end = remaining.find('\n');
                const auto link = decode_generated_link_row(remaining.substr(0, end));
                remaining.remove_prefix(end == remaining.npos ? remaining.size() : end + 1);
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
    catch (const CliError& error) {
        fallback_reason_ = error.code();
        // The publisher already staged a different inventory. A fresh
        // generation from the new bytes cannot validate that candidate.
        if (opened_ && options.validation_checkpoint && error.code() == "file-changed-during-verification")
            superseded = std::current_exception();
    }
    catch (const std::exception&) { fallback_reason_ = "observation-unavailable"; }
    ++invalidations_;
    disabled_ = true;
    opening_.reset();
    generated_.reset();
    if (superseded) std::rethrow_exception(superseded);
    // Ordinary validation still runs independent commands for diagnostics.
    return {};
}

Json ValidationGeneration::metrics() const {
    const std::lock_guard guard(mutex_);
    Json result{{"policy", "invocation-local-expected-generation-v1"}, {"reuses", reuses_},
        {"invalidations", invalidations_}, {"inventory_checks", inventory_checks_},
        {"full_passes", full_passes_}, {"metadata_only_files", rechecked_metadata_files_},
        {"verified_source_files", hash_files_}, {"verified_source_bytes", hash_bytes_},
        {"verification_ms", verification_ms_}, {"retained_bytes", generated_ ? generated_->generated_bytes : 0},
        {"fallback_reason", fallback_reason_}};
    if (!input_timings_.is_null()) result["candidate_inputs"] = input_timings_;
    if (closing_timings_.is_object()) result["closing_ms"] = closing_timings_;
    return result;
}

std::shared_ptr<const GeneratedOutput> validation_generated_output(const RuntimeOptions& options) {
    if (options.validation_generation)
        if (auto generated = options.validation_generation->acquire(options)) return generated;
    return std::make_shared<const GeneratedOutput>(generate_outputs(options.profile, options.root));
}
} // namespace shin::context
