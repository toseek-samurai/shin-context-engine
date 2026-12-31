#pragma once

#include "code_graph_channel.h"
#include <array>

namespace shin::ui::graph {

struct Window {
    std::vector<std::size_t> left, right;
    std::size_t count = 0, sites = 0;
};

inline Window window(const Page& page, std::string_view filter, std::size_t index, std::size_t capacity) {
    Window result;
    std::size_t left = 0, right = 0;
    for (std::size_t i = 0; i < page.neighbors.size(); ++i) {
        const auto& node = page.neighbors[i];
        if (!filter.empty() && node.path.find(filter) == std::string::npos &&
            std::none_of(node.sites.begin(), node.sites.end(), [&](const Site& site) {
                return site.caller.find(filter) != std::string::npos || site.symbol.find(filter) != std::string::npos;
            })) continue;
        auto& position = node.incoming ? left : right;
        if (position++ / capacity == index) {
            (node.incoming ? result.left : result.right).push_back(i);
            result.sites += node.sites.size();
        }
    }
    result.count = (std::max(left, right) + capacity - 1) / capacity;
    return result;
}

// UI-thread state. Back navigation stores locators, never cached previews.
// Every refocus, including Back, goes through a new snapshot-bound inspection.
struct Session {
    std::weak_ptr<Channel> channel;
    std::string root, instance, failure, preview;
    std::uint64_t publications = 0;
    std::array<char, 512> query{};
    std::array<char, 128> filter{};
    Pin pin;
    std::vector<Match> matches;
    std::vector<Focus> history;
    Focus focus;
    Page page;
    struct Region {
        std::string folder;
        std::size_t offset = 0;
        static constexpr std::size_t automatic = 24; // one beyond the largest page index
        std::size_t group = automatic;
        float zoom = 1, x = 0, y = 0;
    };
    std::optional<Map> map, adjacent;
    Region region, destination;
    std::uint64_t adjacent_revision = 0;
    std::vector<Region> parents;
    std::optional<Operation> pending;
    bool searched = false;
    std::size_t portion = 0, site = 0;
    std::optional<std::size_t> node;
    std::uint64_t revision = 0;

    void cancel() {
        if (auto loader = channel.lock()) loader->cancel();
        pending.reset();
        adjacent.reset();
        destination = {};
    }
    void clear() {
        cancel();
        *this = Session{};
    }
    void reset_page() {
        page = {};
        filter = {};
        portion = 0;
        deselect();
        ++revision;
    }
    void deselect() {
        if (pending == Operation::preview) cancel();
        node.reset();
        site = 0;
        preview.clear();
    }
    void invalidate(const std::string& reason) {
        cancel();
        reset_page();
        matches.clear();
        history.clear();
        map.reset();
        region = {};
        parents.clear();
        pin = {};
        focus = {};
        searched = false;
        failure = reason;
    }
    void submit(Request request) {
        auto loader = channel.lock();
        if (!loader) { invalidate("service-unavailable"); return; }
        pending = request.operation;
        failure.clear();
        try { loader->submit(std::move(request)); }
        catch (const std::exception&) { invalidate("service-unavailable"); }
    }
    void search() {
        if (!query[0]) return;
        invalidate({});
        Request request;
        request.pin.root = root;
        request.query = query.data();
        submit(std::move(request));
    }
    void remember_region() {
        if (parents.size() == 32) parents.erase(parents.begin());
        parents.push_back(region);
    }
    // Keep the current page visible until a single neighboring page has
    // passed the same inspection checks, with the same binding and snapshot.
    void stage_child(std::size_t group, bool reveal) {
        if (!map || group >= map->groups.size() || !map->groups[group].directory) return;
        if (reveal && group == map->portal && !map->branch.empty())
            stage({map->branch, map->branch_offset});
        else stage({map->groups[group].path, 0});
    }
    void stage(Region next) {
        if (!map || !focus.path.empty() || pin.snapshot.empty()) return;
        if ((adjacent || pending == Operation::map) && destination.folder == next.folder &&
            destination.offset == next.offset) return;
        cancel();
        destination = std::move(next);
        submit({Operation::map, pin, {}, {destination.folder, {}, {}}, 0, destination.offset});
    }
    void arrive(bool returning) {
        if (!map || !adjacent) return;
        if (returning) {
            if (parents.empty() || parents.back().folder != destination.folder ||
                parents.back().offset != destination.offset) return;
            parents.pop_back();
        } else remember_region();
        region = std::exchange(destination, Region{});
        map = std::exchange(adjacent, std::nullopt);
        ++revision;
    }
    void explore(Region next, bool remember = true) {
        if (remember && map) remember_region();
        cancel();
        reset_page();
        history.clear();
        matches.clear();
        focus = {};
        searched = false;
        region = std::move(next);
        map.reset();
        pin.root = root;
        submit({Operation::map, pin, {}, {region.folder, {}, {}}, 0, region.offset});
    }
    void open(Focus next, bool remember = true) {
        cancel();
        if (remember && !focus.path.empty()) {
            if (history.size() == 12) history.erase(history.begin());
            history.push_back(focus);
        }
        reset_page();
        focus = std::move(next);
        submit({Operation::inspect, pin, {}, focus});
    }
    void choose(std::size_t index, std::size_t position = 0) {
        if (index >= page.neighbors.size() || position >= page.neighbors[index].sites.size()) return;
        deselect();
        node = index;
        site = position;
        const auto& edge = page.neighbors[index].sites[site];
        if (edge.line > 0) submit({Operation::preview, pin, {}, {edge.source, {}, {}}, edge.line});
    }
    bool back() {
        cancel();
        if (history.empty()) {
            if (focus.path.empty()) {
                if (parents.empty()) return false;
                auto prior = std::move(parents.back());
                parents.pop_back();
                explore(std::move(prior), false);
                return true;
            }
            reset_page();
            focus = {};
            if (map) explore(region, false);
        } else {
            auto prior = std::move(history.back());
            history.pop_back();
            open(std::move(prior), false);
        }
        return true;
    }
    void receive() {
        auto loader = channel.lock();
        if (!loader || !pending) return;
        auto result = loader->take();
        if (!result) return;
        auto action = *pending;
        pending.reset();
        if (!result->failure.empty()) {
            if (action == Operation::preview && (result->failure == "source-read-range-budget" ||
                result->failure == "source-read-file-budget")) return;
            invalidate(result->failure);
        } else if (action == Operation::map) {
            if (map) {
                adjacent = std::move(result->map);
                if (destination.group == Region::automatic) destination.group = adjacent->initial_group();
                ++adjacent_revision;
            } else {
                pin = std::move(result->pin);
                map = std::move(result->map);
                if (region.group == Region::automatic) region.group = map->initial_group();
                ++revision;
            }
        } else if (action == Operation::search) {
            pin = std::move(result->pin);
            matches = std::move(result->matches);
            searched = true;
            const auto exact = std::find_if(matches.begin(), matches.end(),
                                            [&](const auto& m) { return m.path == query.data(); });
            if (exact != matches.end()) open({exact->path, {}, {}});
        } else if (action == Operation::inspect) {
            page = std::move(result->page);
            ++revision;
        } else {
            preview = std::move(result->preview);
        }
    }
};

} // namespace shin::ui::graph
