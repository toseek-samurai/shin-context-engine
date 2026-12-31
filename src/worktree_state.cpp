#include "context_internal.h"
#include "worktree_state.h"
#include "build_storage.h"
#include "project_files.h"
#include "source_read.h"
#ifdef __APPLE__
#include "project_leaf_macos.h"
#endif
#include <ranges>

namespace shin::context {

CandidateReads::CandidateReads(Digest digest)
    : digest_(digest), bytes_(build_scratch_storage()), rows_(build_scratch_storage()) {}

std::optional<CandidateReads::Entry> CandidateReads::find(const fs::path& root, std::string_view path,
                                                          std::size_t ordinal) const {
    if (root_.empty() || root != root_) return {};
    if (ordinal >= rows_.size() || name(rows_[ordinal]) != path) {
        const auto it = std::ranges::lower_bound(rows_, path, {}, [&](const Row& row) { return name(row); });
        if (it == rows_.end() || name(*it) != path) return {};
        ordinal = static_cast<std::size_t>(it - rows_.begin());
    }
    const auto& row = rows_[ordinal];
    const auto hashes = std::string_view(bytes_).substr(row.offset + row.path_size);
    return Entry{row.metadata, hashes.substr(0, row.hash_size), hashes.substr(row.hash_size, digest_size)};
}

struct CandidateCapture {
    CandidateReads* output;

    explicit CandidateCapture(CandidateReads* reads) : output(reads) {
        if (output) *output = CandidateReads(output->digest_);
    }
    void add(const ProjectFiles::VerifiedText& text) {
        auto& out = *output;
        if (!out.digest_ || out.rows_.size() >= out.max_files ||
            text.path.size() > UINT16_MAX || text.content_hash.size() > UINT16_MAX) return;
        const auto bytes = text.path.size() + text.content_hash.size() + out.digest_size;
        if (bytes > out.max_bytes - out.bytes_.size()) return;
        const auto sha = out.digest_(text.content);
        if (sha.size() != out.digest_size) return;
        // Reserve once. Only touch the pages used by this observation.
        // Store offsets so that movement and sorting cannot invalidate keys.
        if (out.rows_.empty()) {
            out.bytes_.reserve(out.max_bytes);
            out.rows_.reserve(out.max_files);
        }
        out.rows_.push_back({text.metadata, static_cast<std::uint32_t>(out.bytes_.size()),
            static_cast<std::uint16_t>(text.path.size()), static_cast<std::uint16_t>(text.content_hash.size())});
        out.bytes_.append(text.path).append(text.content_hash).append(sha);
    }
    void finish(const fs::path& root, const WorktreeInventory& inventory) {
        if (!output || !worktree_observation_complete(inventory)) return;
        std::ranges::sort(output->rows_, {}, [&](const auto& row) { return output->name(row); });
        output->root_ = root;
    }
};

namespace {

using SourceState = WorktreeSourceState;
using CurrentInventory = WorktreeInventory;

template <typename Work>
auto observe_source(const std::string& operation, Work&& work) {
    try {
        return work();
    } catch (const CliError&) {
        throw;
    } catch (const std::system_error& error) {
        throw_source_observation_error(operation, error.code());
    }
}

struct ChangeCounts {
    int added = 0;
    int removed = 0;
    int changed = 0;

