#include "project_files.h"
#include "execution_io.h"
#include "generation_admission.h"
#include "context_internal.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "generated_row_decoder.h"
#include "snapshot_verification.h"
#include "source_relations.h"
#include <exception>
#include <future>

namespace shin::context {
namespace {
std::vector<std::string> fact_paths(const WorktreeInventory& sources) {
    std::vector<std::string> paths;
    for (const auto& [path, state] : sources.source_facts) {
        (void)state;
        paths.push_back(path);
    }
    return paths;
}
bool same_inventory(const WorktreeInventory& left, const WorktreeInventory& right) {
    return left.documents == right.documents && left.source_facts == right.source_facts &&
        left.source_fact_candidate_files == right.source_fact_candidate_files &&
        left.source_fact_capped_files == right.source_fact_capped_files &&
        left.exclusions.revision == right.exclusions.revision &&
        left.exclusions.directories == right.exclusions.directories;
}

void changed() {
    throw_index_error("generation-admission-changed", "Qualified generation inputs or output changed during this request.");
}

// The opening fence just rediscovered the complete automatic selection,
// including roles, caps and ignore directories. Read those exact keys under
// the two publication locks. Never carry this list into another byte pass.
std::unique_ptr<AuditedWorktree> audit_selected_sources(const RuntimeOptions& options,
                                                       const WorktreeInventory& sources) {
    using Entry = WorktreeInventory::Selection::value_type;
    std::vector<const Entry*> small, large;
    small.reserve(sources.source_facts.size());
    const auto limit = static_cast<std::size_t>(options.profile.source_fact_max_file_bytes);
    sources.for_each_file([&](const Entry& entry, const WorktreeSourceState* doc) {
        const auto& [path, state] = entry;
        if (state.path != path || state.status != "scanned" || !state.has_metadata ||
            state.byte_count != state.metadata.byte_count || state.byte_count > limit ||
            (doc && (doc->path != path || !doc->status.empty() || doc->metadata != state.metadata ||
                     doc->byte_count != state.byte_count || doc->content_hash != state.content_hash))) changed();
        constexpr auto per_worker = ProjectFiles::text_batch_bytes / ProjectFiles::max_text_workers;
        (state.byte_count <= per_worker ? small : large).push_back(&entry);
    });
    const SourceReadBatch batch(options.root);
    const auto verify = [&](const Entry& entry) {
        const auto& [path, state] = entry;
        try {
            FileMetadata stamp;
            const auto bytes = read_project_text(batch, path, state.byte_count, stamp, &state.metadata);
            if (bytes.size() != state.byte_count || fnv1a64(bytes) != state.content_hash)
                throw_source_changed_during_verification("verify-source-metadata");
        } catch (const CliError& error) {
            if (error.code() != "execution-input-too-large") throw;
            throw_source_changed_during_verification("read-source-content");
        }
    };
    parallel_for_indices(small.size(), [&](std::size_t i) { verify(*small[i]); },
                         ProjectFiles::max_text_workers);
    for (auto entry : large) verify(*entry);
    return std::make_unique<AuditedWorktree>(sources, DoctorSourceAudit{small.size() + large.size()});
}

void verify_generation_binding(const RuntimeOptions& options, const fs::path& root, const fs::path& out_root,
                               const std::string& profile_hash) {
    if (root != options.root || out_root != options.out_root ||
        profile_hash != profile_config_hash(options.profile) ||
        profile_hash != profile_config_hash(make_profile(options.profile.id, options.profile_dir))) changed();
}

template <typename Links>
void verify_links(const RuntimeOptions& options, const Links& links) {
    for (const auto& [path, exists] : links)
        if (observed_link_exists(options.profile.automatic_project_files, options.root, path) != exists) changed();
}

using LinkDependencies = std::map<std::string, bool>;

template<class Link>
void add_dependency(LinkDependencies& dependencies, Link&& link) {
    if ((link.kind == "markdown-link" || link.kind == "path-reference") &&
        (link.status == "ok" || link.status == "broken"))
        dependencies.try_emplace(std::forward<Link>(link).resolved_path, false);
}

// Document-only sessions and publishers do not need a resident graph.
// Keep only a split row and the distinct dependencies.
void stream_dependencies(LinkDependencies& dependencies, const fs::path& path, const FileFingerprint& expected) {
    std::string partial;
    const auto decode = [&](std::string_view line) {
        add_dependency(dependencies, decode_generated_link_row(line));
    };
    const auto observed = stream_snapshot_file(path, expected.metadata.byte_count, [&](std::string_view bytes) {
        while (!bytes.empty()) {
            const auto newline = bytes.find('\n');
            const auto part = bytes.substr(0, newline);
            if (part.size() > static_cast<std::size_t>(kMaxGeneratedIndexRowBytes) - partial.size())
                throw_index_error("index-corrupt", "Generated JSONL row exceeds its byte limit.");
            if (newline == bytes.npos) {
                partial.append(part);
                break;
            }
            if (partial.empty()) decode(part);
            else {
                partial.append(part);
                decode(partial);
                partial.clear();
            }
            bytes.remove_prefix(newline + 1);
        }
    });
    if (observed.metadata != expected.metadata || observed.content_hash != expected.content_hash) changed();
    if (!partial.empty()) decode(partial);
}

LinkDependencies read_link_dependencies(const RuntimeOptions& options, const fs::path& path,
    const FileFingerprint& expected, const std::shared_ptr<const GeneratedSnapshot>& reader) {
    LinkDependencies dependencies;
    if (reader) {
        // The verified stream already checked every byte against this
        // fingerprint. Decode it once for admission and subsequent queries.
        auto route = reader->options();
        route.generated_snapshot = reader;
        const auto graph = reader_source_graph(route);
        if (graph->skipped_blank_row)
            throw_index_error("index-corrupt", "Generated link rows must be JSON objects.");
        for (const auto& link : graph->links) add_dependency(dependencies, link);
        if (file_metadata(path) != expected.metadata) changed();
    } else stream_dependencies(dependencies, path, expected);
    // Never infer existence from the graph. Probe even broken links and
    // repeat at the closing fence, including the final artifact byte pass.
    for (auto& [target, exists] : dependencies)
        exists = observed_link_exists(options.profile.automatic_project_files, options.root, target);
    return dependencies;
}

using OutputFiles = std::map<fs::path, FileFingerprint>;

// The admission and the small output table stay immutable through the join.
// Only the worker that opens a source needs to construct its absolute path.
struct FileCheck {
    const WorktreeInventory::Selection::value_type* source;
    const OutputFiles::value_type* output;

