#pragma once

GraphLayout adjacent_layout;
constexpr float graph_flight_duration = .86f;

void prepare_adjacent_layout() {
    auto& doc = graph_window;
    const auto& s = doc.session;
    if (!s.adjacent || s.adjacent_revision == doc.laid_out_neighbor) return;
    adjacent_layout.arrange(*s.adjacent);
    doc.laid_out_neighbor = s.adjacent_revision;
    if (doc.tour.active()) doc.tour.include_child(*s.adjacent);
}

struct GraphLayer {
    const graph_ui::Map& map;
    const GraphLayout& layout;
    MapTransform view;
    std::size_t group;
};

// Only the outer map is interactive while zoom previews a folder. Reuse
// both draw transforms for hit testing, including the expanded preview disk.
struct GraphPortal {
    MapTransform outer, inner;
    float radius;

    GraphPortal(const GraphLayer& parent, const GraphLayer& child, float t) {
        const auto& island = parent.layout.islands.at(parent.group);
        const auto start = parent.view.project(island.point);
        const float extent = std::max(child.layout.bounds.x, child.layout.bounds.y);
        const MapTransform nested{start,island.radius*parent.view.scale/extent};
        inner = nested.blend(child.view,t);
        radius = extent*inner.scale;
        const float scale = parent.view.scale*(1+t*1.8f);
        outer = {{inner.center.x - island.point.x*scale,inner.center.y - island.point.y*scale},scale};
    }
    bool contains(ImVec2 point) const {
        const float x = point.x-inner.center.x, y = point.y-inner.center.y;
        return x*x + y*y <= radius*radius;
    }
};

// The child map originates at its real parent node. Travel in reverse
// follows the same curve to the saved camera, even after a pan or resize.
void graph_between(const MapCanvas& canvas, const GraphLayer& parent, const GraphLayer& child,
                   float t, float pulse = -1) {
    if (t <= 0 || parent.group >= parent.layout.islands.size()) {
        canvas.layer(parent.map, parent.layout, parent.view, parent.group, 1, 1, pulse);
        return;
    }
    const GraphPortal portal(parent,child,t);
    const float fade = graph_ease(t / .78f);
    if (fade < 1) {
        canvas.layer(parent.map, parent.layout, portal.outer, parent.group, 1-fade, 1, pulse, graph_ease(t/.16f));
        auto* draw = ImGui::GetWindowDrawList();
        const auto tint = cluster_color(parent.map.groups[parent.group].path);
        const auto reveal = graph_ease(t / .15f)*(1-fade);
        draw->AddCircleFilled(portal.inner.center, portal.radius, alpha_color({.07f,.10f,.11f,1},.94f*reveal),96);
        draw->AddCircle(portal.inner.center, portal.radius, alpha_color(tint,.76f*reveal),96,1.4f);
    }
    canvas.layer(child.map,child.layout,portal.inner,child.group,graph_ease(t/.18f),1,pulse);
}

GraphCamera graph_camera_step(GraphWindow& doc) {
    const auto interpolate = [&](shin::ui::MonitorTween& value, float target) {
        const float next = value.step(target,monitor_motion.delta,monitor_motion.reduced,.17f);
        monitor_motion.active |= value.moving();
        return next;
    };
    const auto& goal = doc.camera;
    return {interpolate(doc.zoom,goal.zoom),
            {interpolate(doc.pan_x,goal.pan.x),interpolate(doc.pan_y,goal.pan.y)}};
}

void graph_zoom_detail(GraphWindow& doc, const graph_ui::Cluster& group) {
    auto& s = doc.session;
    if (!group.directory || doc.camera.zoom < 1.45f) {
        doc.dwell = 0;
        doc.detail.step(0,monitor_motion.delta,monitor_motion.reduced,.18f);
        if (doc.detail.moving()) monitor_motion.active = true;
        else if (s.adjacent || s.pending == graph_ui::Operation::map) s.cancel();
        return;
    }
    // Wait out a passing scroll gesture. Only the selected folder may
    // consume the single staged page, never one request per visible node.
    if (doc.camera.zoom >= 1.65f && !s.pending && !s.adjacent && !s.pin.snapshot.empty()) {
        doc.dwell += std::clamp(monitor_motion.delta, 0.f, .08f);
        if (doc.dwell >= .18f) s.stage({group.path, 0});
        else monitor_motion.active = true;
    }
    const float target = s.adjacent ? .22f * graph_ease((doc.camera.zoom - 1.45f)/1.30f) : 0.f;
    doc.detail.step(target, monitor_motion.delta, monitor_motion.reduced, .32f);
    monitor_motion.active |= doc.detail.moving();
}

