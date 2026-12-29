#include "project_files.h"
#include "validation_generation.h"
#include "build_storage.h"
#include "generation_admission.h"
#include "incremental_sources.h"
#include "context_internal.h"
#include "generated_row_decoder.h"
#include <array>
#include <exception>
#ifdef SHIN_APPLE_COMPRESSION
#include <compression.h>
#endif

namespace shin::context {
ExpectedFile::ExpectedFile(std::string bytes, bool compact)
    : size_(bytes.size()), bytes_(std::move(bytes)), packed_(build_scratch_storage()) {
    if (compact) try_pack();
}

void ExpectedFile::try_pack(std::string* hash) {
#ifdef SHIN_APPLE_COMPRESSION
    if (size_ < 1024 * 1024 || !packed_.empty()) return;
    const auto attempt = [&] {
        try { pack(); }
        catch (const std::bad_alloc&) {
            // The original bytes stay available if optional storage fails.
        }
    };
    if (hash) *hash = hash_snapshot_artifact(bytes_, attempt);
    else attempt();
    if (!packed_.empty()) std::string{}.swap(bytes_);
#else
    (void)hash;
#endif
}

void ExpectedFile::pack() {
#ifdef SHIN_APPLE_COMPRESSION
    // One private reservation per file. Only the encoded prefix is touched.
    // Abandon the optimization unless it saves at least a quarter.
    const auto limit = size_ - size_ / 4;
    std::pmr::string packed(build_scratch_storage());
    packed.reserve(limit);
    std::vector<std::size_t> offsets{0};
    offsets.reserve(2 + (size_ - 1) / block_size);
    std::vector<std::uint8_t> scratch(compression_encode_scratch_buffer_size(COMPRESSION_LZ4_RAW));
    std::vector<std::uint8_t> buffer(block_size + 512);
    for (std::size_t pos = 0; pos < size_; pos += block_size) {
        const auto count = std::min(block_size, size_ - pos);
        const auto length = compression_encode_buffer(buffer.data(), buffer.size(),
            reinterpret_cast<const std::uint8_t*>(bytes_.data() + pos), count,
            scratch.data(), COMPRESSION_LZ4_RAW);
        if (!length || length > limit - packed.size()) return;
        packed.append(reinterpret_cast<const char*>(buffer.data()), length);
        offsets.push_back(packed.size());
    }
    packed_.swap(packed);
    offsets_.swap(offsets);
#endif
}

std::string_view ExpectedFile::plain() const {
    if (!packed_.empty()) throw std::logic_error("Expected a directly readable validation artifact");
    return bytes_;
}

bool ExpectedFile::matches(std::size_t offset, std::string_view block) const {
    if (offset > size_ || block.size() > size_ - offset) return false;
    if (packed_.empty()) return std::string_view(bytes_).substr(offset, block.size()) == block;
#ifdef SHIN_APPLE_COMPRESSION
    if (offset % block_size || block.size() != std::min(block_size, size_ - offset) || block.empty())
        return false;
    const auto index = offset / block_size;
    const auto begin = offsets_.at(index);
    const auto length = offsets_.at(index + 1) - begin;
    std::array<std::uint8_t, block_size + 1> decoded;
    const auto count = compression_decode_buffer(decoded.data(), decoded.size(),
        reinterpret_cast<const std::uint8_t*>(packed_.data() + begin), length, nullptr, COMPRESSION_LZ4_RAW);
    if (count != block.size()) throw_index_error("validation-inputs-changed", "Invalid validation block.");
    return std::string_view(reinterpret_cast<const char*>(decoded.data()), count) == block;
#else
    return false;
#endif
}

static bool may_pack(const std::string& path) {
    static const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    static const auto links = (kGeneratedDir / "links.jsonl").generic_string();
    return path != manifest && path != links;
}

ValidationOutput::ValidationOutput(GeneratedOutput output, bool compact) : GeneratedCounts(output) {
    for (auto& [path, bytes] : output.files)
        files.try_emplace(path, std::move(bytes), compact && may_pack(path));
}

std::string ValidationOutput::append(std::string path, std::string bytes, bool incremental) {
    constexpr long long threshold = 32 * 1024 * 1024;
    const auto total = generated_bytes + static_cast<long long>(bytes.size());
    if (incremental && generated_bytes < threshold && total >= threshold) {
        for (auto& [name, file] : files)
            if (may_pack(name)) file.try_pack();
    }
    const bool compact = incremental && total >= threshold && may_pack(path);
    auto [entry, inserted] = files.try_emplace(std::move(path), std::move(bytes), false);
    if (!inserted) throw std::logic_error("Duplicate validation artifact");
    std::string hash;
    if (compact) entry->second.try_pack(&hash);
    generated_bytes = total;
    return hash.empty() ? fnv1a64(entry->second.plain()) : hash;
}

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
    std::shared_ptr<const ValidationOutput> opening;
    if (expected && worktree_observation_complete(*expected)) {
        sources = std::make_unique<AuditedWorktree>();
        auto output = generate_opening(options, *expected, *sources);
        if (static_cast<std::uintmax_t>(output.generated_bytes) <= maximum_bytes_) {
            // An over-budget opening still needs its prior inputs for
            // ordinary uncached generation.
            if (options.incremental_sources) options.incremental_sources->release_segments();
            opening = std::make_shared<const ValidationOutput>(std::move(output));
        }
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

std::shared_ptr<const ValidationOutput> ValidationGeneration::acquire(const RuntimeOptions& options) {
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
        if (!generated) generated = std::make_shared<const ValidationOutput>(
            generate_outputs(options.profile, root_, nullptr, options.incremental_sources.get()));
        // Dependencies come from the newly computed expectation, never from a
        // possibly stale/forged index. A previously broken target matters too.
        const auto found = generated->files.find((kGeneratedDir / "links.jsonl").generic_string());
        if (found != generated->files.end()) {
            std::string_view remaining = found->second.plain();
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

std::shared_ptr<const ValidationOutput> validation_generated_output(const RuntimeOptions& options) {
    if (options.validation_generation)
        if (auto generated = options.validation_generation->acquire(options)) return generated;
    return std::make_shared<const ValidationOutput>(generate_outputs(options.profile, options.root));
}
} // namespace shin::context