    int total() const { return added + removed + changed; }
};

std::uintmax_t required_byte_count(const Json& row,
                                   const std::string& field,
                                   const std::string& location) {
    const Json* value = find_json_field(row, field);
    if (value == nullptr || !value->is_number_integer()) {
        throw_index_error("worktree-manifest-invalid",
                          location + "." + field + " must be a non-negative integer.", false);
    }
    try {
        if (value->is_number_unsigned()) {
            return value->get<std::uintmax_t>();
        }
        const std::int64_t parsed = value->get<std::int64_t>();
        if (parsed < 0) {
            throw std::out_of_range("negative");
        }
        return static_cast<std::uintmax_t>(parsed);
    } catch (const std::exception&) {
        throw_index_error("worktree-manifest-invalid",
                          location + "." + field + " is outside the supported range.", false);
    }
}

// The manifest outlives this comparison. Borrow its strings and keep only
// the fields used by the merge, not another tree of owned worktree states.
struct RecordedSource {
    std::string_view path, status, content_hash;
    std::uintmax_t byte_count;
};

std::vector<RecordedSource> recorded_sources(const Json& manifest, const std::string& field) {
    const Json* rows = find_json_field(manifest, field);
    if (rows == nullptr || !rows->is_array()) {
        throw_index_error("worktree-manifest-invalid",
                          "Generated manifest " + field + " must be an array.", false);
    }
    std::vector<RecordedSource> sources;
    sources.reserve(rows->size());
    bool ordered = true;
    const auto invalid_path = [&] {
        throw_index_error("worktree-manifest-invalid",
                          "Generated manifest " + field + " has an invalid or duplicate path.", false);
    };
    for (const Json& row : *rows) {
        if (!row.is_object()) {
            throw_index_error("worktree-manifest-invalid",
                              "Generated manifest " + field + " row must be an object.", false);
        }
        const auto text = [&](const std::string& key) -> const std::string& {
            static const std::string empty;
            const auto* value = find_json_field(row, key);
            return value && value->is_string() ? value->get_ref<const std::string&>() : empty;
        };
        const auto& path = text("path");
        const auto bytes = required_byte_count(row, "bytes", field);
        if (!profile_relative_path_valid(path)) invalid_path();
        if (!sources.empty() && sources.back().path >= path) ordered = false;
        sources.push_back({path, text("status"), text("content_hash"), bytes});
    }
    // Older or independently produced manifests may use a different order.
    // Check every row even when the caller asks for no change details.
    if (!ordered) {
        std::ranges::sort(sources, {}, &RecordedSource::path);
        if (std::ranges::adjacent_find(sources, {}, &RecordedSource::path) != sources.end()) invalid_path();
    }
    return sources;
}

std::map<std::string, SourceState> current_document_sources(const RuntimeOptions& options,
                                                            const std::vector<std::string>& paths) {
    std::vector<SourceState> states(paths.size());
    parallel_for_indices(paths.size(), [&](std::size_t index) {
        const FileFingerprint fingerprint = source_fingerprint_file(
            options.root / paths[index], "read-source-content");
        states[index] = {paths[index], "", fingerprint.content_hash,
                         fingerprint.metadata.byte_count, fingerprint.metadata, true};
    }, kMaxVerificationReaders);
    std::map<std::string, SourceState> result;
    for (SourceState& state : states) {
        result.emplace(state.path, std::move(state));
    }
    return result;
}

void append_source_fingerprints(const RuntimeOptions& options, std::span<const std::string> paths,
                                DoctorSourceAudit* audit, WorktreeInventory::Selection& result) {
    std::vector<SourceState> states(paths.size());
    const auto observe = [&](std::size_t index) {
        const std::string& path = paths[index];
        const fs::path full_path = options.root / path;
        const FileMetadata metadata = source_file_metadata(full_path, "read-source-metadata");
        if (options.profile.source_fact_max_file_bytes > 0 &&
            metadata.byte_count >
                static_cast<std::uintmax_t>(options.profile.source_fact_max_file_bytes)) {
            states[index] = {path, "skipped-large", "", metadata.byte_count, metadata, true};
            return;
        }
        FileFingerprint fingerprint;
        if (audit) {
            const auto content = read_project_text(options.root, path,
                static_cast<std::size_t>(options.profile.source_fact_max_file_bytes));
            if (content.size() != metadata.byte_count ||
                source_file_metadata(full_path, "verify-source-metadata") != metadata)
                throw_source_changed_during_verification("verify-source-metadata");
            fingerprint = {metadata, fnv1a64(content)};
            ++audit->scanned_files;
        } else {
            fingerprint = source_fingerprint_file(full_path, "read-source-content", &metadata);
        }
        states[index] = {path, "scanned", fingerprint.content_hash,
                         fingerprint.metadata.byte_count, fingerprint.metadata, true};
    };
    // The capped fallback retains at most one full source body.
    if (audit) {
        for (std::size_t i = 0; i < paths.size(); ++i) observe(i);
    } else parallel_for_indices(paths.size(), observe, kMaxVerificationReaders);
    for (SourceState& state : states) {
        result.emplace(state.path, std::move(state));
    }
}

struct Selection {
    std::vector<std::string> documents;
    SourceFactPathResult facts;
    ProjectIgnoreBinding exclusions;
};

Selection select_worktree(const RuntimeOptions& options, const char* operation, ProjectFiles::Scan mode,
                          const ProjectFiles::TextVisitor& visit = {},
                          const std::function<void()>& checkpoint = {}, const SnapshotSourceNames* name_hints = nullptr,
                          const std::function<void()>& progress = {}, ProjectFileClassifications* classifications = nullptr,
                          MetadataScanStats* stats = nullptr, ProjectFiles::HashHints* hashes = nullptr) {
    if (options.profile.automatic_project_files) {
        auto project = ProjectFiles::scan(options.profile, options.root, visit, checkpoint, mode, name_hints,
                                          progress, classifications, hashes);
        if (stats) {
            stats->reads = project.classification_reads;
            stats->read_bytes = project.classification_bytes;
        }
        return {std::move(project.documents), std::move(project.sources), std::move(project.exclusions)};
    }
    auto documents = observe_source(operation, [&] { return enumerate_source_paths(options.profile, options.root); });
    return {std::move(documents), enumerate_source_fact_paths(options.profile, options.root), {}};
}

void verify_file_stamps(const RuntimeOptions& options, const WorktreeInventory& inventory) {
    // A document can also supply source facts. Check both expectations
    // against one live stat in this pass. Never carry it across a fence.
    struct Check {
        const std::string& path;
        const FileMetadata& expected;
    };
    const auto verify = [&](Check check) {
        if (source_file_metadata(options.root / check.path, "verify-source-metadata") != check.expected)
            throw_source_changed_during_verification("verify-source-metadata");
    };
    // Borrow the ordered keys until the workers join. Use the text reader
    // ceiling here too: two independent output streams can still be active.
    const auto workers = std::min(ProjectFiles::max_text_workers,
                                  worker_count_for_items(inventory.source_facts.size(), 512));
    std::vector<Check> checks;
    if (workers > 1) checks.reserve(inventory.source_facts.size());
    inventory.for_each_file([&](const auto& entry, const WorktreeSourceState* other) {
        const auto& [path, state] = entry;
        if (!state.has_metadata || (other && (!other->has_metadata || other->metadata != state.metadata)))
            throw_source_changed_during_verification("verify-source-metadata");
        if (workers > 1) checks.push_back({path, state.metadata});
        else verify({path, state.metadata});
    });
    if (!checks.empty())
        parallel_for_worker_indices(checks.size(), workers, [&](unsigned, std::size_t index) {
            verify(checks[index]);
        });
}

void verify_inventory_stable(const RuntimeOptions& options, const CurrentInventory& inventory) {
    const auto after = select_worktree(options, "enumerate-source-entry", ProjectFiles::Scan::verification);
    // The scan ends with a live read of all rule files and negative lookups.
    // Require exactly that revision and directory set before checking every
    // file stamp. No caller code, cache write or other fence runs in between.
    inventory.require_selection(after.documents, after.facts, after.exclusions);
    verify_file_stamps(options, inventory);
}

CurrentInventory load_current_inventory(const RuntimeOptions& options, DoctorSourceAudit* audit,
                                        const std::function<bool()>& unchanged_source_membership,
                                        const SnapshotSourceNames* name_hints, CandidateCapture& capture,
                                        const std::function<bool()>& source_event) {
    CurrentInventory inventory;
    ProjectFiles::TextVisitor visit;
    bool probed = false;
    if (options.profile.automatic_project_files) {
        visit = [&](std::span<const ProjectFiles::VerifiedText> batch) {
            for (const auto& item : batch) {
                if (audit) ++audit->scanned_files;
                if (audit && capture.output) capture.add(item);
                inventory.source_facts.emplace(item.path, SourceState{item.path, "scanned",
                    item.content_hash, item.metadata.byte_count, item.metadata, true});
            }
            // The batch readers have joined. An event can be late or cover
            // ignored files. Require a live mismatch before stopping, and
            // never let a burst turn this linear walk into repeated scans.
            if (audit && !probed && source_event && source_event()) {
                probed = true;
                verify_file_stamps(options, inventory);
            }
        };
    }
    const auto scan = audit ? ProjectFiles::Scan::verification : ProjectFiles::Scan::fingerprint;
    auto selection = select_worktree(options, "enumerate-source-root", scan, visit, {}, name_hints);
    if (visit && selection.facts.capped_file_count != 0) {
        // Capping selects paths in sorted order, independent of traversal order.
        inventory.source_facts.clear();
        if (audit) *audit = {};
    }
    const auto selected = selection.facts.paths.size();
    if (inventory.source_facts.size() < selected) {
        // Only this walk's pinned reads can supply fingerprints. A cached
        // classification says nothing about content, so stream those paths.
        if (!inventory.source_facts.empty())
            std::erase_if(selection.facts.paths, [&](const auto& path) { return inventory.source_facts.contains(path); });
        append_source_fingerprints(options, selection.facts.paths, audit, inventory.source_facts);
    }
    if (inventory.source_facts.size() != selected)
        throw_source_changed_during_verification("enumerate-source-entry");
    if (options.profile.automatic_project_files) {
        inventory.exclusions = selection.exclusions;
        for (const auto& path : selection.documents) {
            auto document = inventory.source_facts.at(path);
            document.status.clear();
            inventory.documents.emplace(path, std::move(document));
        }
    } else inventory.documents = current_document_sources(options, selection.documents);
    inventory.source_fact_candidate_files = selection.facts.candidate_file_count;
    inventory.source_fact_capped_files = selection.facts.capped_file_count;
    if (unchanged_source_membership && unchanged_source_membership())
        require_worktree_metadata_stable(options, inventory);
    else verify_inventory_stable(options, inventory);
    return inventory;
}

template <typename Documents, typename Facts, typename ReadMetadata>
std::string metadata_payload(const Documents& documents, const Facts& facts,
                             const ProjectIgnoreBinding& exclusions, int candidates, int capped, ReadMetadata read) {
    constexpr std::size_t limit = 4 * 1024 * 1024;
    std::string out;
    const auto number = [&](const auto value) {
        out.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto path = [&](const std::string& value) {
        number(value.size());
        out.append(value);
    };
    const auto fits = [&](std::size_t text_bytes, std::size_t field_bytes) {
        const auto remaining = limit - out.size();
        return field_bytes <= remaining && text_bytes <= remaining - field_bytes;
    };
    if (!fits(exclusions.revision.size(), 2 * sizeof(int) + 2 * sizeof(std::size_t))) return {};
    number(candidates);
    number(capped);
    path(exclusions.revision);
    number(exclusions.directories.size());
    for (const auto& directory : exclusions.directories) {
        if (!fits(directory.size(), sizeof(std::size_t))) return {};
        path(directory);
    }
    auto doc = documents.begin();
    auto fact = facts.begin();
    while (doc != documents.end() || fact != facts.end()) {
        const bool document = doc != documents.end() && (fact == facts.end() || *doc <= *fact);
        const bool source = fact != facts.end() && (doc == documents.end() || *fact <= *doc);
        const auto& name = document ? *doc : *fact;
        if (document) ++doc;
        if (source) ++fact;
        constexpr auto fields = sizeof(std::size_t) + sizeof(unsigned char) + sizeof(FileMetadata);
        if (!fits(name.size(), fields)) return {};
        const auto metadata = read(name, document, source);
        number(static_cast<unsigned char>((document ? 1 : 0) | (source ? 2 : 0)));
        path(name);
        number(metadata.byte_count);
        number(metadata.modified_ticks);
        number(metadata.changed_ticks);
        number(metadata.device_id);
        number(metadata.file_id);
    }
    return out;
}

bool source_state_changed(const RecordedSource& baseline,
                          const SourceState& current,
                          bool compare_status) {
    return baseline.content_hash != current.content_hash ||
           baseline.byte_count != current.byte_count ||
           (compare_status && baseline.status != current.status);
}

template<class State>
Json state_json(const State* state) {
    if (state == nullptr) {
        return nullptr;
    }
    Json result = {
        {"content_hash", state->content_hash.empty() ? Json(nullptr) : Json(state->content_hash)},
        {"bytes", state->byte_count}
    };
    if (!state->status.empty()) {
        result["status"] = state->status;
    }
    return result;
}

void append_source_changes(const std::string& scope,
                           const std::vector<RecordedSource>& baseline,
                           const std::map<std::string, SourceState>& current,
                           bool compare_status,
                           int detail_limit,
                           ChangeCounts& counts,
                           Json& details) {
    auto left = baseline.begin();
    auto right = current.begin();
    auto append = [&](const std::string& change,
                      std::string_view path,
                      const RecordedSource* baseline_state,
                      const SourceState* current_state) {
        if (change == "added") {
            ++counts.added;
        } else if (change == "removed") {
            ++counts.removed;
        } else {
            ++counts.changed;
        }
        if (details.size() < static_cast<std::size_t>(detail_limit)) {
            details.push_back({
                {"category", scope},
                {"change", change},
                {"path", path},
                {"baseline", state_json(baseline_state)},
                {"worktree", state_json(current_state)}
            });
        }
    };
    while (left != baseline.end() || right != current.end()) {
        if (right == current.end() || (left != baseline.end() && left->path < right->first)) {
            append("removed", left->path, &*left, nullptr);
            ++left;
        } else if (left == baseline.end() || right->first < left->path) {
            append("added", right->first, nullptr, &right->second);
            ++right;
        } else {
            if (source_state_changed(*left, right->second, compare_status)) {
                append("changed", left->path, &*left, &right->second);
            }
            ++left;
            ++right;
        }
    }
}

void hash_json_string(Fnv1a64Hasher& hash, const std::string& value) {
    // Keep the JSON writer's escaping and strict UTF-8 checks on the slow path.
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) {
            return c < 0x20 || c >= 0x80 || c == '"' || c == '\\';
        })) {
        hash.update(Json(value).dump());
        return;
    }
    hash.update("\"");
    hash.update(value);
    hash.update("\"");
}

