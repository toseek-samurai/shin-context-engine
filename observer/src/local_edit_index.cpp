#include "local_edit_index.h"
#include "context_internal.h"
#include "project_files.h"
#include "source_discovery.h"
#include "source_evidence.h"
#include "source_read.h"
#include "source_syntax.h"
#include "worktree_state.h"

namespace shin::observer {
namespace {
namespace core = shin::context;
constexpr std::size_t max_edit_bytes = 256 * 1024;
constexpr std::size_t max_fragment_bytes = 4096;

struct EditProof {
    std::string_view files, journal;
};

// A complete inventory supports a named file even when the observer also
// proved a small delta. Only that second proof admits a journal search.
EditProof parse_proof(std::string_view value) {
    const auto valid = [](std::string_view hash) {
        return hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos;
    };
    if (valid(value)) return {{}, value};
    if (!value.starts_with(LocalEditIndex::content_tag)) return {};
    const auto prefix = LocalEditIndex::content_tag.size();
    if (!valid(value.substr(prefix, 64))) return {};
    const auto files = value.substr(0, prefix + 64);
    value.remove_prefix(files.size());
    if (value.empty()) return {files, {}};
    if (value.front() != ':' || !valid(value.substr(1))) return {};
    return {files, value.substr(1)};
}

// The separate metadata digest binds order, path, role and identity. Bind
// the corresponding content fingerprints in that exact order. Both ends
// are private workers of the same local kit.
std::optional<std::uint64_t> fingerprint(std::string_view value) {
    if (value.size() != 24 || !value.starts_with("fnv1a64:")) return {};
    std::uint64_t number = 0;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data() + 8, end, number, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
    return number;
}

std::string content_digest(const core::ProjectFiles::HashHints& hashes) {
    return std::string(LocalEditIndex::content_tag) + digest(std::string(
        reinterpret_cast<const char*>(hashes.data()), hashes.size() * sizeof(hashes.front())));
}

[[noreturn]] void invalid_edit() {
    throw Error("source-snapshot-mismatch", "The edited file view has expired. Query the project again.");
}

Json fragment(const std::string& path, const std::string& text, const std::string& hash,
              const std::vector<std::size_t>& offsets, std::size_t begin, std::size_t end) {
    const auto line = [&](std::size_t byte) {
        return std::upper_bound(offsets.begin(), offsets.end(), byte) - offsets.begin();
    };
    const auto span = text.substr(begin, end - begin);
    return {{"path", path}, {"text", span}, {"source_content_hash", hash}, {"span_hash", core::fnv1a64(span)},
            {"start_line", line(begin)}, {"end_line", line(end - 1)}, {"state", "complete"},
            {"byte_start", begin}, {"byte_end", end}, {"range_origin", "requested-range"}};
}

Json read_edit(const LocalProjectRequest& request, const std::string& text, const std::string& hash) {
    const auto offsets = core::source_line_offsets(text);
    Json bodies = Json::array();
    const auto add = [&](const Json& range) {
        std::size_t begin = 0, end = text.size();
        if (!range.is_null())
            std::tie(begin, end) = core::resolve_source_range(core::parse_source_read_range(range), text, offsets);
        if (begin >= end || end - begin > 32768)
            throw Error("source-read-range-budget", "Select a smaller range of this edited file.");
        bodies.push_back(fragment(request.path, text, hash, offsets, begin, end));
    };
    if (request.source_range.is_array()) {
        for (const auto& item : request.source_range) {
            if (item.at("path") != request.path) invalid_edit();
            add(item.at("range"));
        }
    } else add(request.source_range);
    Json evidence{{"bodies", std::move(bodies)}, {"omissions", Json::array()}};
    if (evidence.dump().size() > 32768)
        throw Error("source-read-range-budget", "Select a smaller range of this edited file.");
    return {{"ok", true}, {"complete", true}, {"snapshot_id", request.snapshot},
            {"range", request.source_range}, {"evidence", std::move(evidence)}};
}
} // namespace

bool LocalEditIndex::valid_proof(std::string_view proof) {
    const auto parsed = parse_proof(proof);
    return !parsed.files.empty() || !parsed.journal.empty();
}

std::string LocalEditIndex::content_proof(const core::WorktreeInventory& inventory, std::string_view journal) {
    if (inventory.source_facts.empty() || !core::worktree_observation_complete(inventory)) return {};
    core::ProjectFiles::HashHints hashes;
    hashes.reserve(inventory.source_facts.size());
    for (const auto& [path, file] : inventory.source_facts) {
        const auto value = fingerprint(file.content_hash);
        if (!value || !file.has_metadata || file.path != path) return {};
        hashes.push_back(*value);
    }
    auto proof = content_digest(hashes);
    if (!journal.empty()) proof.append(":").append(journal);
    return proof;
}

void LocalEditIndex::note(const fs::path& relative, bool directory) {
    const auto path = relative.generic_string();
    const std::lock_guard lock(mutex_);
    if (uncertain_) return;
    const auto name = core::to_lower(relative.filename().generic_string());
    if (directory || name == ".gitignore" || name == ".shinignore" || path.empty() ||
        path.size() > core::kMaxProjectPathBytes) uncertain_ = true;
    else if (hints_.insert(path).second) {
        bytes_ += path.size();
        // Temporary names from atomic saves consume space too.
        uncertain_ = hints_.size() > 32 || bytes_ > 8192;
    }
    if (uncertain_) hints_.clear();
}

const std::vector<LocalEditIndex::Definition>& LocalEditIndex::definitions(
    const std::string& path, const std::string& content) {
    if (!segments_.contains(path) && segments_.size() == max_edits) segments_.clear();
    auto& segment = segments_[path];
    const auto key = digest(content);
    if (key == segment.digest) return segment.definitions;
    segment = {};
    const auto syntax = core::inspect_source_syntax(content, path);
    if (syntax.complete && !syntax.error_nodes && syntax.declarations.size() <= 256) {
        for (const auto& d : syntax.declarations) {
            if (d.name.size() <= 128 && d.start_line > 0 && d.end_line >= d.start_line)
                segment.definitions.push_back({d.name, d.start_line, d.end_line});
        }
    }
    segment.digest = key;
    return segment.definitions;
}

std::optional<LocalEditIndex::Selection> LocalEditIndex::select(const LocalProjectRequest& request,
    const Config& config, const Bindings& sources, const Observation& observed) {
    const bool reading = request.command == "read";
    if (observed.edits.empty() || observed.inventory.empty() ||
        (reading ? !token(request.snapshot) : request.command != "query")) return {};
    const auto symbol = reading ? std::string{} : core::source_definition_identifier(request.query);
    if (!reading && symbol.empty()) return {};
    const auto constraint = reading ? request.path : core::source_query_file_constraint(request.query);
    std::set<std::string> paths;
    const auto proof = parse_proof(observed.edits);
    const bool scoped = !constraint.empty() && !proof.files.empty();
    if (scoped) {
        // Only a previously scanned, explicitly named file can take this
        // route. A basename guess, new file or an unanswered global search
        // has no rights derived from the private inventory.
        if (!sources.contains(constraint)) return {};
        paths.insert(constraint);
    } else {
        if (proof.journal.empty()) return {};
        const std::lock_guard lock(mutex_);
        if (uncertain_ || hints_.empty()) return {};
        paths = hints_;
    }
    // Temporary paths never enter this list of readable files. Compare the
    // complete sorted delta against the independent publisher observation.
    Json edits = Json::array();
    std::size_t remaining = max_edit_bytes;
    std::optional<Selection> selected;
    for (const auto& path : paths) {
        auto found = sources.find(path);
        if (found == sources.end()) continue;
        if (found->second->value("status", "") != "scanned" || core::ProjectFiles::is_document(path)) return {};
        const auto full = config.root / path;
        const auto before = core::file_metadata(full);
        if (!before.byte_count || before.byte_count > remaining) return {};
        const auto text = core::read_project_text(config.root, path, remaining);
        if (text.size() != before.byte_count || core::file_metadata(full) != before) return {};
        remaining -= text.size();
        const auto hash = core::fnv1a64(text);
        if (found->second->at("content_hash") == hash) continue;
        if (!scoped) {
            edits.push_back(Json::array({path, hash}));
            if (edits.size() > max_edits) return {};
        }
        if (!constraint.empty() && path != constraint) continue;
        // The full proof binds every ordered file fingerprint. Delayed
        // notifications can advance between requests with identical inputs.
        // Journal-only tokens still require the original delivery epoch.
        const auto token_epoch = proof.files.empty() ? observed.epoch : 0;
        const auto id = "edit-v1:" + digest(Json::array({config.binding_key, observed.base, observed.inventory,
            observed.edits, token_epoch, path, digest(text)}).dump()).substr(0, 24);
        if (reading) {
            if (request.snapshot != id) invalid_edit();
            selected.emplace(Selection{path, hash, id, before, read_edit(request, text, hash)});
            continue;
        }
        for (const auto& d : definitions(path, text)) {
            if (d.name != symbol) continue;
            if (selected) return {}; // Ambiguous even within the edits.
            const auto offsets = core::source_line_offsets(text);
            const auto view = core::source_physical_view(text, offsets, d.first, d.last);
            if (view.empty() || view.size() > max_fragment_bytes || !core::mentions_identifier(view, symbol)) return {};
            const auto begin = offsets[static_cast<std::size_t>(d.first - 1)];
            auto body = fragment(path, text, hash, offsets, begin, begin + view.size());
            body.update({{"role", "selected"}, {"range_origin", "edited-declaration"}});
            Json context{{"policy", "verified-selected-spans"}, {"bodies", Json::array({std::move(body)})},
                {"collection_complete", false}, {"relations", Json::array()}, {"omissions", Json::array()}};
            selected.emplace(Selection{path, hash, id, before, {{"ok", true}, {"snapshot_id", id},
                {"collection_ms", 0.0}, {"context", std::move(context)}}});
        }
    }
    if (!selected || (!scoped && digest(edits.dump()) != proof.journal)) return {};
    selected->scoped = scoped;
    return selected;
}

void LocalEditIndex::verify(const core::RuntimeOptions& options, const Observation& observed,
                            const Selection& selected, const std::function<void()>& progress,
                            core::ProjectFileClassifications* classifications) const {
    // Even a completed flush can predate an addition in a sibling folder.
    // Re-enumerate membership, roles, ignore rules and stamps unconditionally.
    core::ProjectFiles::HashHints hashes;
    const auto live = core::observe_interactive_worktree_metadata(options, progress, classifications,
                                                                 selected.scoped ? &hashes : nullptr);
    const auto path = std::lower_bound(live.fact_paths.begin(), live.fact_paths.end(), selected.path);
    if (live.payload.empty() || digest(live.payload) != observed.inventory ||
        path == live.fact_paths.end() || *path != selected.path ||
        core::file_metadata(options.root / selected.path) != selected.metadata)
        throw Error("project-updating", "Edited source inventory changed during selection.");
    if (selected.scoped) {
        const auto value = fingerprint(selected.hash);
        if (!value || hashes.size() != live.fact_paths.size())
            throw Error("project-updating", "Edited source verification is incomplete.");
        // Never use a cached fingerprint as evidence for the returned file.
        // Its bytes were read by select() and will be re-read before delivery.
        hashes[static_cast<std::size_t>(path - live.fact_paths.begin())] = *value;
        if (content_digest(hashes) != parse_proof(observed.edits).files)
            throw Error("project-updating", "Edited source differs from the complete observation.");
    }
}

} // namespace shin::observer