    std::uintmax_t size() const {
        return source ? source->second.metadata.byte_count : output->second.metadata.byte_count;
    }

    void verify(const fs::path& root) const {
        const auto check = [](const fs::path& path, const auto& expected) {
            const auto current = fingerprint_file(path);
            if (current.metadata != expected.metadata || current.content_hash != expected.content_hash) changed();
        };
        if (source) check(root / source->first, source->second);
        else check(output->first, output->second);
    }
};

std::size_t verify_files(const OutputFiles& files, const fs::path& root = {},
                         const WorktreeInventory* sources = nullptr,
                         const std::function<void()>& load_snapshot = {},
                         unsigned workers = kMaxVerificationReaders) {
    // Many concurrent opens of small files contend for filesystem resources.
    // The bounded snapshot stream shares the same reader budget and starts
    // first so its largest artifact does not become a serial tail.
    std::vector<FileCheck> selected;
    selected.reserve(files.size() + (sources ? sources->source_facts.size() + sources->documents.size() : 0));
    for (const auto& entry : files) selected.push_back({nullptr, &entry});
    if (sources) {
        sources->for_each_file([&](const auto& entry, const WorktreeSourceState* other) {
            if (other && (other->metadata != entry.second.metadata ||
                          other->content_hash != entry.second.content_hash)) changed();
            selected.push_back({&entry, nullptr});
        });
    }
    // Front-load large streams without sorting the entire inventory.
    const auto small = std::partition(selected.begin(), selected.end(), [](const auto& entry) {
        return entry.size() >= kConcurrentSnapshotBytes;
    });
    std::sort(selected.begin(), small, [](const auto& a, const auto& b) { return a.size() > b.size(); });
    parallel_for_indices(selected.size() + (load_snapshot ? 1 : 0), [&](std::size_t index) {
        if (load_snapshot) {
            if (index == 0) return load_snapshot();
            --index;
        }
        selected[index].verify(root);
    }, workers);
    return selected.size();
}
} // namespace

GenerationAdmission::GenerationAdmission(const RuntimeOptions& options, const VerifiedSnapshot* observed_snapshot,
                                          bool audit_automatic_sources, const WorktreeInventory* expected_sources,
                                          std::function<bool()> unchanged_source_membership,
                                          std::unique_ptr<AuditedWorktree> observation,
                                          const WorktreeInventory* transferred,
                                          const std::shared_ptr<const GeneratedSnapshot>& reader)
    : root_(options.root), out_root_(options.out_root),
      profile_hash_(profile_config_hash(options.profile)),
      source_audit_(observation ? std::optional(std::move(observation->audit)) :
          audit_automatic_sources && options.profile.automatic_project_files
          ? std::optional(DoctorSourceAudit{}) : std::nullopt),
      sources_(transferred ? *transferred : observation ? std::move(observation->inventory) :
          observe_worktree(options, source_audit_ ? &*source_audit_ : nullptr, unchanged_source_membership,
                           observed_snapshot ? &observed_snapshot->source_facts : nullptr)),
      unchanged_source_membership_(std::move(unchanged_source_membership)) {
    if (expected_sources && !same_inventory(sources_, *expected_sources))
        throw_source_changed_during_verification("verify-source-metadata");
    if (reader && (!observed_snapshot || !reader->owns_link_observation(*observed_snapshot) ||
                   reader->options().root != root_ || reader->options().out_root != out_root_ ||
                   options.generated_snapshot || !audit_automatic_sources || !options.profile.automatic_project_files))
        changed();
    const auto paths = reader ? publication_paths(reader->manifest()) : expected_generated_relative_files(options);
    verify_snapshot_filesystem(out_root_, {paths.begin(), paths.end()});
    if (reader) verify_manifest_bytes(out_root_, observed_snapshot->manifest_content());
    if (observed_snapshot && (observed_snapshot->out_root != out_root_ ||
        observed_snapshot->fingerprints.size() != paths.size())) changed();
    std::vector<FileFingerprint> measured;
    if (!observed_snapshot) {
        measured.resize(paths.size());
        std::vector<std::uintmax_t> sizes;
        sizes.reserve(paths.size());
        for (std::size_t i = 0; i < paths.size(); ++i) {
            measured[i].metadata = file_metadata(out_root_ / paths[i]);
            sizes.push_back(measured[i].metadata.byte_count);
        }
        hash_snapshot_artifacts(sizes, [&](auto i) {
            measured[i] = fingerprint_file(out_root_ / paths[i], measured[i].metadata);
        });
    }
    Json output_identity = Json::array();
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto& path = paths[i];
        FileFingerprint value;
        if (observed_snapshot) {
            const auto found = observed_snapshot->fingerprints.find(path);
            if (found == observed_snapshot->fingerprints.end() ||
                file_metadata(out_root_ / path) != found->second.metadata) changed();
            value = found->second;
            reused_output_bytes_ += value.metadata.byte_count;
            ++reused_output_files_;
        } else value = std::move(measured[i]);
        output_identity.push_back({{"path", path}, {"bytes", value.metadata.byte_count}, {"hash", value.content_hash}});
        if (path == (kGeneratedDir / "manifest.json").generic_string()) snapshot_ = value.content_hash;
        outputs_.emplace(path, std::move(value));
    }
    const auto links_path = (kGeneratedDir / "links.jsonl").generic_string();
    links_ = read_link_dependencies(options, out_root_ / links_path, outputs_.at(links_path), reader);
    for (const auto& extractor : options.profile.source_fact_extractors) {
        if (extractor != "language" && extractor != "retool")
            throw_index_error("generation-admission-unsupported", "Extractor dependency closure is not known.");
        // Automatic Retool layout is derived solely from the admitted inventory.
        if (extractor == "retool" && !options.profile.automatic_project_files) retool_ = true;
    }
    if (retool_) retool_environment_ = retool_generation_environment(root_, fact_paths(sources_));
    // Both compact JSON identities have the same prefix through "links".
    // Fork the hash there so the portable copy only omits "out_root".
    Fnv1a64Hasher common;
    common.update(R"({"generator":)");
    common.update(Json(kGeneratorVersion).dump());
    common.update(R"(,"inputs":)");
    hash_worktree_identity(common, options, sources_);
    common.update(R"(,"links":)");
    common.update(Json(links_).dump());
    auto local = common;
    local.update(R"(,"out_root":)");
    local.update(Json(out_root_.generic_string()).dump());
    const auto tail = Json{{"outputs", output_identity}, {"policy", "generation-inputs-and-output-v1"},
                           {"retool", retool_environment_}, {"root", root_.generic_string()}}.dump();
    for (auto* hash : {&common, &local}) {
        hash->update(",");
        hash->update(std::string_view(tail).substr(1));
    }
    fingerprint_ = local.digest();
    portable_fingerprint_ = common.digest();
    // During automatic reader preparation the verified manifest is already
    // owned by the current observation. Share its immutable bytes until the
    // final check, just as a publisher does. No parsed manifest is retained.
    if (observed_snapshot && !options.generated_snapshot &&
        (options.incremental_sources || (audit_automatic_sources && options.profile.automatic_project_files)))
        refresh_manifest_ = observed_snapshot->manifest_bytes;
    // A transferred inventory is private to verify_published_copy. Its
    // mandatory joint fence checks all sources, dependencies and outputs
    // after every reader has joined. Never run a watch on the load worker.
    if (!transferred) verify_unchanged(options);
}

