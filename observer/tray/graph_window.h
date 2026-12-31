#pragma once

// The project window has its own input queue, interaction state and draw
// lists. The two native surfaces share the device and the Monitor transport.
struct GraphCamera {
    float zoom = 1;
    ImVec2 pan{};
    void scale(float factor, ImVec2 anchor = {}) {
        const auto next = std::clamp(zoom * factor, .45f, 4.f);
        pan.x = anchor.x + (pan.x - anchor.x) * next / zoom;
        pan.y = anchor.y + (pan.y - anchor.y) * next / zoom;
        zoom = next;
    }
};
struct GraphWindow {
    std::string project, name;
    graph_ui::Session session;
    bool ready = false, live = false;
    bool retried_open = false;
    std::string qualification;
    std::optional<graph_ui::Operation> resume;
    int redraw = 3;
    std::size_t group = 0;
    GraphCamera camera;
    ImVec2 zoom_anchor{};
    graph_ui::Tour tour;
    enum class Flight { none, enter, leave };
    Flight flight = Flight::none;
    float elapsed = 0, dwell = 0;
    std::uint64_t laid_out_neighbor = 0;
    shin::ui::MonitorTween zoom, pan_x, pan_y, detail;
    shin::ui::MonitorTween arrival;
    std::uint64_t layout_revision = 0;
    Clock::time_point next_check{};
    shin::ui::Language language = shin::ui::Language::en;