int manifest_nonnegative_int(const Json& object,
                             const std::string& field,
                             const std::string& location) {
    const Json* value = find_json_field(object, field);
    if (value == nullptr || !value->is_number_integer()) {
        throw_index_error("worktree-manifest-invalid",
                          location + "." + field + " must be a non-negative integer.", false);
    }
    try {
        const std::uint64_t parsed = value->is_number_unsigned()
                                         ? value->get<std::uint64_t>()
                                         : static_cast<std::uint64_t>(value->get<std::int64_t>());
        if ((!value->is_number_unsigned() && value->get<std::int64_t>() < 0) ||
            parsed > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            throw std::out_of_range("range");
        }
        return static_cast<int>(parsed);
    } catch (const std::exception&) {
        throw_index_error("worktree-manifest-invalid",
                          location + "." + field + " is outside the supported range.", false);
    }
}

}  // namespace

void WorktreeInventory::require_selection(const std::vector<std::string>& selected_documents,
                                         const SourceFactPathResult& facts, const ProjectIgnoreBinding& rules) const {
    // Compare the sorted enumeration directly with the observed keys.
    if (facts.candidate_file_count != source_fact_candidate_files ||
        facts.capped_file_count != source_fact_capped_files ||
        rules.revision != exclusions.revision || rules.directories != exclusions.directories ||
        !std::ranges::equal(selected_documents, std::views::keys(documents)) ||
        !std::ranges::equal(facts.paths, std::views::keys(source_facts)))
        throw_source_changed_during_verification("enumerate-source-entry");
}

