#pragma once

// Deterministic native renderer fixtures. No IPC or user preferences.
void graph_render_fixture(std::string_view kind) {
    graph_window.close();
    graph_window.open("fixture", "/fixture/workspace", "Storefront");
    graph_window.ready = true;
    auto& scene = code_graph;
    scene.instance = "fixture-service";
    scene.root = "/fixture/workspace";
    scene.publications = 12;
    ++scene.revision;
    if (kind == "code-nested") {
        auto& world = scene.map.emplace();
        world.groups = {{"assets",41,0,true},{"modules",32,37,true},{"sample",9,0,true}};
        world.files = 82;
        world.links = 37;
        world.total = world.groups.size();
        world.portal = 1;
        world.branch = "modules/render/engine";
        scene.region.group = world.initial_group();
    }
    if (kind == "code-map" || kind == "code-tour") {
        auto& world = scene.map.emplace();
        for (const auto& [path, files] : std::vector<std::pair<std::string, unsigned>>{
            {"checkout", 295}, {"catalog", 207}, {"orders", 164}, {"identity", 130},
            {"payments", 84}, {"delivery", 48}, {"notifications", 42}, {"account", 32},
            {"analytics", 28}, {"ui", 23}, {"contracts", 21}, {"tools", 8}, {"tests", 4},
            {"app.ts", 1}, {"routes.ts", 1}, {"config.ts", 1}}) {
            const auto internal = files > 1 ? files * 3 : 0;
            world.groups.push_back({path, files, internal, files > 1});
            world.files += files; world.links += internal;
        }
        world.total = world.groups.size();
        world.flows = {{0,1,94},{0,2,87},{0,4,52},{0,3,21},{5,2,19},{4,2,17},{3,7,16},{6,5,14},
            {7,6,13},{2,6,12},{1,9,11},{9,0,10},{3,10,9},{11,12,8},{4,10,7},{8,6,6},
            {0,8,6},{13,0,5},{13,14,4},{9,3,4},{5,15,3},{14,2,2},{12,0,1}};
        for (const auto& edge : world.flows) world.links += edge.weight;
        world.pairs = world.flows.size();
    }
    if (kind == "code-graph") {
        scene.searched = true;
        scene.focus.path = "src/checkout.ts";
        scene.page.symbols = {"checkout", "submitOrder"};
        const auto add = [&](bool inbound, const std::string& path, const std::string& kind_name,
                             const std::string& caller, const std::string& symbol, int line) {
            auto& node = scene.page.neighbors.emplace_back();
            node.path = "src/" + path;
            node.incoming = inbound;
            node.outgoing = !inbound;
            node.sites.push_back({kind_name, inbound ? node.path : scene.focus.path,
                inbound ? scene.focus.path : node.path, caller, symbol, line, inbound});
        };
        add(true, "Cart.tsx", "source-call", "placeOrder", "checkout", 37);
        add(true, "Order.tsx", "source-call", "confirm", "submitOrder", 81);
        add(true, "Retry.ts", "source-callback", "retry", "checkout", 42);
        add(false, "pricing.ts", "source-call", "checkout", "totalFor", 24);
        add(false, "stock.ts", "source-import", "", "", 3);
        add(false, "receipt.ts", "source-call", "checkout", "sendReceipt", 30);
        scene.page.neighbors[3].sites.push_back({"source-import", "src/checkout.ts", "src/pricing.ts", "", "", 2, false});
        scene.page.returned = scene.page.total = 7;
        scene.node = 3;
        scene.preview = "const total = totalFor(cart.items, currency);";
    }
}

// Exercise the same actions on both native hosts. No transport is needed
// once the next level is already staged for this snapshot.
void graph_pause_fixture() {
    auto& scene = code_graph;
    const auto id = graph_ui::Tour::hub(*scene.map, true);
    const auto& folder = scene.map->groups[id];
    scene.pin.snapshot = "fixture-snapshot";
    scene.destination = {folder.path,0};
    auto& child = scene.adjacent.emplace();
    ++scene.adjacent_revision;
    child.files = folder.files;
    child.links = folder.internal;
    child.groups = {{folder.path + "/cart", 125, 389, true}, {folder.path + "/discounts", 73, 174, true},
        {folder.path + "/review", 64, 137, true}, {folder.path + "/rules", 33, 80, true}};
    child.flows = {{0,1,54},{2,0,28},{1,3,23}};
    child.total = child.groups.size();
    child.pairs = child.flows.size();
    graph_action(graph_tour,{});
    graph_action(graph_pause,{});
    for (int step = 0; step < 4; ++step) graph_action(graph_skip,{});
}