std::string generation_fingerprint(const RuntimeOptions& options, const WorktreeInventory* expected_sources) {
    return GenerationAdmission(options, nullptr, false, expected_sources).fingerprint();
}

bool GenerationAdmission::matches_qualification(const std::string& qualified_fingerprint) const {
    return fingerprint_ == qualified_fingerprint && worktree_observation_complete(sources_) &&
        (!source_audit_ || source_audit_->scanned_files == sources_.source_facts.size());
}

GenerationAdmission::PendingReader::PendingReader(const RuntimeOptions& options, const VerifiedSnapshot& snapshot,
    std::function<bool()> membership, std::unique_ptr<AuditedWorktree> sources,
    const std::shared_ptr<const GeneratedSnapshot>& reader) {
    if (!sources || !options.profile.automatic_project_files || !options.profile.bootstrap_only ||
        options.generated_snapshot || options.generation_admission || !snapshot.manifest_bytes ||
        !worktree_observation_complete(sources->inventory) ||
        sources->audit.scanned_files != sources->inventory.source_facts.size()) changed();
    observation_.reset(new GenerationAdmission(options, &snapshot, true, nullptr,
                                               std::move(membership), std::move(sources), nullptr, reader));
}

std::shared_ptr<const GenerationAdmission> GenerationAdmission::PendingReader::confirm(
    const RuntimeOptions& options, const VerifiedSnapshot& snapshot, const std::string& qualified_fingerprint) && {
    auto observed = std::move(observation_);
    if (!observed || options.generated_snapshot || options.generation_admission ||
        observed->refresh_manifest_ != snapshot.manifest_bytes ||
        !observed->matches_qualification(qualified_fingerprint)) return {};
    observed->verify_snapshot_bytes(snapshot);
    // A quiet subscription may save only intermediate membership enumeration.
    // Recheck the route, profile, source stamps, exclusions, links and outputs
    // after the wait. The reader still owes the final full byte pass.
    observed->verify_unchanged(options);
    return observed;
}

