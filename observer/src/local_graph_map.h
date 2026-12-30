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
        const auto split = path.find('/', prefix.size());
        return split == path.npos ? path : path.substr(0, split + 1);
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
        if (a->files != b->files) return a->files > b->files;
        return a->key < b->key;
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
    std::size_t links = 0;
    for (const auto& link : graph.links) {
        if (link.status != "resolved" || !shin::context::source_relation_kind(link.kind) ||
            !link.path.starts_with(prefix) || !link.resolved_path.starts_with(prefix)) continue;
        const auto a = buckets.find(key_of(link.path)), b = buckets.find(key_of(link.resolved_path));
        if (a == buckets.end() || b == buckets.end()) continue;
        ++links;
        const auto from = a->second.rank, to = b->second.rank;
        if (visible(from) && visible(to)) ++matrix[from - offset][to - offset];
        else if (visible(from)) outside[from - offset].add(false, to);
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
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) { return a.weight > b.weight; });
    Json projection{{"view", "project-map"}, {"items", std::move(items)}, {"edges", Json::array()},
        {"offset", offset}, {"total", sorted.size()}, {"files", files}, {"links", links},
        {"pairs", pairs.size()}, {"scope", "indexed-static-groups"}};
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