void map_canvas(const graph_ui::Map& page, float height) {
    auto& doc = graph_window;
    auto& s = doc.session;
    auto& camera = doc.camera;
    const MapCanvas canvas(height);
    ImGui::InvisibleButton("map-canvas", {canvas.width,height},
                            ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    const auto& io = ImGui::GetIO();
    const bool hovered = !doc.traveling() && ImGui::IsItemHovered();
    const bool dragging = !doc.traveling() && ImGui::IsItemActive() &&
                          (ImGui::IsMouseDragging(0) || ImGui::IsMouseDragging(2));
    if (dragging) {
        camera.pan.x += io.MouseDelta.x;
        camera.pan.y += io.MouseDelta.y;
        doc.pan_x.snap(camera.pan.x);
        doc.pan_y.snap(camera.pan.y);
    }
    const auto shown = graph_camera_step(doc);
    const float progress = doc.arrival.step(1, monitor_motion.delta, monitor_motion.reduced, .4f);
    monitor_motion.active |= doc.arrival.moving();
    auto transform = canvas.pose(graph_layout, shown);
    transform.scale *= .9f + .1f * progress;
    std::optional<std::size_t> hot;
    if (hovered && !dragging) {
        if (s.adjacent && doc.detail.value() > 0) {
            const GraphPortal portal({page,graph_layout,transform,doc.group},
                {*s.adjacent,adjacent_layout,canvas.pose(adjacent_layout,{}),0},doc.detail.value());
            hot = portal.contains(io.MousePos) ? doc.group : canvas.hit(graph_layout,portal.outer);
        } else hot = canvas.hit(graph_layout,transform);
    }
    if (hovered && io.MouseWheel != 0) {
        if (hot && io.MouseWheel > 0) doc.select(*hot);
        camera.scale(std::pow(1.15f, io.MouseWheel), {io.MousePos.x-canvas.middle.x, io.MousePos.y-canvas.middle.y});
        doc.redraw = 3;
    }
    if (hot) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsMouseClicked(0)) doc.select(*hot);
        if (ImGui::IsMouseDoubleClicked(0)) queue_panel_action(graph_enter);
    }
    const auto target = canvas.pose(graph_layout,camera).project(graph_layout.islands[doc.group].point);
    doc.zoom_anchor = {target.x-canvas.middle.x,target.y-canvas.middle.y};
    if (!doc.traveling()) graph_zoom_detail(doc, page.groups[doc.group]);
    if (!s.map) return;
    canvas.background_grid(shown.pan,shown.zoom);
    if (s.adjacent && (doc.traveling() || doc.detail.value() > 0)) {
        const bool up = doc.flight == GraphWindow::Flight::leave;
        if (doc.traveling()) {
            doc.elapsed = monitor_motion.reduced ? graph_flight_duration :
                std::min(graph_flight_duration, doc.elapsed + std::clamp(monitor_motion.delta,0.f,.08f));
            monitor_motion.active = true;
        }
        const auto& next = s.destination;
        const GraphLayer here{page,graph_layout,transform,doc.group};
        const GraphLayer there{*s.adjacent,adjacent_layout,
            canvas.pose(adjacent_layout, {next.zoom,{next.x,next.y}}),next.group};
        const float t = graph_ease(doc.elapsed / graph_flight_duration);
        if (up) graph_between(canvas,there,here,1-t);
        else graph_between(canvas,here,there,doc.detail.value()+(1-doc.detail.value())*t);
    } else canvas.layer(page,graph_layout,transform,hot.value_or(doc.group),1,progress);
    ImGui::GetWindowDrawList()->PopClipRect();
    if (hot && doc.detail.value() == 0) ImGui::SetTooltip("%s", page.groups[*hot].path.c_str());
}

// Commit only after both layers and the old page's inspector are drawn.
// No references into the outgoing page may survive this point.
void finish_graph_flight() {
    auto& doc = graph_window;
    if (!doc.traveling() || doc.elapsed < graph_flight_duration || !doc.session.adjacent) return;
    doc.session.arrive(doc.flight == GraphWindow::Flight::leave);
    std::swap(graph_layout, adjacent_layout);
    doc.layout_revision = doc.session.revision;
    doc.restore();
    doc.stop_motion();
    doc.arrival.snap(1);
}