std::shared_ptr<const GenerationAdmission> GenerationAdmission::reuse(
    const RuntimeOptions& options, const std::string& qualified_fingerprint, const VerifiedSnapshot* observed_snapshot,
    std::function<bool()> unchanged_source_membership, bool audit_automatic_sources,
    std::unique_ptr<AuditedWorktree> observation, const std::shared_ptr<const GeneratedSnapshot>& reader) {
    if (observation && (!audit_automatic_sources || !observed_snapshot || !options.profile.automatic_project_files))
        changed();
    auto observed = std::shared_ptr<GenerationAdmission>(new GenerationAdmission(options, observed_snapshot,
        audit_automatic_sources, nullptr, std::move(unchanged_source_membership), std::move(observation), nullptr, reader));
    if (!observed->matches_qualification(qualified_fingerprint)) return {};
    return observed;
}

const DoctorSourceAudit* GenerationAdmission::doctor_source_audit(const RuntimeOptions& options) const {
    if (!source_audit_) return nullptr;
    verify_binding(options);
    return &*source_audit_;
}

std::string GenerationAdmission::source_metadata_digest(IdleGenerationCheckpoint::Digest digest) const {
    if (!worktree_observation_complete(sources_)) return {};
    const auto metadata = worktree_metadata_payload(sources_);
    return metadata.empty() ? std::string{} : digest(metadata);
}

std::string GenerationAdmission::audit_identity(IdleGenerationCheckpoint::Digest digest) const {
    if (!source_audit_) return {};
    const auto metadata = source_metadata_digest(digest);
    if (metadata.empty()) return {};
    Json output = Json::array();
    for (const auto& [path, entry] : outputs_) {
        const auto& m = entry.metadata;
        output.push_back({path, entry.content_hash, m.device_id, m.file_id, m.byte_count,
                          m.modified_ticks, m.changed_ticks});
    }
    return digest(Json::array({fingerprint_, metadata, output, links_, source_audit_->scanned_files}).dump());
}

void GenerationAdmission::verify_observed_content(const RuntimeOptions& options, const VerifiedSnapshot& snapshot,
                                                   const WorktreeInventory& inventory) const {
    if (!same_inventory(sources_, inventory) || !worktree_observation_complete(inventory)) changed();
    verify_snapshot_bytes(snapshot);
    verify_unchanged(options, true);
}

void GenerationAdmission::verify_snapshot_bytes(const VerifiedSnapshot& snapshot) const {
    if (snapshot.out_root != out_root_ || snapshot.fingerprints.size() != outputs_.size() ||
        snapshot.snapshot_id != snapshot_) changed();
    for (const auto& [path, expected] : outputs_) {
        const auto found = snapshot.fingerprints.find(path);
        if (found == snapshot.fingerprints.end() || found->second.metadata != expected.metadata ||
            found->second.content_hash != expected.content_hash) changed();
    }
}

std::size_t GenerationAdmission::publish_staged_copy(const RuntimeOptions& candidate, const RuntimeOptions& destination,
                                                     const std::function<void()>& before_commit, bool allow_clone) const {
    std::size_t cloned = 0;
    verify_binding(candidate);
    verify_generation_binding(destination, root_, destination.out_root, profile_hash_);
    if (destination.out_root == out_root_) changed();
    verify_outputs(candidate);
    generated_io::publish_staged_snapshot(destination.out_root, kGeneratedDir, [&](const fs::path& stage) {
        std::map<fs::path, FileMetadata> staged;
        for (const auto& [path, expected] : outputs_) {
            const auto target = stage / fs::path(path).lexically_relative(kGeneratedDir);
            fs::create_directories(target.parent_path());
            if (allow_clone && generated_io::clone_staged_file(out_root_ / path, target)) {
                const auto actual = stream_snapshot_file(target, expected.metadata.byte_count, [](std::string_view) {});
                if (actual.content_hash != expected.content_hash) changed();
                staged.emplace(target, actual.metadata);
                ++cloned;
                continue;
            }
            std::ofstream output(target, std::ios::binary | std::ios::trunc);
            if (!output) throw_index_error("publication-stage-failed", "Cannot write publication staging.");
            const auto actual = stream_snapshot_file(out_root_ / path, expected.metadata.byte_count,
                [&](std::string_view bytes) {
                    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    if (!output) throw_index_error("publication-stage-failed", "Cannot write publication staging.");
                });
            output.close();
            if (!output) throw_index_error("publication-stage-failed", "Cannot finish publication staging.");
            if (actual.metadata != expected.metadata || actual.content_hash != expected.content_hash) changed();
            staged.emplace(target, file_metadata(target));
        }
        before_commit();
        verify_outputs(candidate);
        for (const auto& [path, metadata] : staged)
            if (!fs::is_regular_file(fs::symlink_status(path)) || file_metadata(path) != metadata) changed();
    });
    return cloned;
}

