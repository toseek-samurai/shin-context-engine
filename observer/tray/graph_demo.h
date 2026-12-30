#pragma once

// A presentation is a pair of camera tracks over the two verified pages.
// It has no navigation history or source previews of its own.
GraphLayer tour_layer(const MapCanvas& canvas, const graph_ui::Tour::Stop& stop) {
    const auto& page = stop.inside ? *code_graph.adjacent : *code_graph.map;
    const auto& layout = stop.inside ? adjacent_layout : graph_layout;
    auto view = canvas.pose(layout, {});
    view.scale *= .94f;
    if (!stop.overview) {
        const auto& island = layout.islands.at(stop.group);
        const float span = std::min(canvas.width,canvas.height);
        const float ratio = span*.24f / std::max(1.f, island.radius*view.scale);
        view.scale *= std::clamp(ratio,1.33f,2.4f);
        view.center.x -= island.point.x*view.scale;
        view.center.y -= island.point.y*view.scale;
    }
    return {page,layout,view,stop.group};
}

void graph_demo() {
    using shin::ui::tr;
    using graph_ui::Tour;
    auto& tour = graph_window.tour;
    const auto& s = graph_window.session;
    if (!s.pending) tour.tick(monitor_motion.delta);
    const auto& current = tour.current();
    const auto& previous = tour.previous();
    const float t = monitor_motion.reduced ? 1 : graph_ease(tour.seconds / Tour::transition);
    const float pulse = monitor_motion.reduced ? -1.f : tour.seconds*.34f;
    const float header_width = ImGui::GetContentRegionAvail().x;
    const char* play = tour.playing ? tr("Pause") : tr("Continue tour");
    const char* skip = tr("Next stop");
    const char* leave = tr("Exit tour");
    const auto controls = ImGui::CalcTextSize(play).x + ImGui::CalcTextSize(skip).x + ImGui::CalcTextSize(leave).x +
        6*ImGui::GetStyle().FramePadding.x + 2*ImGui::GetStyle().ItemSpacing.x;
    ImGui::AlignTextToFramePadding();
    const auto heading_text = std::string(tr("Presentation")) + "   " + std::to_string(tour.index+1) +
        " / " + std::to_string(tour.stops.size());
    ImGui::TextColored(sand,"%s",heading_text.c_str());
    const auto room = header_width - controls - ImGui::CalcTextSize(heading_text.c_str()).x - 44;
    if (room > 110) {
        ImGui::SameLine(0,22);
        ImGui::TextColored(muted,"%s",clipped(graph_window.name,room).c_str());
    }
    ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + header_width - controls);
    action_button(play,graph_pause);
    ImGui::SameLine();
    action_button(skip,graph_skip,0,!s.pending);
    ImGui::SameLine();
    action_button(leave,graph_exit);
    if (ImGui::IsKeyPressed(ImGuiKey_Space,false) && !ImGui::GetIO().WantTextInput)
        queue_panel_action(graph_pause);
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow,false) && !s.pending) queue_panel_action(graph_skip);

    const MapCanvas canvas(std::max(206.f,ImGui::GetContentRegionAvail().y - 83));
    ImGui::Dummy({canvas.width,canvas.height});
    const auto from = tour_layer(canvas,previous);
    const auto to = tour_layer(canvas,current);
    const auto view = from.view.blend(to.view, t);
    canvas.background_grid({view.center.x-canvas.middle.x,view.center.y-canvas.middle.y},1);
    if (previous.inside == current.inside) {
        canvas.layer(to.map,to.layout,view,t < .4f ? from.group : to.group,1,1,pulse);
    } else if (current.inside) graph_between(canvas,from,to,t,pulse);
    else graph_between(canvas,to,from,1-t,pulse);
    auto* draw = ImGui::GetWindowDrawList();
    draw->PopClipRect();

    const auto& label = t < .4f ? previous : current;
    const auto& selected_layer = t < .4f ? from : to;
    const auto& node = selected_layer.map.groups.at(label.group);
    const auto& folder = label.inside ? s.destination.folder : s.region.folder;
    const auto& name = label.overview ? (folder.empty() ? graph_window.name : folder) : node.path;
    const auto color = label.overview ? sand : cluster_color(node.path);
    const auto pos = ImGui::GetCursorScreenPos();
    const float segment = (header_width + 6)/float(tour.stops.size());
    for (std::size_t i = 0; i < tour.stops.size(); ++i) {
        const float x = pos.x + segment*float(i);
        const auto extent = i < tour.index ? 1.f : i == tour.index ? tour.seconds/Tour::duration : 0.f;
        draw->AddRectFilled({x,pos.y},{x+segment-6,pos.y+3},ImGui::GetColorU32(rule),2);
        if (extent > 0) draw->AddRectFilled({x,pos.y},{x+(segment-6)*extent,pos.y+3},ImGui::GetColorU32(sand),2);
    }
    ImGui::Dummy({header_width,5});
    ImGui::PushFont(nullptr,20);
    ImGui::TextColored(color,"%s",clipped(name,header_width-4).c_str());
    ImGui::PopFont();
    if (label.overview) ImGui::TextColored(muted,tr("%zu files · %zu static links"),
                                           selected_layer.map.files,selected_layer.map.links);
    else ImGui::TextColored(muted,tr("%zu files · %zu internal links"),node.files,node.internal);
    monitor_motion.active |= tour.playing && !s.pending;
}
