#include "code_graph_session.h"
#include "code_graph_tour.h"
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace shin::ui::graph;
using namespace std::chrono_literals;
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
template<class F> void rejects(F operation) {
    try { operation(); } catch (const Error&) { return; }
    throw std::runtime_error("Unverified graph data accepted");
}

Json edge(const std::string& other, bool inbound, const std::string& kind, int line) {
    return {{"kind", kind}, {"direction", inbound ? "incoming" : "outgoing"}, {"status", "resolved"},
            {"source_path", inbound ? other : "core.ts"}, {"target_path", inbound ? "core.ts" : other},
            {"source_line", line}, {"path", other}};
}
void page_review() {
    Map page;
    page.groups.resize(Map::capacity);
    page.flows = {{0, 1, 500}, {0, 2, 1}, {1, 3, 1}, {2, 3, 1}, {3, 23, 7}, {23, 4, 6},
                  {4, 3, 1}, {5, 6, 2}, {6, 5, 2}};
    page.groups[1].incoming = 900;
    const MapReview view(page);
    check(view.in_cycle(3, 4) && view.in_cycle(23, 23) && view.in_cycle(6, 5) &&
          !view.in_cycle(1, 3) && !view.in_cycle(3, 6) && !view.in_cycle(0, 0),
          "only visible, mutually reachable groups form a cycle");
    check(view.high_fan_in(3) && !view.high_fan_in(1) && view.incoming[3].count() == 3 &&
          view.outgoing[0].count() == 2, "count groups, not sites or off-page links");
    page.flows = {{0, 1, 2}, {1, 2, 1}};
    const MapReview next(page);
    check(!next.in_cycle(23, 23) && !next.high_fan_in(1), "no stale cycles or single-link hotspots");
    page.flows.insert(page.flows.end(), {{2, 1, 3}, {0, 2, 7}});
    const MapReview ties(page);
    check(ties.high_fan_in(1) && ties.high_fan_in(2), "equally connected groups");
}
void pages() {
    const Pin pin{"root", "project", "workspace", "binding", "snapshot"};
    const Focus focus{"core.ts", {}, {}};
    Json rows = Json::array({edge("ui.ts", true, "source-call", 3), edge("ui.ts", true, "source-callback", 7),
                            edge("ui.ts", false, "source-import", 5), edge("core.ts", true, "source-call", 22)});
    for (int i = 0; i < 10; ++i)
        rows.push_back(edge("lib/child" + std::to_string(i) + ".ts", false, "source-call", 10 + i));
    Json view{{"path", focus.path}, {"schema_version", "shin.source-inventory-view.v1"},
              {"live_source_verified", true}, {"snapshot_id", pin.snapshot}, {"binding", pin.binding},
              {"workspace", pin.workspace}, {"project", pin.project}, {"relations", rows},
              {"records", Json::array({{{"name", "order"}}, {{"name", "order"}}})},
              {"relation_page", {{"total", 5000}, {"offset", 0}, {"returned", 14},
                                   {"remaining", 4986}, {"next_cursor", "next"},
                                   {"unresolved_in_file", {{"dynamic", 1}}}}}};
    const auto page = inspect_page(view, pin, focus);
    check(page.neighbors.size() == 12 && page.symbols.size() == 1 && page.unresolved &&
          page.total == 5000 && page.next == "next", "grouping or coverage drift");
    const auto& first = page.neighbors.front();
    check(first.incoming && first.outgoing && first.sites.size() == 3 &&
          first.sites[1].callback() && !first.sites[0].callback(), "site kinds or reciprocal link lost");
    const auto shown = window(page, {}, 0, 3);
    check(shown.count == 4 && shown.left.size() == 2 && shown.right.size() == 3 && shown.sites == 7,
          "wide fan-out leaked into the canvas");
    check(window(page, {}, 3, 3).sites == 1 && window(page, "child4", 0, 3).sites == 1,
          "window lost its last group or filter");
    for (const auto* key : {"project", "workspace", "binding", "snapshot_id", "path"}) {
        auto wrong = view;
        wrong[key] = "other";
        rejects([&] { inspect_page(wrong, pin, focus); });
    }
    view["relation_page"]["next_cursor"] = nullptr;
    rejects([&] { inspect_page(view, pin, focus); });
    view["relation_page"]["next_cursor"] = "next";
    view["relations"][0]["source_path"] = "another.ts";
    rejects([&] { inspect_page(view, pin, focus); });
}

