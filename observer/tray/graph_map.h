#pragma once

struct GraphLayout {
    struct Island { ImVec2 point; float radius; std::size_t degree = 0; };
    std::vector<Island> islands;
    graph_ui::MapReview review;
    ImVec2 bounds{};
    void arrange(const graph_ui::Map& page) {
        review = graph_ui::MapReview(page);
        islands.assign(page.groups.size(), {});
        std::vector<std::size_t> order;
        for (auto edge : page.flows) {
            islands[edge.from].degree += edge.weight;
            islands[edge.to].degree += edge.weight;
        }
        for (std::size_t i = 0; i < islands.size(); ++i) {
            order.push_back(i);
            const auto& group = page.groups[i];
            islands[i].radius = group.directory ? std::min(88.f, 21.f + 7.f * std::log2(float(group.files))) :
                std::min(24.f, 8.f + 2.f * std::log2(1.f + float(islands[i].degree)));
        }
        std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
            const auto weight = [&](auto i) { return islands[i].radius + 4.f * std::log2(1.f + float(islands[i].degree)); };
            return weight(a) > weight(b);
        });
        // A deterministic packing computed once per page. No simulation
        // ticks, accumulated velocity or quadratic work in the draw loop.
        bounds = {150, 115};
        for (auto it = order.begin(); it != order.end(); ++it) {
            auto& island = islands[*it];
            for (int k = 0; k < 4096; ++k) {
                const float theta = float(k) * 2.399963f;
                const float radius = std::sqrt(float(k)) * 15;
                const ImVec2 p{radius * std::cos(theta) * 1.28f, radius * std::sin(theta)};
                if (std::any_of(order.begin(), it, [&](auto i) {
                    const auto& other = islands[i];
                    const auto dx = std::abs(other.point.x - p.x), dy = std::abs(other.point.y - p.y);
                    const auto needed = island.radius + other.radius + 36.f;
                    return (dx < 121 && dy < needed) || dx * dx + dy * dy < needed * needed;
                })) continue;
                island.point = p;
                break;
            }
            bounds.x = std::max(bounds.x, std::abs(island.point.x) + std::max(68.f, island.radius + 14.f));
            bounds.y = std::max(bounds.y, std::abs(island.point.y) + island.radius + 34.f);
        }
    }
} graph_layout;

ImVec4 cluster_color(std::string_view name) {
    constexpr ImVec4 tones[]{sand, blue, green, {.85f,.70f,.95f,1}, {.98f,.64f,.51f,1}, {.45f,.84f,.81f,1}};
    unsigned id = 0;
    for (const auto c : name) id = id * 31 + static_cast<unsigned char>(c);
    return tones[id % std::size(tones)];
}

void graph_controls() {
    using shin::ui::tr;
    action_button("−", graph_zoom_out, 37, graph_window.camera.zoom > .45f);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Zoom out"));
    ImGui::SameLine();
    action_button("+", graph_zoom_in, 37, graph_window.camera.zoom < 4);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Zoom in"));
    ImGui::SameLine();
    action_button(tr("Fit"), graph_fit);
    ImGui::SameLine();
    ImGui::TextColored(muted, "%.0f%%", graph_window.camera.zoom * 100);
}

float graph_ease(float t) {
    t = std::clamp(t, 0.f, 1.f);
    return t*t*(3.f - 2.f*t);
}

// A single triangle fan interpolates alpha out to the edge. Drawing
// concentric translucent disks instead leaves visible bands at high zoom.
void graph_glow(ImDrawList* draw, ImVec2 center, float radius, ImVec4 color, float strength) {
    static const auto ring = [] {
        std::array<ImVec2,64> points{};
        for (std::size_t i = 0; i < points.size(); ++i) {
            const float theta = float(i) * 6.2831853f/float(points.size());
            points[i] = {std::cos(theta),std::sin(theta)};
        }
        return points;
    }();
    const int sides = radius < 18 ? 8 : 64;
    const auto uv = ImGui::GetFontTexUvWhitePixel();
    draw->PrimReserve(3*sides,sides+1);
    const auto first = draw->_VtxCurrentIdx;
    draw->PrimWriteVtx(center,uv,alpha_color(color,strength));
    const auto transparent = alpha_color(color,0);
    for (int i = 0; i < sides; ++i) {
        const auto v = ring[static_cast<std::size_t>(i*64/sides)];
        draw->PrimWriteVtx({center.x+v.x*radius,center.y+v.y*radius},uv,transparent);
        draw->PrimWriteIdx(static_cast<ImDrawIdx>(first));
        draw->PrimWriteIdx(static_cast<ImDrawIdx>(first+1+i));
        draw->PrimWriteIdx(static_cast<ImDrawIdx>(first+1+(i+1)%sides));
    }
}