WorktreeInventory observe_worktree(const RuntimeOptions& options, DoctorSourceAudit* audit,
                                  const std::function<bool()>& unchanged_source_membership,
                                  const SnapshotSourceNames* name_hints, CandidateReads* candidate,
                                  const std::function<bool()>& source_event) {
    CandidateCapture capture(candidate);
    auto inventory = load_current_inventory(options, audit, unchanged_source_membership, name_hints, capture, source_event);
    capture.finish(options.root, inventory);
    return inventory;
}

void require_worktree_metadata_stable(const RuntimeOptions& options, const WorktreeInventory& inventory) {
    // A metadata-only fence has no fresh inventory to supply the rule check.
    if (options.profile.automatic_project_files && !inventory.exclusions.current(options.root))
        throw_source_changed_during_verification("verify-project-exclusions");
    verify_file_stamps(options, inventory);
}

void require_worktree_stable(const RuntimeOptions& options, const WorktreeInventory& inventory) {
    verify_inventory_stable(options, inventory);
}

std::string worktree_metadata_payload(const WorktreeInventory& inventory) {
    return metadata_payload(std::views::keys(inventory.documents), std::views::keys(inventory.source_facts),
        inventory.exclusions, inventory.source_fact_candidate_files, inventory.source_fact_capped_files,
        [&](const std::string& path, bool document, bool source) {
            const auto& state = source ? inventory.source_facts.at(path) : inventory.documents.at(path);
            if (!state.has_metadata) throw_source_changed_during_verification("verify-source-metadata");
            if (document && source) {
                const auto& other = inventory.documents.at(path);
                if (!other.has_metadata || other.metadata != state.metadata)
                    throw_source_changed_during_verification("verify-source-metadata");
            }
            return state.metadata;
        });
}