void tours() {
    Tour tour;
    tour.start({});
    check(!tour.active(), "empty tour");
    Map root;
    root.groups = {{"entry.ts",1,0,false}, {"leaves",420,3,true}, {"service",18,97,true}};
    root.flows = {{0,1,40},{0,2,37}};
    tour.start(root);
    check(tour.portal == 2 && tour.stops.size() == 3 && tour.current().overview && tour.playing,
          "tour did not prefer a connected folder");
    tour.tick(60);
    check(tour.index == 0 && tour.seconds == Tour::transition, "hidden window advanced the camera");
    Map child;
    child.groups = {{"service/api",9,21,true}, {"service/tasks",9,12,true}};
    child.flows = {{1,0,7}};
    tour.include_child(child);
    tour.include_child(child);
    check(tour.stops.size() == 6 && tour.stops[1].group == 0 &&
          tour.stops[4].inside && tour.stops[5].group == 1, "lost a tour level or added a repeated stop");
    tour.playing = false;
    tour.advance();
    tour.tick(.25f);
    check(tour.index == 1 && tour.seconds == Tour::transition, "paused tour kept animating");
    tour.playing = true;
    for (int i = 0; i < 10; ++i) tour.tick(.25f);
    check(tour.index == 2, "tour did not resume");
    for (int i = 0; i < 4; ++i) tour.advance();
    check(tour.index == 0 && tour.previous().inside, "tour did not return to root");
    root.groups.resize(1);
    root.flows.clear();
    tour.start(root);
    check(tour.stops.size() == 2 && tour.portal == 0 && !tour.previous().inside,
          "single-file project invented a neighbor");
}

void branch_points() {
    const Pin pin{"root", "project", "workspace", "binding", "snapshot"};
    Request job;
    job.operation = Operation::map;
    job.pin = pin;
    Json row{{"path","pkg/core/a.cpp"},{"directory","pkg"},{"files",2u},{"internal",1u},{"branch",8u}};
    Json data{{"view","project-map"},{"scope","indexed-static-groups"},{"offset",0u},{"total",2u},
              {"files",5u},{"links",1u},{"same_file",0u},{"pairs",0u},{"edges",Json::array()},
              {"items",Json::array({Json{{"path","docs/a"},{"directory","docs"},{"files",3u},{"internal",0u}},row})}};
    Json inventory{{"path",""},{"schema_version","shin.source-analysis-view.v1"},{"live_source_verified",true},
                   {"snapshot_id",pin.snapshot},{"project",pin.project},{"workspace",pin.workspace},
                   {"binding",pin.binding},{"analysis",data}};
    auto decoded = decode_map(inventory,job,pin);
    check(decoded.branch == "pkg/core" && decoded.initial_group() == 1, "missed nested branch");
    for (const auto& rank : Json::array({-1, 1u, "0"})) {
        auto wrong = inventory;
        wrong["analysis"]["items"][1]["branch_offset"] = rank;
        rejects([&] { decode_map(wrong,job,pin); });
    }
    auto missing = inventory;
    missing["analysis"].erase("same_file");
    check(decode_map(missing,job,pin).same_file == 0, "absent local counter blocked a valid page");
    for (const auto& count : Json::array({-1, 1u, 2u, "1"})) {
        auto wrong = inventory;
        wrong["analysis"]["same_file"] = count;
        rejects([&] { decode_map(wrong,job,pin); });
    }
    Tour tour;
    tour.start(decoded);
    check(tour.portal == 1 && tour.stops.size() == 2, "tour suggested a disconnected neighbor");
    for (auto cut : {0u, 2u, 6u, 1025u}) {
        auto wrong = inventory;
        wrong["analysis"]["items"][1]["branch"] = cut;
        rejects([&] { decode_map(wrong,job,pin); });
    }
    inventory["analysis"]["items"][1]["path"] = "pkg/../a/a.cpp";
    rejects([&] { decode_map(inventory,job,pin); });
    Map connected;
    connected.groups = {{"archive",400,900,true},{"a.cpp",1,0,false},{"b.cpp",1,0,false}};
    connected.flows = {{1,2,1}};
    tour.start(connected);
    check(connected.initial_group() == 1 && tour.portal != 0, "disconnected folder hides real flows");
}