std::shared_ptr<const GenerationAdmission> GenerationAdmission::verify_published_copy(
    const RuntimeOptions& source, const RuntimeOptions& destination,
    const std::function<VerifiedSnapshot()>& load, VerifiedSnapshot& snapshot,
    AdmissionTimings& timings, double& bind_ms) const {
    verify_binding(source);
    verify_generation_binding(destination, root_, destination.out_root, profile_hash_);
    if (!worktree_observation_complete(sources_)) changed();
    // Only distinct output trees outside an automatic project can be
    // streamed separately. Mixed trees need the ordinary collision table.
    const auto separate = [](const fs::path& a, const fs::path& b) {
        const auto [i, j] = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
        return i != a.end() && j != b.end();
    };
    const bool joint = source.profile.automatic_project_files && separate(root_, out_root_) &&
        separate(root_, destination.out_root) && separate(out_root_, destination.out_root);
    VerifiedSnapshot observed;
    std::shared_ptr<const GenerationAdmission> published;
    const auto load_and_bind = [&] {
        observed = load();
        const auto started = SteadyClock::now();
        published.reset(new GenerationAdmission(destination, &observed, false, nullptr,
                                                unchanged_source_membership_, nullptr, &sources_));
        bind_ms = elapsed_ms_since(started);
    };
    if (joint) {
        // Both read locks span this operation. Open the source fence before
        // either tree is read. The bounded loader checks the destination's
        // layout, manifest, sizes, identities and every artifact byte.
        verify_sources(source, {}, &timings);
        verify_outputs(source);
        OutputFiles files;
        append_output_files(files);
        verify_transfer_files(source, std::move(files), nullptr, &timings, [&] {
            const ScopedWorkerLimit single(1);
            load_and_bind();
        });
        require_common_inputs(*published);
        verify_joint_fence(source, *published, destination, &timings);
        timings.destination_load_bytes = published->reused_output_bytes_;
    } else {
        load_and_bind();
        verify_content_together(source, *published, destination, nullptr, &timings);
    }
    snapshot = std::move(observed);
    return published;
}

std::shared_ptr<const GenerationAdmission> GenerationAdmission::published_copy(
    const RuntimeOptions& source, const RuntimeOptions& destination) const {
    verify_binding(source);
    auto published = std::shared_ptr<const GenerationAdmission>(new GenerationAdmission(
        destination, nullptr, false, nullptr, unchanged_source_membership_));
    if (!worktree_observation_complete(sources_) ||
        !worktree_observation_complete(published->sources_) ||
        published->portable_fingerprint_ != portable_fingerprint_) changed();
    // Both copies share identical source observations. Fence both output trees
    // and the complete common dependency closure while hashing shared paths once.
    verify_content_together(source, *published, destination);
    return published;
}

void GenerationAdmission::verify_binding(const RuntimeOptions& options) const {
    verify_generation_binding(options, root_, out_root_, profile_hash_);
}

void GenerationAdmission::verify_sources(const RuntimeOptions& options, const std::function<bool()>& membership,
                                         AdmissionTimings* timings) const {
    const auto started = timings ? SteadyClock::now() : SteadyClock::time_point{};
    const bool quiet = membership && membership();
    const auto checked = timings ? SteadyClock::now() : SteadyClock::time_point{};
    if (timings) timings->membership_ms += std::chrono::duration<double, std::milli>(checked - started).count();
    if (quiet) require_worktree_metadata_stable(options, sources_);
    else {
        if (timings) ++timings->membership_walks;
        require_worktree_stable(options, sources_);
    }
    verify_links(options, links_);
    if (retool_ && retool_generation_environment(root_, fact_paths(sources_)) != retool_environment_) changed();
    if (timings) timings->inputs_ms += elapsed_ms_since(checked);
}

void GenerationAdmission::verify_outputs(const RuntimeOptions& options) const {
    if (refresh_manifest_ && !options.generated_snapshot) {
        // The constructor parsed the layout. Reuse it only for the exact same
        // bytes, with a fresh filesystem walk and all original stamps.
        std::set<std::string> paths;
        for (const auto& entry : outputs_) paths.insert(entry.first);
        verify_snapshot_filesystem(out_root_, paths);
        verify_manifest_bytes(out_root_, *refresh_manifest_);
    } else {
        const auto paths = expected_generated_relative_files(options);
        verify_snapshot_filesystem(out_root_, {paths.begin(), paths.end()});
    }
    for (const auto& [path, value] : outputs_)
        if (file_metadata(out_root_ / path) != value.metadata) changed();
}

