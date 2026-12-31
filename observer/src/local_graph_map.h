#pragma once
#include "shin/observer/observer.h"
#include "source_relations.h"
#include "context_internal.h"
#include <algorithm>
#include <array>
#include <map>
#include <string_view>

namespace shin::observer {

// Private Monitor projection. It has no MCP tool and cannot open a path:
// the prefix is a key in the current, qualified source inventory.
inline bool graph_map_request(const Json& analysis) {
    if (!analysis.is_object() || analysis.size() != 3 || !analysis.contains("folder") ||
        !analysis.at("folder").is_string() || !analysis.contains("offset") ||
        !analysis.at("offset").is_number_unsigned() || analysis.at("offset") > 1000000 ||
        !analysis.contains("view") || analysis.at("view") != "project-map") return false;
    const auto& folder = analysis.at("folder").get_ref<const std::string&>();
    return folder.empty() || (folder.size() <= 1024 && shin::context::profile_relative_path_valid(folder));
}

inline std::string_view map_child(std::string_view path, std::size_t prefix) {
    const auto split = path.find('/', prefix);
    return split == path.npos ? path : path.substr(0, split + 1);
}

inline bool map_precedes(std::size_t files, std::string_view key,
                         std::size_t other_files, std::string_view other_key) {
    return files != other_files ? files > other_files : key < other_key;
}

// Locate the first endpoint in the child's actual ordering. Each immediate
// subtree is contiguous in the snapshot directory. Count its rank without
// building another map, reading files or requesting speculative pages.
inline std::optional<std::size_t> branch_rank(const std::map<std::string, const Json*>& sources,
                                             std::string_view left, std::string_view right, std::size_t cut) {
    const auto prefix = left.substr(0, cut + 1);
    const auto a = map_child(left, prefix.size()), b = map_child(right, prefix.size());
    if (a == b) return {};
    const auto visit = [&](std::string_view start, auto consume) {
        auto it = sources.lower_bound(std::string(start));
        while (it != sources.end() && it->first.starts_with(start)) {
            const auto child = map_child(it->first, prefix.size());
            std::size_t count = 0;
            do {
                if (it->second->at("status") == "scanned") ++count;
                ++it;
            } while (it != sources.end() && map_child(it->first, prefix.size()) == child);
            if (count) consume(child, count);
        }
    };
    std::size_t na = 0, nb = 0;
    visit(prefix, [&](std::string_view key, std::size_t count) {
        if (key == a) na = count;
        if (key == b) nb = count;
    });
    if (!na || !nb) return {};
    const auto first = map_precedes(na, a, nb, b) ? a : b;
    std::size_t rank = 0;
    visit(prefix, [&](std::string_view key, std::size_t count) {
        if (map_precedes(count, key, std::max(na, nb), first)) ++rank;
    });
    return rank;
}

inline Json project_graph_map(const std::map<std::string, const Json*>& sources,
                              const shin::context::SourceGraph& graph,
                              const std::string& snapshot, const Json& analysis) {
    const auto folder = analysis.at("folder").get<std::string>();
    const auto prefix = folder.empty() ? folder : folder + "/";
    const auto offset = analysis.at("offset").get<std::size_t>();
    constexpr std::size_t limit = 24;
    struct Group {
        std::string_view key, anchor;
        std::size_t files = 0;
        std::uintmax_t bytes = 0;
        std::size_t rank = 0;
    };
    const auto key_of = [&](std::string_view path) {
        return map_child(path, prefix.size());
    };
    // One bucket per direct child. Paths and keys borrow immutable reader
    // strings. Only the selected page and its small adjacency matrix survive.
    std::map<std::string_view, Group> buckets;
    std::size_t files = 0;
    for (auto it = sources.lower_bound(prefix); it != sources.end() && it->first.starts_with(prefix); ++it) {
        const auto& row = *it->second;
        if (row.value("status", "") != "scanned") continue;
        auto& group = buckets[key_of(it->first)];
        const auto bytes = row.at("bytes").get<std::uintmax_t>();
        if (!group.files || bytes < group.bytes) {
            group.anchor = it->first;
            group.bytes = bytes;
        }
        ++group.files;
        ++files;
    }
    if (offset && offset >= buckets.size()) throw Error("inspect-cursor-invalid", "Graph page is outside this folder.");
    std::vector<Group*> sorted;
    sorted.reserve(buckets.size());
    for (auto& [key, group] : buckets) {
        group.key = key;
        sorted.push_back(&group);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        return map_precedes(a->files, a->key, b->files, b->key);
    });
    for (std::size_t i = 0; i < sorted.size(); ++i) sorted[i]->rank = i;
    Json items = Json::array();
    std::size_t encoded = 0;
    std::uintmax_t bytes = 0;
    for (auto i = offset; i < sorted.size() && items.size() < limit; ++i) {
        const auto& group = *sorted[i];
        // The anchor goes through the same selected-file and closing checks
        // as a normal inspection. A folder is an aggregate, never a call site.
        Json row{{"path", group.anchor}, {"files", group.files},
                 {"directory", group.key.ends_with('/') ? std::string(group.key.substr(0, group.key.size() - 1)) : ""}};
        const auto size = row.dump().size();
        if (encoded + size > 4200 || bytes + group.bytes > 16U * 1024 * 1024) break;
        items.push_back(std::move(row));
        encoded += size;
        bytes += group.bytes;
    }
    if (items.empty() && !sorted.empty()) throw Error("inspect-page-budget", "Graph page exceeds the inspection budget.");
    std::array<std::array<std::size_t, limit>, limit> matrix{};
    // Keep only counts and the first related rank outside this page. Opening
    // that rank performs a new inspection before exposing any more names.
    struct Outside {
        std::size_t incoming = 0, outgoing = 0, first = 0;
        void add(bool inbound, std::size_t rank) {
            if (!(incoming || outgoing) || rank < first) first = rank;
            if (inbound) ++incoming;
            else ++outgoing;
        }
    };
    std::array<Outside, limit> outside{};
    const auto visible = [&](std::size_t rank) { return rank >= offset && rank - offset < items.size(); };
    // On disconnected pages, suggest a real branch point rather than
    // guessing by size or issuing a chain of speculative inspections.
    // Borrow one resolved pair per visible group until we encounter a flow.
    struct Branch { const std::string* anchor = nullptr; const std::string* peer = nullptr; std::size_t cut = 0, depth = 0; };
    std::array<Branch, limit> branches{};
    bool has_flow = false;
    std::size_t links = 0, same_file = 0;
    for (const auto& link : graph.links) {
        if (link.status != "resolved" || !shin::context::source_relation_kind(link.kind) ||
            !link.path.starts_with(prefix) || !link.resolved_path.starts_with(prefix)) continue;
        const auto a = buckets.find(key_of(link.path)), b = buckets.find(key_of(link.resolved_path));
        if (a == buckets.end() || b == buckets.end()) continue;
        ++links;
        const bool local = link.path == link.resolved_path;
        if (local) ++same_file;
        const auto from = a->second.rank, to = b->second.rank;
        if (visible(from) && visible(to)) {
            ++matrix[from - offset][to - offset];
            if (from != to) has_flow = true;
            if (has_flow || local || !a->first.ends_with('/')) continue;
            auto& branch = branches[from - offset];
            if (branch.anchor && branch.depth == 0) continue;
            const auto root = a->first.size();
            std::size_t cut = root - 1, depth = 0;
            const auto end = std::min(link.path.size(), link.resolved_path.size());
            for (auto i = root; i < end && link.path[i] == link.resolved_path[i]; ++i) {
                if (link.path[i] == '/') { cut = i; ++depth; }
            }
            if (cut <= 1024 && (!branch.anchor || depth < branch.depth))
                branch = {&link.path, &link.resolved_path, cut, depth};
        } else if (visible(from)) outside[from - offset].add(false, to);
        else if (visible(to)) outside[to - offset].add(true, from);
    }
    struct Edge { std::size_t source, target, weight; };
    std::vector<Edge> pairs;
    for (std::size_t i = 0; i < items.size(); ++i) {
        items[i]["internal"] = matrix[i][i];
        const auto& other = outside[i];
        if (other.incoming || other.outgoing)
            items[i]["outside"] = Json::array({other.incoming, other.outgoing, other.first});
        for (std::size_t j = 0; j < items.size(); ++j)
            if (i != j && matrix[i][j]) pairs.push_back({i, j, matrix[i][j]});
    }
    // The hint is a byte offset at a slash in the same verified anchor.
    // It never exposes an extra path or increases the read/page budgets.
    if (!has_flow) {
        std::size_t best = 0, selected = 0;
        Json replacement;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto& branch = branches[i];
            if (!branch.anchor || matrix[i][i] <= best) continue;
            const auto& group = *sorted[offset + i];
            const auto source = sources.find(*branch.anchor);
            if (source == sources.end() || source->second->value("status", "") != "scanned" ||
                source->second->at("bytes").get<std::uintmax_t>() > 16U * 1024 * 1024 - (bytes - group.bytes)) continue;
            const auto folder_path = std::string_view(*branch.anchor).substr(0, branch.cut);
            if (!shin::context::profile_relative_path_valid(std::string(folder_path))) continue;
            auto row = items[i];
            row["path"] = *branch.anchor;
            row["branch"] = branch.cut;
            const auto rank = branch_rank(sources, *branch.anchor, *branch.peer, branch.cut);
            if (!rank || *rank > 1000000) continue;
            if (*rank) row["branch_offset"] = *rank;
            if (encoded + row.dump().size() > 4200 + items[i].dump().size()) continue;
            best = matrix[i][i];
            selected = i;
            replacement = std::move(row);
        }
        if (best) items[selected] = std::move(replacement);
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) { return a.weight > b.weight; });
    Json projection{{"view", "project-map"}, {"items", std::move(items)}, {"edges", Json::array()},
        {"offset", offset}, {"total", sorted.size()}, {"files", files}, {"links", links},
        {"pairs", pairs.size()}, {"same_file", same_file}, {"scope", "indexed-static-groups"}};
    // Match the indented projection used by source_view and reserve space
    // for its envelope. Do not let dense pages displace group metadata.
    auto& edges = projection["edges"];
    auto used = projection.dump(0).size() + Json(folder).dump().size() + 768;
    for (const auto& e : pairs) {
        if (edges.size() == 64) break;
        auto edge = Json::array({e.source, e.target, e.weight});
        used += edge.dump(0).size() + 2;
        if (used > 8192) break;
        edges.push_back(std::move(edge));
    }
    return {{"ok", true}, {"snapshot_id", snapshot}, {"path", folder}, {"analysis", std::move(projection)}};
}
} // namespace shin::observer