    bool traveling() const { return flight != Flight::none; }
    void stop_motion() {
        tour = {};
        flight = Flight::none;
        elapsed = dwell = 0;
        detail.snap(0);
        redraw = 3;
    }
    void remember() {
        auto& view = session.region;
        view.group = group;
        view.zoom = camera.zoom;
        view.x = camera.pan.x;
        view.y = camera.pan.y;
    }
    void restore() {
        const auto& view = session.region;
        group = session.map && view.group < session.map->groups.size() ? view.group : 0;
        camera = {view.zoom, {view.x, view.y}};
        zoom_anchor = {};
        zoom.snap(camera.zoom);
        pan_x.snap(camera.pan.x);
        pan_y.snap(camera.pan.y);
    }
    void select(std::size_t index) {
        if (index == group || traveling() || tour.active()) return;
        session.cancel();
        group = index;
        detail.snap(0);
        dwell = 0;
        redraw = 3;
    }
    void fly(bool returning, bool reveal = false) {
        auto& s = session;
        if (!s.map || traveling() || tour.active() || !s.focus.path.empty()) return;
        if (returning) {
            if (s.parents.empty()) return;
            s.stage(s.parents.back());
        } else {
            if (group >= s.map->groups.size() || !s.map->groups[group].directory) return;
            remember();
            s.stage_child(group, reveal);
        }
        if (!s.adjacent && !s.pending) return;
        flight = returning ? Flight::leave : Flight::enter;
        elapsed = 0;
        redraw = 3;
    }
    void start_tour() {
        if (!session.map || session.map->groups.empty() || !session.focus.path.empty() || traveling()) return;
        tour.start(*session.map);
        const auto& folder = session.map->groups[tour.portal];
        if (folder.directory) session.stage_child(tour.portal, true);
        else session.cancel();
        if (session.adjacent) tour.include_child(*session.adjacent);
        redraw = 3;
    }
    bool back() {
        redraw = 3;
        if (resume) return false;
        if (tour.active() || traveling()) {
            session.cancel();
            stop_motion();
            return true;
        }
        if (session.map && session.focus.path.empty() && !session.parents.empty() &&
            session.region.folder != session.parents.back().folder) {
            fly(true);
            return true;
        }
        return session.back();
    }
    void close() {
        session.clear();
        *this = GraphWindow{};
    }
    void open(const std::string& id, const std::string& root, const std::string& label) {
        if (live && project == id && root == session.root) { redraw = 3; return; }
        close();
        live = true;
        project = id;
        name = label;
        session.root = root;
    }
    void suspend() {
        if (resume) return;
        using graph_ui::Operation;
        auto& s = session;
        if (s.map && s.focus.path.empty()) remember();
        if (!s.focus.path.empty()) resume = Operation::inspect;
        else if (s.searched || s.pending == Operation::search) resume = Operation::search;
        else resume = Operation::map;
        ready = false;
        stop_motion();
        // A first map request can itself be warming the reader. Let that
        // single request finish, but do not consume it before reconnection.
        if (s.pending == Operation::map && !s.map) return;
        // Retain only locators, the camera and the expected identity.
        s.cancel();
        s.reset_page();
        s.matches.clear();
        s.map.reset();
    }
    void retire(const char* reason) {
        resume.reset();
        retried_open = false;
        stop_motion();
        session.invalidate(reason);
    }
    void observe(const ViewState& view) {
        auto& s = session;
        s.channel = view.graph;
        if (view.connection.updating() && view.graph) {
            if (ready && s.failure.empty()) suspend();
            return;
        }
        const auto instance = view.data.is_object() ? view.data.value("instance_id", "") : std::string{};
        const Json* project_row = nullptr;
        if (view.data.contains("telemetry") && view.data.at("telemetry").contains("project_states"))
            for (const auto& row : view.data.at("telemetry").at("project_states"))
                if (row.value("id", "") == project && row.value("root", "") == s.root) project_row = &row;
        const auto state = project_row ? shin::ui::project_presentation(*project_row, view.connection) :
                                        shin::ui::ProjectPresentation{};
        const auto publications = project_row ? project_row->value("publications", std::uint64_t{}) : 0;
        std::string snapshot;
        if (view.data.contains("qualified_projects")) {
            for (const auto& row : view.data.at("qualified_projects"))
                if (row.at("root") == s.root) snapshot = row.at("snapshot_id").get<std::string>();
        }
        const bool initial = s.instance.empty() && s.failure.empty();
        const bool replaced = !initial && (instance != s.instance || publications != s.publications ||
            (!qualification.empty() && snapshot != qualification) || (!s.pin.snapshot.empty() && snapshot != s.pin.snapshot));
        const bool qualified = project_row && view.connected() && !instance.empty() && view.graph && !snapshot.empty();
        const bool current = qualified && state.graph_available();
        const bool warming = qualified && !state.partial && state.state == shin::ui::ProjectState::pending &&
            project_row->value("query_phase", "") == "preparing";
        s.instance = instance;
        s.publications = publications;
        qualification = std::move(snapshot);
        if (!replaced && warming && (initial || ready || resume) && s.failure.empty()) {
            suspend();
            return;
        }
        if (current != ready) redraw = 3;
        ready = current;
        if (replaced || !current) {
            const auto* error = state.partial ? "graph-partial-coverage" : "source-snapshot-mismatch";
            if (replaced || resume || s.failure != error) retire(error);
        } else if (resume) {
            const auto action = *resume;
            resume.reset();
            if (s.pending) return;
            if (action == graph_ui::Operation::inspect) s.open(s.focus, false);
            else if (action == graph_ui::Operation::search) s.search();
            else s.explore(s.region, false);
        } else if (initial) {
            s.explore({});
        }
    }
    void receive() {
        if (!ready || !session.pending) return;
        const auto action = *session.pending;
        const bool opening = action == graph_ui::Operation::map && session.pin.snapshot.empty();
        session.receive();
        if (session.pending) return;
        redraw = 3;
        if (!session.pin.snapshot.empty() && session.pin.snapshot != qualification) {
            retire("source-snapshot-mismatch");
        } else if (opening && !retried_open &&
                   (session.failure == "project-updating" || session.failure == "service-timeout")) {
            // The initial status RPC can expire before a cold reader warms.
            // Require a new matching poll before a single fresh admission.
            retried_open = true;
            session.failure.clear();
            suspend();
        } else retried_open = false;
    }
    bool frame(Monitor& owner) {
        if (!live) return false;
        if (Clock::now() >= next_check) {
            observe(owner.snapshot());
            next_check = Clock::now() + std::chrono::seconds(1);
        }
        if (language != shin::ui::language()) { language = shin::ui::language(); redraw = 3; }
        receive();
        if (!redraw) return false;
        --redraw;
        return true;
    }
} graph_window;

auto& code_graph = graph_window.session;

// All native window callbacks and ImGui frame construction run on the UI thread.
struct GraphGraphics {
    ImGuiContext* context = nullptr;
    ImFont* font = nullptr;
    MonitorMotion motion;
    std::vector<UiAction> actions;
    std::optional<PanelAction> queued;
    struct Scope {
        GraphGraphics& state;
        ImGuiContext* prior = ImGui::GetCurrentContext();
        explicit Scope(GraphGraphics& owner) : state(owner) {
            ImGui::SetCurrentContext(state.context);
            swap();
        }
        void swap() {
            std::swap(state.motion, monitor_motion);
            std::swap(state.font, console_font);
            std::swap(state.actions, ui_actions);
            std::swap(state.queued, pending_panel_action);
        }
        ~Scope() { swap(); ImGui::SetCurrentContext(prior); }
    };
    void create() {
        Scope use(*this);
        configure_imgui();
        context = ImGui::GetCurrentContext();
        ImGui::GetIO().ConfigInputTextCursorBlink = false;
        ImGui::GetStyle().WindowPadding = {22, 18};
        ImGui::GetStyle().FramePadding = {12, 7};
    }
    void destroy() {
        if (context) ImGui::DestroyContext(context);
        *this = {};
    }
} graph_graphics;