void GenerationAdmission::verify_unchanged(const RuntimeOptions& options, bool complete_inventory) const {
    if (complete_inventory) verify_with_membership(options, {}, nullptr);
    else verify_with_membership(options, unchanged_source_membership_, nullptr);
}

void GenerationAdmission::verify_with_membership(const RuntimeOptions& options,
                                                  const std::function<bool()>& membership,
                                                  AdmissionTimings* timings) const {
    verify_binding(options);
    verify_sources(options, membership, timings);
    const auto started = timings ? SteadyClock::now() : SteadyClock::time_point{};
    verify_outputs(options);
    if (timings) timings->outputs_ms += elapsed_ms_since(started);
}

IndexFreshness GenerationAdmission::assess(const RuntimeOptions& options, AdmissionTimings* timings) const {
    verify_with_membership(options, unchanged_source_membership_, timings);
    return verified_freshness();
}

IndexFreshness GenerationAdmission::assess_candidate(const RuntimeOptions& options, AdmissionTimings& timings,
                                                      const std::function<bool()>& membership) const {
    if (options.generation_admission.get() != this || !options.incremental_sources || options.generated_snapshot ||
        !options.profile.automatic_project_files || !options.profile.bootstrap_only || !source_audit_ ||
        !unchanged_source_membership_ || !membership) changed();
    verify_with_membership(options, membership, &timings);
    return verified_freshness();
}

IndexFreshness GenerationAdmission::assess_session(const RuntimeOptions& options,
                                                    const WorktreeInventory& observed) const {
    if (!options.generated_snapshot || options.generated_snapshot->id() != snapshot_ ||
        !worktree_observation_complete(observed) || !same_inventory(sources_, observed)) changed();
    verify_content(options);
    return verified_freshness();
}

IndexFreshness GenerationAdmission::verified_freshness() const {
    IndexFreshness result;
    result.status = "current";
    result.mode = "qualified-generation-live-inputs";
    result.current = result.fully_verified = true;
    result.snapshot_id = snapshot_;
    result.source_count = static_cast<int>(sources_.documents.size());
    return result;
}

std::unique_ptr<const IdleGenerationCheckpoint> GenerationAdmission::idle_checkpoint(
    IdleGenerationCheckpoint::Digest digest) const {
    const auto metadata = worktree_metadata_payload(sources_);
    if (metadata.empty()) return {};
    auto result = std::unique_ptr<IdleGenerationCheckpoint>(new IdleGenerationCheckpoint(digest));
    result->root_ = root_;
    result->out_root_ = out_root_;
    result->profile_hash_ = profile_hash_;
    result->source_metadata_ = digest(metadata);
    if (retool_) result->retool_environment_ = digest(retool_environment_.dump());
    result->outputs_.reserve(outputs_.size());
    for (const auto& [path, value] : outputs_) result->outputs_.emplace_back(path, value.metadata);
    result->links_.assign(links_.begin(), links_.end());
    return result;
}

IdleGenerationCheckpoint::Verification IdleGenerationCheckpoint::verify(const RuntimeOptions& options) const {
    Verification result;
    verify_generation_binding(options, root_, out_root_, profile_hash_);
    const auto live = observe_worktree_metadata(options, {}, &result.scan);
    if (live.payload.empty() || digest_(live.payload) != source_metadata_) changed();
    const auto links_start = SteadyClock::now();
    verify_links(options, links_);
    if (!retool_environment_.empty() &&
        digest_(retool_generation_environment(root_, live.fact_paths).dump()) != retool_environment_) changed();
    result.links_ms = elapsed_ms_since(links_start);
    const auto outputs_start = SteadyClock::now();
    const auto paths = expected_generated_relative_files(options);
    verify_snapshot_filesystem(out_root_, {paths.begin(), paths.end()});
    for (const auto& [path, metadata] : outputs_)
        if (file_metadata(out_root_ / path) != metadata) changed();
    result.outputs_ms = elapsed_ms_since(outputs_start);
    return result;
}

std::size_t IdleGenerationCheckpoint::retained_bytes() const noexcept {
    const auto storage = [](const auto& entries) {
        std::size_t bytes = entries.capacity() * sizeof(typename std::decay_t<decltype(entries)>::value_type);
        for (const auto& entry : entries) bytes += entry.first.capacity() + 1;
        return bytes;
    };
    return sizeof(*this) + (root_.native().capacity() + out_root_.native().capacity() + 2) * sizeof(fs::path::value_type) +
        profile_hash_.capacity() + source_metadata_.capacity() + retool_environment_.capacity() + 3 +
        storage(outputs_) + storage(links_);
}