// Positions are in layout space until draw time. The same transform drives
// the visible points and hit tests, including during wheel zoom.
struct MapTransform {
    ImVec2 center;
    float scale;
    ImVec2 project(ImVec2 point) const {
        return {center.x + point.x * scale, center.y + point.y * scale};
    }
    MapTransform blend(const MapTransform& to, float t) const {
        return {{center.x + (to.center.x - center.x)*t, center.y + (to.center.y - center.y)*t},
                scale + (to.scale - scale)*t};
    }
};

struct MapCanvas {
    ImVec2 origin, end, middle;
    float width, height;
    explicit MapCanvas(float h) : origin(ImGui::GetCursorScreenPos()),
        width(ImGui::GetContentRegionAvail().x), height(h) {
        end = {origin.x + width, origin.y + height};
        middle = {origin.x + width/2, origin.y + height/2};
    }
    float fit(const GraphLayout& layout) const {
        return std::min(width / (2 * layout.bounds.x), height / (2 * layout.bounds.y));
    }
    MapTransform pose(const GraphLayout& layout, const GraphCamera& camera) const {
        return {{middle.x + camera.pan.x, middle.y + camera.pan.y}, fit(layout)*camera.zoom};
    }
    void background_grid(const ImVec2& pan, float zoom_value) const {
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(origin, end, true);
        draw->AddRectFilled(origin, end, IM_COL32(19,25,26,255), 12);
        const float grid = 27 * std::clamp(zoom_value, .8f, 1.65f);
        for (float x = origin.x + std::fmod(pan.x*.25f, grid); x < end.x; x += grid)
            for (float y = origin.y + std::fmod(pan.y*.25f, grid); y < end.y; y += grid)
                draw->AddCircleFilled({x,y}, .86f, alpha_color(muted,.14f), 4);
    }
    std::optional<std::size_t> hit(const GraphLayout& layout, const MapTransform& transform) const {
        const auto mouse = ImGui::GetIO().MousePos;
        for (std::size_t i = 0; i < layout.islands.size(); ++i) {
            const auto& island = layout.islands[i];
            const auto p = transform.project(island.point);
            const auto dx = mouse.x-p.x, dy = mouse.y-p.y, r = std::max(12.f, island.radius*transform.scale);
            if (dx*dx+dy*dy <= r*r || (std::abs(dx) < 50 && dy >= r && dy <= r+20)) return i;
        }
        return {};
    }
    void layer(const graph_ui::Map& page, const GraphLayout& layout, MapTransform transform,
               std::size_t active, float opacity, float progress, float pulse = -1,
               float opening = 0) const;
};