namespace {
// The automatic selection has one sorted path per file, including documents.
// Re-read stamps only after enumeration. Keep a bounded window and feed the
// original encoder in order, independent of which reader finished first.
class InteractiveStamps {
public:
    InteractiveStamps(const fs::path& root, std::span<const std::string> paths)
        : root_(root), paths_(paths) {}

    FileMetadata next(const std::string& path) {
        if (paths_.empty() || paths_.front() != path)
            throw_source_changed_during_verification("verify-source-metadata");
        if (pos_ == stamps_.size()) refill();
        paths_ = paths_.subspan(1);
        return stamps_[pos_++];
    }

private:
    const fs::path& root_;
    std::span<const std::string> paths_;
    std::vector<FileMetadata> stamps_;
    std::size_t pos_ = 0;

    void refill() {
        const auto count = std::min<std::size_t>(paths_.size(), 4096);
        stamps_.resize(count);
        pos_ = 0;
        const auto workers = std::min(ProjectFiles::max_text_workers, worker_count_for_items(count, 512));
        const auto read = [&](unsigned part) {
            const auto begin = count * part / workers;
            const auto end = count * (part + 1) / workers;
#ifdef __APPLE__
            apfs::ClosingStamps closing(root_, paths_.subspan(begin, end - begin));
#endif
            for (auto i = begin; i < end; ++i) {
#ifdef __APPLE__
                if (const auto stamp = closing.next(paths_[i])) {
                    stamps_[i] = *stamp;
                    continue;
                }
#endif
                stamps_[i] = source_file_metadata(root_ / paths_[i], "verify-source-metadata");
            }
        };
        if (workers == 1) read(0);
        else run_parallel_workers(workers, [&](unsigned index, std::stop_token) { read(index); });
    }
};

WorktreeMetadataObservation observe_metadata(const RuntimeOptions& options, ProjectFiles::Scan mode,
                                              const std::function<void()>& checkpoint,
                                              const std::function<void()>& progress = {},
                                              ProjectFileClassifications* classifications = nullptr,
                                              MetadataScanStats* stats = nullptr, ProjectFiles::HashHints* hashes = nullptr) {
    const auto start = stats ? SteadyClock::now() : SteadyClock::time_point{};
    auto selection = select_worktree(options, "enumerate-source-entry", mode, {}, checkpoint, nullptr,
                                     progress, classifications, stats, hashes);
    const auto selected = stats ? SteadyClock::now() : SteadyClock::time_point{};
    std::optional<InteractiveStamps> interactive;
    if (mode == ProjectFiles::Scan::verification && options.profile.automatic_project_files &&
        selection.facts.paths.size() >= 2048 && worker_count_for_items(2) > 1)
        interactive.emplace(options.root, selection.facts.paths);
#ifdef __APPLE__
    // An ordered callback can edit a later member. Never read ahead of it.
    std::optional<apfs::ClosingStamps> closing;
    if (!interactive && !checkpoint && options.profile.automatic_project_files &&
        selection.facts.paths.size() >= apfs::ClosingStamps::minimum)
        closing.emplace(options.root, selection.facts.paths);
#endif
    std::size_t checked = 0;
    auto payload = metadata_payload(selection.documents, selection.facts.paths, selection.exclusions,
        selection.facts.candidate_file_count, selection.facts.capped_file_count,
        [&](const std::string& path, bool, bool) {
            if ((checkpoint || progress) && checked++ % 64 == 0) {
                if (checkpoint) checkpoint();
                else progress();
            }
            if (interactive) return interactive->next(path);
#ifdef __APPLE__
            if (closing) {
                if (const auto stamp = closing->next(path)) return *stamp;
            }
#endif
            return source_file_metadata(options.root / path, "verify-source-metadata");
        });
    if (options.profile.automatic_project_files && !selection.exclusions.current(options.root))
        throw_source_changed_during_verification("verify-project-exclusions");
    if (stats) {
        stats->selection_ms = std::chrono::duration<double, std::milli>(selected - start).count();
        stats->files = selection.facts.paths.size();
        stats->stamps_ms = elapsed_ms_since(selected);
    }
    return {std::move(payload), std::move(selection.facts.paths)};
}
} // namespace

