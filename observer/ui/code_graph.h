#pragma once

#include "shin/observer/local_service.h"
#include "shin/observer/local_status.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <iterator>
#include <utility>
#include <string_view>
#include <vector>

namespace shin::ui::graph {
using shin::observer::Json;
using shin::observer::LocalProjectRequest;
using shin::observer::Error;
using shin::observer::digest;

// A UI page represents exactly one inspection, never a union of generations.
struct Pin {
    std::string root, project, workspace, binding, snapshot;
};
struct Focus {
    std::string path, symbol, cursor;
};
struct Site {
    std::string kind, source, target, caller, symbol;
    int line = 0;
    bool incoming = false;
    bool callback() const {
        return kind == "source-deferred-call" || kind == "source-callback" || kind == "source-jsx-prop";
    }
};
struct Neighbor {
    std::string path;
    std::vector<Site> sites;
    bool incoming = false, outgoing = false;
};
struct Page {
    std::vector<Neighbor> neighbors;
    std::vector<std::string> symbols;
    std::size_t total = 0, offset = 0, returned = 0;
    std::string next;
    bool unresolved = false;
};
struct Match { std::string path; int line; };
struct Cluster {
    std::string path;
    std::size_t files, internal;
    bool directory;
    std::size_t incoming = 0, outgoing = 0, related_offset = 0;
    std::size_t outside() const { return incoming + outgoing; }
};
struct Flow { std::size_t from, to, weight; };
struct Map {
    static constexpr std::size_t capacity = 24;
    std::vector<Cluster> groups;
    std::vector<Flow> flows;
    std::size_t files = 0, links = 0, pairs = 0, offset = 0, total = 0;
    std::size_t outside = 0, same_file = 0;
    std::size_t portal = 0, branch_offset = 0;
    std::string branch{};
    std::size_t initial_group() const {
        if (!flows.empty()) {
            // Even when the largest directory is isolated, highlight a real
            // connection on arrival. Preserve an explicit choice on Back.
            return flows.front().from;
        }
        if (!branch.empty()) return portal;
        for (std::size_t i = 0; i < groups.size(); ++i) if (groups[i].outside()) return i;
        return 0;
    }
};

// Derived exclusively from the displayed directed pairs. A folder may
// aggregate different files on the two legs of a return path.
struct MapReview {
    using Neighbors = std::bitset<Map::capacity>;
    std::array<Neighbors, Map::capacity> incoming{}, outgoing{}, reachable{};
    std::size_t most_incoming = 0;