const WorktreeInventory* GenerationAdmission::prepare_sources(
    const RuntimeOptions& options, std::map<fs::path, FileFingerprint>& files) const {
    // Automatic discovery produces unique relative names. In the common
    // case all outputs also lie outside the project. A mixed tree or an
    // explicit profile keeps native path deduplication and collision checks.
    const auto outside = [&](const auto& output) {
        const auto relative = output.first.lexically_relative(root_);
        return !relative.empty() && *relative.begin() == "..";
    };
    if (options.profile.automatic_project_files && std::all_of(files.begin(), files.end(), outside))
        return &sources_;
    sources_.for_each_file([&](const auto& source, const WorktreeSourceState* other) {
        const auto& [path, state] = source;
        if (other && (other->metadata != state.metadata || other->content_hash != state.content_hash)) changed();
        const auto entry = files.try_emplace(files.end(), root_ / path, FileFingerprint{state.metadata, state.content_hash});
        if (entry->second.metadata != state.metadata || entry->second.content_hash != state.content_hash) changed();
    });
    return nullptr;
}

void GenerationAdmission::append_output_files(std::map<fs::path, FileFingerprint>& files) const {
    for (const auto& [path, expected] : outputs_) {
        const auto [entry, inserted] = files.emplace(out_root_ / path, expected);
        if (!inserted && (entry->second.metadata != expected.metadata ||
                          entry->second.content_hash != expected.content_hash)) changed();
    }
}

void GenerationAdmission::verify_content(const RuntimeOptions& options) const {
    // A healthy native observation can already certify membership before the
    // byte pass. The final full inventory still fences every verified byte.
    verify_unchanged(options);
    std::map<fs::path, FileFingerprint> files;
    append_output_files(files);
    const auto* sources = prepare_sources(options, files);
    verify_files(files, root_, sources);
    verify_unchanged(options, true);
}

void GenerationAdmission::verify_refresh_content(const RuntimeOptions& options) const {
    if (!options.profile.automatic_project_files) return verify_content(options);
    std::exception_ptr source_race;
    try {
        verify_content(options);
        return;
    } catch (const CliError& error) {
        if (error.code() != "generation-admission-changed" &&
            error.code() != "file-changed-during-verification") throw;
        if (error.code() == "file-changed-during-verification" && error.diagnostic().is_object() &&
            error.diagnostic().value("stage", "") == "source-inventory")
            source_race = std::current_exception();
    } catch (const fs::filesystem_error& error) {
        // An editor may replace an admitted input between stat and open.
        if (error.code() != std::errc::no_such_file_or_directory && error.code() != std::errc::not_a_directory)
            throw;
        const auto path = error.path1().lexically_relative(root_).generic_string();
        if (!sources_.documents.contains(path) && !sources_.source_facts.contains(path)) throw;
    }

    // The byte pass covers both inputs and outputs. An ambiguous mismatch
    // needs independent evidence, without the native membership shortcut.
    if (!source_race) {
        try {
            require_worktree_stable(options, sources_);
        } catch (const CliError& error) {
            if (error.code() != "file-changed-during-verification") throw;
            source_race = std::current_exception();
        }
        if (!source_race) changed();
    }

    // A confirmed edit must not hide a concurrent publication change.
    // Only this failed attempt pays for an output-only byte pass.
    try {
        verify_binding(options);
        verify_outputs(options);
        std::map<fs::path, FileFingerprint> outputs;
        append_output_files(outputs);
        verify_files(outputs);
        verify_outputs(options);
        verify_links(options, links_);
        verify_binding(options);
    } catch (const CliError& error) {
        if (error.code() == "file-changed-during-verification") changed();
        throw;
    }
    std::rethrow_exception(source_race);
}

VerifiedSnapshot GenerationAdmission::verify_and_load_snapshot(
    const RuntimeOptions& options, std::uintmax_t max_bytes, std::uintmax_t max_file_bytes) const {
    verify_unchanged(options);
    std::map<fs::path, FileFingerprint> files;
    const auto* sources = prepare_sources(options, files);
    VerifiedSnapshot snapshot;
    // The first worker owns the snapshot task. Reserve only its additional
    // readers, so source and output streams together stay within the same cap.
    static_assert(kRefreshSnapshotReaders < kMaxVerificationReaders);
    const bool large_snapshot = std::thread::hardware_concurrency() >= kMaxVerificationReaders &&
        std::any_of(outputs_.begin(), outputs_.end(), [](const auto& entry) {
            return entry.second.metadata.byte_count >= kConcurrentSnapshotBytes;
        });
    const auto budget = worker_count_for_items(kMaxVerificationReaders);
    const auto snapshot_readers = large_snapshot && budget == kMaxVerificationReaders ? kRefreshSnapshotReaders : 1u;
    verify_files(files, root_, sources, [&] {
        // A smaller budget serializes the nested reads, without switching
        // off the refresh loader's inventory and closing metadata checks.
        const ScopedWorkerLimit nested(snapshot_readers);
        snapshot = large_snapshot ? load_refresh_snapshot(out_root_, max_bytes, max_file_bytes)
                                  : load_verified_snapshot(out_root_, max_bytes, max_file_bytes);
    }, budget - (snapshot_readers - 1));
    verify_snapshot_bytes(snapshot);
    verify_unchanged(options, true);
    return snapshot;
}