WorktreeMetadataObservation observe_worktree_metadata(const RuntimeOptions& options,
                                                       const std::function<void()>& checkpoint,
                                                       MetadataScanStats* stats) {
    MetadataScanStats completed;
    auto result = observe_metadata(options, checkpoint ? ProjectFiles::Scan::full : ProjectFiles::Scan::reconciliation,
                                   checkpoint, {}, nullptr, stats ? &completed : nullptr);
    if (stats) *stats = completed;
    return result;
}

WorktreeMetadataObservation observe_interactive_worktree_metadata(
        const RuntimeOptions& options, const std::function<void()>& progress, ProjectFileClassifications* classifications,
        std::vector<std::uint64_t>* hashes) {
    return observe_metadata(options, ProjectFiles::Scan::verification, {}, progress, classifications, nullptr, hashes);
}

void hash_worktree_identity(Fnv1a64Hasher& hash, const RuntimeOptions& options, const WorktreeInventory& inventory) {
    // Preserve the compact, key-sorted JSON byte stream without constructing
    // a JSON object for every path. The sources array is the final field.
    Json header{{"profile", options.profile.id}, {"profile_config_hash", profile_config_hash(options.profile)},
                {"source_fact_candidate_files", inventory.source_fact_candidate_files},
                {"source_fact_capped_files", inventory.source_fact_capped_files}};
    if (!inventory.exclusions.revision.empty()) header["project_exclusions"] = inventory.exclusions.revision;
    auto bytes = header.dump();
    bytes.pop_back();
    hash.update(bytes);
    hash.update(R"(,"sources":[)");
    bool first = true;
    const auto append = [&](std::string_view scope, const WorktreeInventory::Selection& states) {
        for (const auto& [path, state] : states) {
            if (!first) hash.update(",");
            first = false;
            hash.update(R"({"bytes":)");
            hash.update(std::to_string(state.byte_count));
            hash.update(R"(,"content_hash":)");
            if (state.content_hash.empty()) hash.update("null");
            else hash_json_string(hash, state.content_hash);
            hash.update(R"(,"path":)");
            hash_json_string(hash, path);
            hash.update(R"(,"scope":")");
            hash.update(scope);
            hash.update(R"(","status":)");
            hash_json_string(hash, state.status);
            hash.update("}");
        }
    };
    append("document", inventory.documents);
    append("source-fact", inventory.source_facts);
    hash.update("]}");
}

