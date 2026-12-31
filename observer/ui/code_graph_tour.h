#pragma once
#include "code_graph.h"
#include <cmath>

namespace shin::ui::graph {

// A tour samples the current projection and at most one descendant. It
// never follows a file locator or fetches a source line for presentation.
struct Tour {
    struct Stop {
        bool inside;
        std::size_t group;
        bool overview;
    };
    std::vector<Stop> stops;
    std::size_t portal = 0, index = 0;
    float seconds = 0;
    bool playing = false;
    static constexpr float duration = 3.8f;
    static constexpr float transition = 1.35f;

    bool active() const { return !stops.empty(); }
    const Stop& current() const { return stops.at(index); }
    const Stop& previous() const { return stops.at((index + stops.size() - 1) % stops.size()); }

    static std::size_t hub(const Map& page, bool prefer_folder) {
        std::vector<std::size_t> degree(page.groups.size());
        for (const auto& edge : page.flows) {
            degree[edge.from] += edge.weight;
            degree[edge.to] += edge.weight;
        }
        // A busy boundary can hide a mostly disconnected folder. Give
        // internal links a logarithmic vote when choosing where to dive.
        const auto weight = [&](std::size_t i) {
            const double depth = prefer_folder ? std::log2(1. + double(page.groups[i].internal)) : 0.;
            return (1. + double(degree[i])) * (1. + depth);
        };
        std::size_t winner = 0;
        for (std::size_t i = 1; i < page.groups.size(); ++i) {
            const auto& candidate = page.groups[i];
            const auto& best = page.groups[winner];
            if ((degree[i] == 0) != (degree[winner] == 0)) {
                if (degree[i]) winner = i;
            } else if (prefer_folder && candidate.directory != best.directory) {
                if (candidate.directory) winner = i;
            } else if (weight(i) > weight(winner) ||
                (weight(i) == weight(winner) && candidate.files > best.files)) winner = i;
        }
        return winner;
    }
    void add_neighbor(const Map& page, bool inside, std::size_t center) {
        // Flows are ordered by decreasing weight. Prefer a real connection.
        for (const auto& edge : page.flows) {
            if (edge.from != center && edge.to != center) continue;
            stops.push_back({inside, edge.from == center ? edge.to : edge.from, false});
            return;
        }
    }
    void start(const Map& page) {
        *this = {};
        if (page.groups.empty()) return;
        playing = true;
        seconds = transition;
        portal = page.branch.empty() ? hub(page, true) : page.portal;
        stops.push_back({false, portal, true});
        add_neighbor(page, false, portal);
        stops.push_back({false, portal, false});
    }
    void include_child(const Map& child) {
        if (!active() || stops.back().inside || child.groups.empty()) return;
        const auto center = hub(child, false);
        stops.push_back({true, center, true});
        stops.push_back({true, center, false});
        add_neighbor(child, true, center);
    }
    void advance() {
        if (!active()) return;
        index = (index + 1) % stops.size();
        seconds = playing ? 0 : transition;
    }
    void tick(float elapsed) {
        if (!active() || !playing || !(elapsed > 0) || elapsed > .5f) return;
        seconds += elapsed;
        if (seconds >= duration) {
            seconds -= duration;
            index = (index + 1) % stops.size();
        }
    }
};
} // namespace shin::ui::graph