void MapCanvas::layer(const graph_ui::Map& page, const GraphLayout& layout, MapTransform transform,
                      std::size_t active, float opacity, float progress, float pulse,
                      float opening) const {
    if (opacity <= .005f || active >= page.groups.size()) return;
    const auto& islands = layout.islands;
    const float scale = transform.scale;
    const auto project = [&](ImVec2 p) { return transform.project(p); };
    const auto selected_color = cluster_color(page.groups[active].path);
    auto* draw = ImGui::GetWindowDrawList();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, opacity * ImGui::GetStyle().Alpha);
    const bool touring = graph_window.tour.active();
    for (auto it = page.flows.rbegin(); it != page.flows.rend(); ++it) {
        const auto from = project(islands[it->from].point), to = project(islands[it->to].point);
        const bool cycle = layout.review.in_cycle(active, it->from) && layout.review.in_cycle(active, it->to);
        const bool connected = cycle || it->from == active || it->to == active;
        const auto color = cycle ? amber : connected ? selected_color : blue;
        const float strength = std::min(1.f, std::log2(1.f + float(it->weight)) / 8);
        const float dx = to.x - from.x, dy = to.y - from.y;
        const ImVec2 bend{(from.x + to.x) / 2 - dy * .20f, (from.y + to.y) / 2 + dx * .20f};
        const auto stroke = alpha_color(color, (connected ? .92f : .31f + strength * .20f) * progress);
        draw->AddBezierQuadratic(from, bend, to, stroke, (connected ? 1.9f : 1.1f) + strength * 1.8f);
        if (!connected) continue;
        const auto along = [&](float t) {
            const float u = 1-t;
            return ImVec2{from.x*u*u + 2*bend.x*t*u + to.x*t*t, from.y*u*u + 2*bend.y*t*u + to.y*t*t};
        };
        const auto point = along(.55f);
        const float inv = 1.f / std::max(1.f, std::hypot(dx,dy));
        const ImVec2 axis{dx*inv,dy*inv};
        draw->AddTriangleFilled({point.x + 5*axis.x,point.y + 5*axis.y},
            {point.x-4*axis.x+3*axis.y,point.y-4*axis.y-3*axis.x},
            {point.x-4*axis.x-3*axis.y,point.y-4*axis.y+3*axis.x},alpha_color(color,progress));
        if (pulse >= 0) {
            const auto p = along(std::fmod(pulse + float(it->to)*.17f,1.f));
            graph_glow(draw,p,11,color,.55f);
            draw->AddCircleFilled(p, 2.3f, ImGui::GetColorU32(ink));
        }
    }
    for (std::size_t i = 0; i < islands.size(); ++i) {
        const auto& group = page.groups[i];
        const auto center = project(islands[i].point);
        const auto color = cluster_color(group.path);
        const float r = std::max(5.f, islands[i].radius * scale);
        if (center.x+r+90<origin.x || center.x-r-90>end.x || center.y+r+35<origin.y || center.y-r>end.y) continue;
        const bool focus = i == active;
        if (focus) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha*(1-opening));
        graph_glow(draw,center,r*1.45f,color,focus ? .35f : .19f);
        if (focus) draw->AddCircle(center, r+3, alpha_color(color,.72f), 80, 1.4f);
        // Reveal a stable sample from the center outwards. These marks
        // encode density only. Edges always join verified groups.
        const auto dots = std::min<std::size_t>(group.files, 196);
        const float density = .22f + .78f*graph_ease((r-15.f)/84.f);
        for (std::size_t k = 1; k < dots; ++k) {
            const float z = float(k)/float(dots);
            const float alpha = graph_ease((density - std::fmod(float(k)*.381966f,1.f))/.16f);
            if (alpha <= 0) continue;
            const float a = float(k)*2.399963f + float(i) + z*1.4f;
            const float distance = std::sqrt(z)*r*(.86f + .11f*std::sin(float(k)*13.f));
            const ImVec2 p{center.x + distance*std::cos(a),center.y + distance*std::sin(a)};
            const float size = (k%9 == 0 ? 2.45f : 1.55f)*std::clamp(scale,.7f,1.45f);
            if (touring && k%9 == 0) graph_glow(draw,p,size*3.6f,color,.32f*alpha);
            draw->AddCircleFilled(p, size, alpha_color(color,(.47f+.48f*(1-z))*alpha*progress), 7);
        }
        graph_glow(draw,center,focus ? 28.f : 14.f,color,.60f);
        draw->AddCircleFilled(center, focus ? 6.f : 4.f, ImGui::GetColorU32(color));
        draw->AddCircleFilled(center, 2, ImGui::GetColorU32(ink));
        if (focus) ImGui::PopStyleVar();
    }
    std::array<ImVec4,24> labels{};
    std::size_t used = 0;
    for (std::size_t n = 0; n < page.groups.size(); ++n) {
        const auto i = n == 0 ? active : n == active ? 0 : n;
        const auto& group = page.groups[i];
        const auto& island = islands[i];
        const auto p = project(island.point);
        const float r = island.radius*scale;
        float reveal = i == active ? 1-opening : graph_ease((scale * std::max(12.f,island.radius) - 3.f)/8.f);
        if (reveal <= 0) continue;
        auto caption = clipped(graph_file(group.path), std::clamp(130.f*scale, 65.f, 198.f));
        if (group.directory && r > 90) caption += "  ·  " + std::to_string(group.files);
        const auto size = ImGui::CalcTextSize(caption.c_str());
        const float y = p.y + std::max(11.f,r) + 7;
        const ImVec4 label{p.x - size.x/2 - 5, y, p.x + size.x/2 + 5, y + size.y + 4};
        const float margin = std::min({label.x-origin.x, end.x-label.z, label.y-origin.y, end.y-label.w});
        if (margin <= 0) continue;
        reveal *= graph_ease(margin / 14.f);
        if (std::any_of(labels.begin(), labels.begin()+used, [&](const auto& b) {
            return label.x < b.z && b.x < label.z && label.y < b.w && b.y < label.w;
        })) continue;
        labels[used++] = label;
        draw->AddRectFilled({label.x,label.y}, {label.z,label.w}, alpha_color({.08f,.10f,.10f,1},.90f*reveal), 3);
        draw->AddText({label.x+5,label.y+2},alpha_color(i == active ? selected_color : ink,reveal),caption.c_str());
    }
    ImGui::PopStyleVar();
}