void GenerationAdmission::require_common_inputs(const GenerationAdmission& other) const {
    // Sharing a live inventory walk requires equal observations, including
    // metadata and external dependencies, not just the portable content digest.
    if (root_ != other.root_ || profile_hash_ != other.profile_hash_ ||
        portable_fingerprint_ != other.portable_fingerprint_ ||
        !same_inventory(sources_, other.sources_) ||
        links_ != other.links_ || retool_ != other.retool_ || retool_environment_ != other.retool_environment_ ||
        !worktree_observation_complete(sources_) || !worktree_observation_complete(other.sources_)) changed();
}

void GenerationAdmission::verify_joint_fence(const RuntimeOptions& options,
    const GenerationAdmission& other, const RuntimeOptions& other_options, AdmissionTimings* timings) const {
    verify_binding(options);
    other.verify_binding(other_options);
    verify_sources(options, {}, timings);
    verify_outputs(options);
    other.verify_outputs(other_options);
}

std::size_t GenerationAdmission::verify_content_together(const RuntimeOptions& options,
    const GenerationAdmission& other, const RuntimeOptions& other_options,
    std::unique_ptr<AuditedWorktree>* capture, AdmissionTimings* timings) const {
    if (capture) capture->reset();
    require_common_inputs(other);
    verify_joint_fence(options, other, other_options, timings);
    OutputFiles files;
    append_output_files(files);
    other.append_output_files(files);
    std::unique_ptr<AuditedWorktree> live;
    const auto count = verify_transfer_files(options, std::move(files), capture ? &live : nullptr, timings);
    // A lost subscription or a failed closing walk invalidates the audit.
    verify_joint_fence(options, other, other_options, timings);
    if (live && unchanged_source_membership_()) *capture = std::move(live);
    return count;
}

std::size_t GenerationAdmission::verify_transfer_files(const RuntimeOptions& options, OutputFiles files,
    std::unique_ptr<AuditedWorktree>* capture, AdmissionTimings* timings, const std::function<void()>& load) const {
    // Each source path occurs once. The two output trees must each be
    // checked against their own stamps and bytes, even on clone-capable disks.
    const bool audit_sources = capture && options.profile.automatic_project_files &&
        unchanged_source_membership_ && unchanged_source_membership_();
    const auto* sources = audit_sources ? nullptr : prepare_sources(options, files);
    // The closing text audit always runs on its owner thread, with up to
    // two independent streams hashing the largest artifacts of each copy.
    constexpr unsigned shared_readers = 4;
    static_assert(ProjectFiles::max_text_workers + 2 == shared_readers &&
                  shared_readers <= kMaxVerificationReaders);
    auto readers = kMaxVerificationReaders;
    auto output_readers = audit_sources ? 2u : 0u;
#ifdef __APPLE__
    if (!audit_sources && options.profile.automatic_project_files && sources_.source_facts.size() >= 512) {
        readers = shared_readers;
        // A single queue starts with four large hashes, then bursts into
        // four small-file walks alongside the replacement reader. Dedicate
        // one stream to the outputs only when the path sets are disjoint.
        if (sources) output_readers = 1;
    }
#endif
    const auto verify_artifacts = [&files, &load, output_readers] {
        const auto start = SteadyClock::now();
        const auto count = verify_files(files, {}, nullptr, load, output_readers);
        return std::pair{count, elapsed_ms_since(start)};
    };
    std::future<std::pair<std::size_t, double>> outputs;
    if (output_readers && worker_count_for_items(readers) >= shared_readers &&
        std::any_of(files.begin(), files.end(), [](const auto& entry) {
            return entry.second.metadata.byte_count >= kConcurrentSnapshotBytes;
        })) {
        outputs = std::async(verify_artifacts);
    }

    std::unique_ptr<AuditedWorktree> live;
    std::size_t verified_files = 0;
    const auto start = SteadyClock::now();
    if (audit_sources) {
        live = audit_selected_sources(options, sources_);
        verified_files = live->audit.scanned_files;
    } else if (outputs.valid()) {
        verified_files = verify_files({}, root_, sources, {}, readers - output_readers);
    }
    if (timings && (audit_sources || outputs.valid()))
        timings->source_read_ms += elapsed_ms_since(start);
    if (outputs.valid()) {
        const auto [count, elapsed] = outputs.get();
        verified_files += count;
        if (timings) timings->artifact_read_ms += elapsed;
    } else {
        const auto queued = SteadyClock::now();
        verified_files += verify_files(files, root_, sources, load, readers);
        if (timings) {
            auto& duration = audit_sources ? timings->artifact_read_ms : timings->mixed_read_ms;
            duration += elapsed_ms_since(queued);
        }
    }
    if (live) *capture = std::move(live);
    return verified_files;
}

} // namespace shin::context