void cancellation() {
    std::promise<void> entered, release;
    auto wait = release.get_future();
    std::atomic<int> started = 0;
    std::atomic<bool> first_cancelled = false;
    Channel loader("home", [&](const LocalProjectRequest& req, const std::function<bool()>& cancelled) -> Json {
        ++started;
        if (req.query == "one") {
            entered.set_value();
            wait.wait_for(3s);
            first_cancelled = cancelled();
        }
        throw Error(req.query, "Synthetic graph fixture");
    });
    Request job;
    job.query = "one";
    loader.submit(job);
    check(entered.get_future().wait_for(3s) == std::future_status::ready, "graph worker did not start");
    job.query = "two"; loader.submit(job);
    job.query = "three"; loader.submit(job);
    release.set_value();
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < end) {
        if (auto result = loader.take()) {
            check(first_cancelled && started == 2 && result->failure == "three", "old response replaced current focus");
            return;
        }
        std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("no graph worker response");
}

void settle(Session& s) {
    const auto end = std::chrono::steady_clock::now() + 25s;
    while (s.pending && std::chrono::steady_clock::now() < end) {
        s.receive();
        if (s.pending) std::this_thread::sleep_for(2ms);
    }
    if (!s.failure.empty()) throw std::runtime_error(s.failure);
    check(!s.pending, "graph request did not settle");
}
void partial_project() {
    std::atomic<int> calls = 0;
    auto channel = std::make_shared<Channel>("home", [&](const LocalProjectRequest& request, const auto&) {
        ++calls;
        return Json{{"root", request.root.string()}, {"state", "partial-ready"}, {"local_ready", true}};
    });
    Session s;
    s.root = "fixture";
    s.channel = channel;
    s.explore({});
    try { settle(s); } catch (const std::runtime_error&) {}
    check(calls == 1 && s.failure == "graph-partial-coverage" && !s.pending && !s.map,
          "partial status started a map inspection or lost its reason");
    channel = std::make_shared<Channel>("home", [](const LocalProjectRequest& request, const auto&) -> Json {
        if (request.command == "status")
            return {{"root", request.root.string()}, {"project_id","project"}, {"workspace_id","desk"},
                    {"snapshot_id","snapshot"}, {"local_ready",true}};
        throw Error("partial-file-path-required", "Coverage changed during inspection.");
    });
    s.channel = channel;
    s.explore({});
    try { settle(s); } catch (const std::runtime_error&) {}
    check(s.failure == "graph-partial-coverage" && !s.pending && !s.map && s.pin.snapshot.empty(),
          "a transition to partial coverage was reported as an invalid response");
}