std::string worktree_id(const RuntimeOptions& options, const WorktreeInventory& inventory) {
    Fnv1a64Hasher hash;
    hash_worktree_identity(hash, options, inventory);
    return hash.digest();
}

bool worktree_observation_complete(const WorktreeInventory& inventory) {
    return inventory.source_fact_capped_files == 0 &&
           std::all_of(inventory.source_facts.begin(), inventory.source_facts.end(),
                       [](const auto& entry) { return entry.second.status == "scanned"; });
}

Json compare_worktree(const RuntimeOptions& options, const Json& manifest,
                      const WorktreeInventory& inventory, int detail_limit) {
    if (json_string_value(manifest, "profile") != options.profile.id) {
        throw CliError("worktree-diff-profile-mismatch", "configuration",
                       "Generated snapshot profile does not match the active profile.", 1, false,
                       "Select the profile that owns the published index or rebuild it.");
    }

    const auto baseline_documents = recorded_sources(manifest, "sources");
    const auto baseline_source_facts = recorded_sources(manifest, "source_fact_sources");
    const int manifest_source_count =
        manifest_nonnegative_int(manifest, "source_count", "manifest");
    if (manifest_source_count != static_cast<int>(baseline_documents.size())) {
        throw_index_error("worktree-manifest-invalid",
                          "Generated manifest source_count does not match sources.", false);
    }
    const Json* source_fact_counts = find_json_field(manifest, "source_fact_counts");
    if (source_fact_counts == nullptr || !source_fact_counts->is_object()) {
        throw_index_error("worktree-manifest-invalid",
                          "Generated manifest source_fact_counts must be an object.", false);
    }
    const int baseline_candidate_files = manifest_nonnegative_int(
        *source_fact_counts, "candidate_files", "source_fact_counts");
    const int baseline_capped_files = manifest_nonnegative_int(
        *source_fact_counts, "capped_files", "source_fact_counts");

    const std::string current_profile_hash = profile_config_hash(options.profile);
    const std::string generator = json_string_value(manifest, "generator_version");
    const std::string profile_hash = json_string_value(manifest, "profile_config_hash");
    const bool generator_current = generator == kGeneratorVersion;
    const bool profile_config_current = profile_hash == current_profile_hash;
    const bool source_fact_inventory_current =
        baseline_candidate_files == inventory.source_fact_candidate_files &&
        baseline_capped_files == inventory.source_fact_capped_files;

    Json details = Json::array();
    int metadata_changes = 0;
    auto append_metadata_change = [&](const std::string& key,
                                      const Json& baseline,
                                      const Json& worktree) {
        ++metadata_changes;
        if (details.size() < static_cast<std::size_t>(detail_limit)) {
            details.push_back({
                {"category", "metadata"},
                {"change", "changed"},
                {"key", key},
                {"baseline", baseline},
                {"worktree", worktree}
            });
        }
    };
    if (options.profile.automatic_project_files) {
        const auto previous = manifest.value("project_files", Json::object()).value("exclusion_revision", "");
        if (previous != inventory.exclusions.revision)
            append_metadata_change("project_exclusions", previous, inventory.exclusions.revision);
    }
    if (!generator_current) {
        append_metadata_change("generator_version", generator, kGeneratorVersion);
    }
    if (!profile_config_current) {
        append_metadata_change("profile_config_hash", profile_hash,
                               current_profile_hash);
    }
    const Json source_limits{{"max_files", options.profile.source_fact_max_files},
                             {"max_file_bytes", options.profile.source_fact_max_file_bytes}};
    const auto* baseline_limits = find_json_field(manifest, "source_fact_limits");
    if (profile_config_current && (!baseline_limits || *baseline_limits != source_limits)) {
        append_metadata_change("source_fact_limits", baseline_limits ? *baseline_limits : Json(nullptr), source_limits);
    }
    const auto profile_location = manifest_profile_config_identity(options.profile);
    if (json_string_value(manifest, "profile_config") != profile_location) {
        append_metadata_change("profile_config", json_string_value(manifest, "profile_config"), profile_location);
    }
    if (!source_fact_inventory_current) {
        append_metadata_change(
            "source_fact_inventory",
            {{"candidate_files", baseline_candidate_files},
             {"capped_files", baseline_capped_files}},
            {{"candidate_files", inventory.source_fact_candidate_files},
             {"capped_files", inventory.source_fact_capped_files}});
    }

    ChangeCounts document_changes;
    ChangeCounts source_fact_changes;
    append_source_changes("document", baseline_documents, inventory.documents, false,
                          detail_limit, document_changes, details);
    append_source_changes("source-fact", baseline_source_facts, inventory.source_facts, true,
                          detail_limit, source_fact_changes, details);

    const int total_changes = metadata_changes + document_changes.total() +
                              source_fact_changes.total();
    const bool current = total_changes == 0;

    Json output = Json::object();
    output["current"] = current;
    output["worktree"] = {
        {"root", options.root.generic_string()},
        {"worktree_id", worktree_id(options, inventory)},
        {"profile", options.profile.id},
        {"profile_config_hash", current_profile_hash},
        {"documents", inventory.documents.size()},
        {"source_facts", inventory.source_facts.size()},
        {"source_fact_candidate_files", inventory.source_fact_candidate_files},
        {"source_fact_capped_files", inventory.source_fact_capped_files}
    };
    output["comparison"] = {
        {"policy", "profile-owned-source-content-v1"},
        {"snapshot_integrity", "verified"},
        {"git_required", false},
        {"read_only", true},
        {"semantic_change_claim", false},
        {"generator_current", generator_current},
        {"profile_config_current", profile_config_current},
        {"source_fact_inventory_current", source_fact_inventory_current}
    };
    output["summary"] = {
        {"metadata_changed", metadata_changes},
        {"documents_added", document_changes.added},
        {"documents_removed", document_changes.removed},
        {"documents_changed", document_changes.changed},
        {"source_facts_added", source_fact_changes.added},
        {"source_facts_removed", source_fact_changes.removed},
        {"source_facts_changed", source_fact_changes.changed},
        {"total_changes", total_changes}
    };
    output["detail_limit"] = detail_limit;
    output["details_returned"] = details.size();
    output["details_omitted"] = total_changes - static_cast<int>(details.size());
    output["details"] = std::move(details);
    return output;
}

}  // namespace shin::context