template<class Escape>
void graph_check_fixture(Escape escape) {
    const auto& tour = graph_window.tour;
    if (tour.playing || tour.index != 4 || !tour.current().inside || code_graph.pending ||
        !code_graph.focus.path.empty() || !code_graph.preview.empty())
        throw std::runtime_error("The presentation did not hold its selected group.");
    escape();
    if (tour.active() || !code_graph.map || code_graph.adjacent || !graph_window.live)
        throw std::runtime_error("Leaving the presentation lost the project map.");
}

void graph_check_observation() {
    ViewState view;
    view.graph = std::make_shared<graph_ui::Channel>("/fixture",
        [](const auto&, const auto&) -> Json { throw shin::observer::Error("project-updating", "Fixture"); });
    view.connection.received(Clock::now());
    const Json project{{"id","fixture"},{"root","/fixture/workspace"},{"phase","current"},
                       {"query_ready",true},{"query_phase","ready"},{"publications",12}};
    view.data = {{"instance_id","fixture-service"}, {"telemetry",{{"project_states",Json::array({project})}}},
        {"qualified_projects",Json::array({{{"root","/fixture/workspace"},{"snapshot_id","fixture-snapshot"}}})}};
    auto& row = view.data.at("telemetry").at("project_states").at(0);
    auto& doc = graph_window;
    auto& s = code_graph;
    graph_render_fixture("code-map");
    graph_pause_fixture();
    doc.observe(view);
    doc.camera.zoom = 2;
    doc.group = 3;
    s.region.offset = 24;
    s.preview = "must disappear";
    view.connection.failed("service-timeout");
    doc.observe(view);
    if (doc.ready || s.map || s.adjacent || !s.preview.empty() || doc.tour.active() || !doc.resume)
        throw std::runtime_error("Unconfirmed status left graph evidence visible.");
    view.connection.received(Clock::now());
    doc.observe(view);
    if (!doc.ready || s.pending != graph_ui::Operation::map || !s.failure.empty() ||
        s.region.offset != 24 || s.region.group != 3 || s.region.zoom != 2 || s.pin.snapshot != "fixture-snapshot")
        throw std::runtime_error("Graph did not recheck the same page and camera.");
    view.connection.failed("service-timeout");
    doc.observe(view);
    view.data["qualified_projects"][0]["snapshot_id"] = "replacement";
    view.connection.received(Clock::now());
    doc.observe(view);
    if (s.pending || doc.resume || !s.pin.snapshot.empty() || s.failure != "source-snapshot-mismatch")
        throw std::runtime_error("Graph survived a replaced snapshot.");
    doc.close();
    doc.open("fixture","/fixture/workspace","Storefront");
    row["query_ready"] = false;
    row["query_phase"] = "standby";
    doc.observe(view);
    if (!s.pending) throw std::runtime_error("Standby did not start map admission.");
    row["query_phase"] = "preparing";
    doc.observe(view);
    if (doc.ready || !s.pending) throw std::runtime_error("Reader warmup cancelled map admission.");
    row = project;
    doc.observe(view);
    if (!doc.ready || !s.pending || !s.failure.empty()) throw std::runtime_error("Reader did not resume.");
    const auto finish = [&] {
        const auto end = Clock::now() + std::chrono::seconds(3);
        while (s.pending && Clock::now() < end) {
            doc.receive();
            if (s.pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    finish();
    if (s.pending || !doc.resume || !s.failure.empty())
        throw std::runtime_error("A cold admission failure did not wait for a fresh status.");
    doc.observe(view);
    if (!s.pending) throw std::runtime_error("A confirmed reader did not retry initial admission.");
    finish();
    doc.observe(view);
    if (s.pending || doc.resume || s.failure != "project-updating")
        throw std::runtime_error("Cold graph admission retried without a bound.");
    row["source_coverage"] = {{"state","partial"},{"reason","source-observation-limited"}};
    doc.observe(view);
    const auto presentation = shin::ui::project_presentation(row, view.connection);
    if (!presentation.searchable() || presentation.graph_available() || doc.ready || s.pending ||
        s.failure != "graph-partial-coverage") throw std::runtime_error("Partial reader offered a project map.");
    doc.close();
}