void live(const char* home, const char* root) {
    auto channel = std::make_shared<Channel>(home);
    Session s;
    s.root = root;
    s.channel = channel;
    s.explore({}); settle(s);
    check(s.map && s.map->groups.size() == 24 && s.map->total > 24 && !s.map->flows.empty(),
          "project map did not bound the first page");
    const auto generation = s.pin.snapshot;
    const auto first = std::find_if(s.map->groups.begin(), s.map->groups.end(),
        [](const auto& group) { return group.path == "aFirst.ts"; });
    check(first != s.map->groups.end() && first->incoming == 0 && first->outgoing == 2 &&
          s.map->outside == 2 && first->related_offset >= 24, "cross-page import or call lost");
    const auto origin = static_cast<std::size_t>(first - s.map->groups.begin());
    s.explore({{}, first->related_offset}); settle(s);
    check(s.map && !s.map->groups.empty() && s.map->groups.front().path == "zLast.ts" &&
          s.map->groups.front().incoming == 2 && s.map->groups.front().outgoing == 0 &&
          s.map->groups.front().related_offset == origin && s.pin.snapshot == generation,
          "opening a related group lost its reverse link or changed the snapshot");
    check(s.back(), "cross-page navigation lost its parent"); settle(s);
    s.explore({{}, 24}); settle(s);
    check(s.map && s.map->offset == 24 && s.pin.snapshot == generation, "map page changed snapshot");
    check(s.back(), "map lost previous page"); settle(s);
    check(s.map && s.map->offset == 0, "map did not return to first page");
    s.region.zoom = 2.5f;
    s.region.x = 47;
    s.stage({"folder",0}); settle(s);
    check(s.adjacent && s.adjacent->files == 2 && s.map && s.map->total > 24 &&
          s.parents.empty() && s.pin.snapshot == generation, "zoom replaced the parent or changed the snapshot");
    s.stage({"folder",0});
    check(!s.pending && s.adjacent_revision == 1, "duplicate request for a verified neighbor");
    s.arrive(false);
    check(s.map && s.map->files == 2 && s.map->total == 2 &&
          s.map->groups[0].path.starts_with("folder/"), "folder was not isolated");
    s.stage(s.parents.back()); settle(s);
    s.arrive(true);
    check(s.region.folder.empty() && s.region.zoom == 2.5f && s.region.x == 47 &&
          !s.adjacent && s.parents.empty(), "back did not restore the camera");
    s.stage({"folder",0}); settle(s);
    s.cancel();
    check(!s.adjacent && s.map && s.region.folder.empty(), "cancel lost the parent or retained a child");
    s.explore({"nested",0}); settle(s);
    check(s.map && s.map->flows.empty() && s.map->branch == "nested/engine/core" &&
          s.map->links == 2 && s.pin.snapshot == generation, "lost a deep branch in a disconnected folder");
    check(s.map->branch_offset == 24, "nested shortcut failed to locate the connected page");
    s.stage_child(s.map->portal, false); settle(s);
    check(s.adjacent && s.destination.folder == "nested/engine" && !s.destination.offset,
          "ordinary folder entry unexpectedly followed the shortcut");
    s.cancel();
    s.stage_child(s.map->portal, true); settle(s);
    check(s.destination.offset == 24 && s.adjacent && s.adjacent->offset == 24,
          "nested navigation reset the verified child offset");
    check(s.adjacent && s.adjacent->flows.size() == 1 && s.adjacent->flows.front().weight == 2 &&
          s.adjacent->branch.empty() && s.pin.snapshot == generation, "nested link did not lead to a real pair");
    s.arrive(false);
    check(s.back(), "cannot return from nested folder"); settle(s);
    check(s.region.folder == "nested" && s.back(), "lost parent after a deep jump"); settle(s);
    auto wrong = s.pin;
    wrong.binding += "other";
    s.pin = wrong;
    s.stage({"folder",0});
    try { settle(s); }
    catch (const std::runtime_error&) {}
    check(s.failure == "source-snapshot-mismatch" && !s.map && !s.adjacent && s.pin.snapshot.empty(),
          "another binding reused a graph page");
    constexpr auto name = "readLimit";
    std::copy_n(name, 9, s.query.data());
    s.search(); settle(s);
    check(s.searched && std::any_of(s.matches.begin(), s.matches.end(), [](const auto& x) {
        return x.path == "limits.js";
    }), "query did not offer the definition");
    const auto pin = s.pin;
    s.open({"limits.js", {}, {}}); settle(s);
    check(!s.page.neighbors.empty() && s.page.total >= 3, "file graph missing");
    s.open({"limits.js", "readLimit", {}}); settle(s);
    check(s.page.total == 3 && s.page.neighbors.size() == 3, "caller selection changed");
    s.choose(0); settle(s);
    check(s.preview.find("readLimit()") != s.preview.npos && s.preview.find("import") == s.preview.npos,
          "preview did not select exactly the source line");
    s.open({s.page.neighbors[0].path, {}, {}}); settle(s);
    check(!s.page.neighbors.empty() && s.page.neighbors.front().outgoing, "outgoing edge missing");
    check(s.back(), "lost navigation history"); settle(s);
    check(s.focus.symbol == "readLimit" && s.preview.empty() && s.pin.snapshot == pin.snapshot, "Back changed pin");
    auto old = s.pin;
    old.snapshot.back() = old.snapshot.back() == '0' ? '1' : '0';
    s.pin = old;
    s.open({"limits.js", {}, {}});
    try { settle(s); }
    catch (const std::runtime_error&) {}
    check(s.failure == "source-snapshot-mismatch" && !s.searched && s.page.neighbors.empty() &&
          s.history.empty() && s.preview.empty(), "stale graph retained source data");
    s.clear();
    check(s.matches.empty() && s.history.empty() && s.pin.root.empty() && s.preview.empty(), "retained graph after close");
}
}
int main(int argc, char** argv) {
    try {
        pages();
        page_review();
        tours();
        branch_points();
        cancellation();
        partial_project();
        if (argc == 3) live(argv[1], argv[2]);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