    explicit MapReview(const Map& page) {
        for (const auto& edge : page.flows) {
            incoming.at(edge.to).set(edge.from);
            outgoing.at(edge.from).set(edge.to);
        }
        reachable = outgoing;
        for (std::size_t k = 0; k < page.groups.size(); ++k) {
            most_incoming = std::max(most_incoming, incoming[k].count());
            for (std::size_t i = 0; i < page.groups.size(); ++i)
                if (reachable[i][k]) reachable[i] |= reachable[k];
        }
    }
    MapReview() = default;
    bool in_cycle(std::size_t a, std::size_t b) const {
        return reachable[a][b] && reachable[b][a];
    }
    bool high_fan_in(std::size_t i) const {
        return most_incoming > 1 && incoming[i].count() == most_incoming;
    }
};
enum class Operation { search, inspect, preview, map };
struct Request {
    Operation operation = Operation::search;
    Pin pin;
    std::string query;
    Focus focus;
    int line = 0;
    std::size_t offset = 0;
};
struct Result {
    Pin pin;
    std::vector<Match> matches;
    Page page;
    Map map;
    std::string preview;
    std::string failure;
};

inline void require(bool valid) {
    if (!valid) throw Error("graph-response-invalid", "Invalid graph response.");
}
inline void current(bool valid) {
    if (!valid) throw Error("source-snapshot-mismatch", "Reopen the graph from the selected project.");
}
inline void check_binding(const Json& view, const Pin& pin) {
    current(view.at("snapshot_id") == pin.snapshot && view.at("project") == pin.project &&
            view.at("workspace") == pin.workspace && view.at("binding") == pin.binding);
}

inline Map decode_map(const Json& inventory, const Request& job, const Pin& pin) {
    check_binding(inventory, pin);
    require(inventory.at("live_source_verified") == true && inventory.at("path") == job.focus.path &&
            inventory.at("schema_version") == "shin.source-analysis-view.v1");
    const auto& data = inventory.at("analysis");
    require(data.at("view") == "project-map" && data.at("offset") == job.offset &&
            data.at("scope") == "indexed-static-groups" && data.at("items").is_array() &&
            data.at("items").size() <= Map::capacity && data.at("edges").is_array() && data.at("edges").size() <= 64);
    Map map;
    map.files = data.at("files").get<std::size_t>();
    map.links = data.at("links").get<std::size_t>();
    map.pairs = data.at("pairs").get<std::size_t>();
    // This explanatory counter is optional. Absence must never imply
    // that every link is local or hide an otherwise verified page.
    if (data.contains("same_file")) {
        require(data.at("same_file").is_number_unsigned());
        map.same_file = data.at("same_file").get<std::size_t>();
    }
    require(map.same_file <= map.links && map.pairs <= map.links - map.same_file);
    map.offset = job.offset;
    map.total = data.at("total").get<std::size_t>();
    require(map.offset <= map.total && data.at("items").size() <= map.total - map.offset &&
            map.total <= map.files && data.at("edges").size() <= map.pairs);
    std::size_t files = map.files, links = map.links;
    const auto prefix = job.focus.path.empty() ? std::string{} : job.focus.path + "/";
    for (const auto& row : data.at("items")) {
        const auto folder = row.at("directory").get<std::string>();
        const auto file = row.at("path").get<std::string>();
        const auto& path = folder.empty() ? file : folder;
        const auto n = row.at("files").get<std::size_t>(), internal = row.at("internal").get<std::size_t>();
        require(n && n <= files && internal <= links && path.starts_with(prefix) && path.size() > prefix.size() &&
                path.find('/', prefix.size()) == path.npos && (folder.empty() ? n == 1 : file.starts_with(folder + "/")));
        files -= n;
        links -= internal;
        map.groups.push_back({path, n, internal, !folder.empty()});
        if (row.contains("branch_offset")) {
            require(row.contains("branch") && row.at("branch_offset").is_number_unsigned());
            map.branch_offset = row.at("branch_offset").get<std::size_t>();
            require(map.branch_offset < n - 1 && map.branch_offset <= 1000000);
        }
        if (row.contains("branch")) {
            require(map.branch.empty() && !folder.empty() && internal && n >= 2 && !map.pairs && map.links > map.same_file &&
                    row.at("branch").is_number_unsigned());
            const auto cut = row.at("branch").get<std::size_t>();
            require(cut >= folder.size() && cut <= 1024 && cut < file.size() && file[cut] == '/' &&
                    cut + 1 < file.size() && file.find("//") == file.npos && file.find("/../") == file.npos &&
                    file.find("/./") == file.npos && file.find('\\') == file.npos &&
                    !file.starts_with("../") && !file.starts_with("./"));
            map.portal = map.groups.size() - 1;
            map.branch = file.substr(0, cut);
        }
        if (row.contains("outside")) {
            const auto& other = row.at("outside");
            require(other.is_array() && other.size() == 3 &&
                    std::all_of(other.begin(), other.end(), [](const Json& v) { return v.is_number_unsigned(); }));
            auto& item = map.groups.back();
            item.incoming = other.at(0).get<std::size_t>();
            item.outgoing = other.at(1).get<std::size_t>();
            item.related_offset = other.at(2).get<std::size_t>();
            require(item.incoming <= links && item.outgoing <= links - item.incoming &&
                    item.outside() && item.related_offset < map.total && item.related_offset <= 1000000 &&
                    (item.related_offset < map.offset || item.related_offset >= map.offset + data.at("items").size()));
            links -= item.outside();
            map.outside += item.outside();
        }
    }
    for (const auto& row : data.at("edges")) {
        const auto from = row.at(0).get<std::size_t>(), to = row.at(1).get<std::size_t>();
        const auto n = row.at(2).get<std::size_t>();
        require(from != to && from < map.groups.size() && to < map.groups.size() && n && n <= links);
        links -= n;
        map.flows.push_back({from, to, n});
    }
    return map;
}

inline Page inspect_page(const Json& view, const Pin& pin, const Focus& focus) {
    require(view.at("schema_version") == "shin.source-inventory-view.v1" &&
            view.at("live_source_verified") == true && view.at("path") == focus.path);
    check_binding(view, pin);
    Page page;
    const auto& counts = view.at("relation_page");
    const auto& rows = view.at("relations");
    page.total = counts.at("total").get<std::size_t>();
    page.offset = counts.at("offset").get<std::size_t>();
    page.returned = counts.at("returned").get<std::size_t>();
    require(rows.is_array() && page.offset <= page.total && page.returned == rows.size() &&
            page.returned <= page.total - page.offset && counts.value("symbol", "") == focus.symbol &&
            counts.at("remaining") == page.total - page.offset - page.returned);
    if (!counts.at("next_cursor").is_null()) page.next = counts.at("next_cursor").get<std::string>();
    require((page.offset + page.returned < page.total) == !page.next.empty() &&
            (page.next.empty() || (page.returned && page.next != focus.cursor)));
    page.unresolved = counts.contains("unresolved_in_file") && !counts.at("unresolved_in_file").empty();
    for (const auto& row : rows) {
        Site site{row.at("kind"), row.at("source_path"), row.at("target_path"),
                  row.value("source_symbol", ""), row.value("target_symbol", ""),
                  row.at("source_line").get<int>(), row.at("direction") == "incoming"};
        require(row.at("status") == "resolved" && !site.source.empty() && !site.target.empty() &&
                (site.incoming || row.at("direction") == "outgoing") &&
                (site.incoming ? site.target : site.source) == focus.path);
        const auto& other = site.incoming ? site.source : site.target;
        require(row.at("path") == other);
        auto node = std::find_if(page.neighbors.begin(), page.neighbors.end(),
                                 [&](const auto& item) { return item.path == other; });
        if (node == page.neighbors.end()) {
            page.neighbors.push_back({other, {}});
            node = std::prev(page.neighbors.end());
        }
        node->incoming |= site.incoming;
        node->outgoing |= !site.incoming;
        node->sites.push_back(std::move(site));
    }
    // A label names a symbol, never a specific overload. The service resolves
    // all observed sites for this name in the exact file.
    for (const auto& item : view.at("records")) {
        const auto name = item.value("name", "");
        if (name.empty() || name.size() > 128 || name.find_first_of(" \n\r\t") != name.npos) continue;
        if (std::find(page.symbols.begin(), page.symbols.end(), name) == page.symbols.end())
            page.symbols.push_back(name);
    }
    return page;
}

// Decode only the published view. A source line can span multiple quoted
// segments. Never open a project file from the rendering process.
inline void decode_view(std::string_view text, const Request& job, Result& result) {
    const bool search = job.operation == Operation::search;
    require(text.size() <= (search ? 8192U : 32768U) && text.starts_with("SHIN ") && text.ends_with('\n'));
    const auto tail = text.rfind("\nEND ");
    require(tail != text.npos);
    const auto receipt = Json::parse(text.substr(tail + 5));
    require(receipt.at("payload_bytes") == tail + 1 && receipt.at("sha256") == digest(std::string(text.substr(0, tail + 1))));
    text = text.substr(0, tail + 1);
    const auto take = [&] {
        const auto size = text.find('\n');
        require(size != text.npos);
        const auto line = text.substr(0, size);
        text.remove_prefix(size + 1);
        return line;
    };
    const auto header = Json::parse(take().substr(5));
    require(header.at("schema_version") == (search ? "shin.source-view.v2" : "shin.source-view.v1") &&
            header.at("source_observed") == true);
    if (search) result.pin.binding = header.at("binding").get<std::string>();
    check_binding(header, result.pin);
    require(!result.pin.binding.empty());
    std::size_t number = 0;
    bool body = false;
    while (!text.empty()) {
        const auto line = take();
        if (line.starts_with("SOURCE ")) {
            const auto prefix = "SOURCE " + std::to_string(++number) + " ";
            require(line.starts_with(prefix));
            const auto row = Json::parse(line.substr(prefix.size()));
            if (search) {
                const auto& cols = header.at("locator_columns");
                require(row.is_array() && row.size() == cols.size() && cols.at(0) == "path" && cols.at(1) == "start_line");
                auto path = row.at(0).get<std::string>();
                require(!path.empty());
                if (std::none_of(result.matches.begin(), result.matches.end(), [&](const auto& item) { return item.path == path; }))
                    result.matches.push_back({std::move(path), row.at(1).get<int>()});
            } else {
                require(number == 1 && row.at("path") == job.focus.path && row.at("state") == "complete" &&
                        row.at("start_line") == job.line && row.at("end_line") == job.line);
            }
        } else if (!search && line == "TEXT 1") {
            require(number == 1 && !body);
            body = true;
        } else if (!search && body) {
            const auto prefix = "L" + std::to_string(job.line) + "+" + std::to_string(result.preview.size()) + " ";
            require(line.starts_with(prefix));
            result.preview += Json::parse(line.substr(prefix.size())).get<std::string>();
        }
    }
    require(number == header.at("bodies"));
    if (!search) {
        require(body && receipt.at("all_native_bodies_shown") == true && receipt.at("shown") == Json::array({1}));
        while (!result.preview.empty() && (result.preview.back() == '\n' || result.preview.back() == '\r'))
            result.preview.pop_back();
    }
}

inline LocalProjectRequest service_request(const shin::observer::fs::path& home, const Request& job) {
    LocalProjectRequest request;
    request.root = job.pin.root;
    request.home = home;
    request.diagnostic = true;
    if (job.operation == Operation::search) {
        request.command = "query";
        request.query = job.query;
        request.readiness_wait_ms = 20000;
    } else if (job.operation == Operation::map) {
        require(!job.pin.snapshot.empty());
        request.command = "inspect";
        request.snapshot = job.pin.snapshot;
        request.inspect_analysis = {{"view", "project-map"}, {"folder", job.focus.path}, {"offset", job.offset}};
    } else {
        require(!job.pin.snapshot.empty() && !job.focus.path.empty());
        request.snapshot = job.pin.snapshot;
        request.path = job.focus.path;
        if (job.operation == Operation::inspect) {
            request.command = "inspect";
            request.inspect_symbol = job.focus.symbol;
            request.inspect_cursor = job.focus.cursor;
        } else {
            require(job.line > 0);
            request.command = "read";
            request.source_range = {{"start_line", job.line}, {"end_line", job.line}};
        }
    }
    return request;
}

inline void require_full_graph(const Json& reply) {
    if (reply.value("state", "") == "partial-ready" || shin::observer::partial_coverage(reply))
        throw Error("graph-partial-coverage", "The code graph requires full source coverage.");
}

inline Result decode(const Request& job, const Json& reply) {
    require_full_graph(reply);
    current(reply.at("root") == job.pin.root && reply.at("local_ready") == true &&
            reply.value("retrieval_ready", true) && reply.value("state", "") != "refreshing");
    Result result;
    result.pin = job.pin;
    if (job.operation == Operation::search) {
        result.pin.project = reply.at("project_id").get<std::string>();
        result.pin.workspace = reply.at("workspace_id").get<std::string>();
        result.pin.snapshot = reply.at("snapshot_id").get<std::string>();
        require(!result.pin.project.empty() && !result.pin.workspace.empty() && !result.pin.snapshot.empty());
    }
    const auto& pin = result.pin;
    current(reply.at("project_id") == pin.project && reply.at("workspace_id") == pin.workspace &&
            reply.at("snapshot_id") == pin.snapshot);
    if (job.operation == Operation::map) {
        const auto& inventory = reply.at("source_inventory");
        if (result.pin.binding.empty()) result.pin.binding = inventory.at("binding").get<std::string>();
        require(!result.pin.binding.empty());
        result.map = decode_map(inventory, job, result.pin);
    } else if (job.operation == Operation::inspect)
        result.page = inspect_page(reply.at("source_inventory"), pin, job.focus);
    else
        decode_view(reply.at("source_context").get_ref<const std::string&>(), job, result);
    return result;
}
} // namespace shin::ui::graph
