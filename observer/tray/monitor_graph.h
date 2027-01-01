#pragma once

namespace graph_ui = shin::ui::graph;

#include "graph_window.h"

std::string graph_file(const std::string& path) {
    const auto start = path.find_last_of('/');
    return start == path.npos ? path : path.substr(start + 1);
}

#include "graph_map.h"
#include "graph_flight.h"
#include "graph_demo.h"

const char* graph_kind(const graph_ui::Site& site) {
    using shin::ui::tr;
    if (site.kind == "source-call") return tr("Call");
    if (site.kind == "source-import") return tr("Import");
    if (site.kind == "source-include") return tr("Include");
    if (site.kind == "source-jsx") return tr("JSX component");
    if (site.kind == "source-implements") return tr("Implementation");
    if (site.kind == "source-deferred-call") return tr("Deferred call");
    if (site.kind == "source-jsx-prop") return tr("JSX property");
    if (site.kind == "source-callback") return tr("Callback");
    if (site.kind == "source-construct") return tr("Constructor");
    if (site.kind == "source-dependency") return tr("Dependency");
    if (site.kind == "source-handler") return tr("Handler");
    if (site.kind == "source-member") return tr("Member");
    return tr("Reference");
}

void graph_action(int code, const std::string& target) {
    auto& s = code_graph;
    if (!graph_window.live || graph_window.resume) return;
    graph_window.redraw = 3;
    auto& tour = graph_window.tour;
    if (tour.active()) {
        if (code == graph_pause) tour.playing = !tour.playing;
        else if (code == graph_skip) tour.advance();
        else if (code == graph_exit || code == graph_back) graph_window.back();
        return;
    }
    if (graph_window.traveling() && code != graph_back && code != graph_home && code != graph_results) return;
    if (code == graph_home || code == graph_results) graph_window.stop_motion();
    if (code == graph_home && graph_window.ready) {
        s.invalidate({});
        s.explore({});
    } else if (code == graph_results) {
        if (!s.focus.path.empty() && s.searched) {
            s.cancel(); s.reset_page(); s.focus = {}; s.history.clear();
        } else s.invalidate({});
    } else if (code == graph_back) {
        if (!graph_window.back() && graph_window.ready) { s.invalidate({}); s.explore({}); }
    } else if (code == graph_enter && s.map && graph_window.group < s.map->groups.size()) {
        const auto& item = s.map->groups[graph_window.group];
        if (item.directory) graph_window.fly(false);
        else {
            graph_window.remember();
            s.open({item.path, {}, {}});
        }
    } else if (code == graph_reveal && s.map && !s.map->branch.empty()) {
        graph_window.select(s.map->portal);
        graph_window.fly(false, true);
    } else if (code == graph_related && s.map && graph_window.group < s.map->groups.size()) {
        const auto& item = s.map->groups[graph_window.group];
        if (item.outside()) {
            graph_window.remember();
            s.explore({s.region.folder, item.related_offset});
        }
    } else if (code == graph_more_groups && s.map) {
        graph_window.remember();
        const auto next = s.map->offset + s.map->groups.size();
        if (next < s.map->total) s.explore({s.region.folder, next});
    } else if (code == graph_tour) graph_window.start_tour();
    else if (code == graph_fit) graph_window.camera = {};
    else if (code == graph_zoom_out) graph_window.camera.scale(.8f,graph_window.zoom_anchor);
    else if (code == graph_zoom_in) graph_window.camera.scale(1.25f,graph_window.zoom_anchor);
    else if (code == graph_find && !s.pending) s.search();
    else if (code == graph_match) {
        for (const auto& row : s.matches)
            if (row.path == target) { s.open({row.path, {}, {}}); break; }
    } else if (code == graph_more && !s.page.next.empty()) {
        s.open({s.focus.path, s.focus.symbol, s.page.next});
    } else if (code == graph_node) {
        for (std::size_t i = 0; i < s.page.neighbors.size(); ++i)
            if (s.page.neighbors[i].path == target) { s.choose(i); break; }
    } else if (code == graph_forward || code == graph_previous) {
        s.deselect();
        if (code == graph_forward) ++s.portion;
        else if (s.portion) --s.portion;
    } else if (s.node) {
        const auto index = *s.node;
        const auto& neighbor = s.page.neighbors.at(index);
        if (code == graph_focus && neighbor.path != s.focus.path)
            s.open({neighbor.path, {}, {}});
        else if (code == graph_next_site && !neighbor.sites.empty())
            s.choose(index, (s.site + 1) % neighbor.sites.size());
    }
}

void graph_link(ImVec2 from, ImVec2 to, ImVec4 color, bool dashed, bool reverse, float amount, bool chosen) {
    auto* draw = ImGui::GetWindowDrawList();
    const float dx = to.x - from.x;
    const auto at = [&](float t) {
        const float u = t * t * (3 - 2 * t);
        return ImVec2{from.x + t * dx, from.y + (to.y - from.y) * u};
    };
    const auto stroke = alpha_color(color, (chosen ? 1.0f : .68f) * amount);
    const float weight = chosen ? 2.2f : 1.5f;
    if (!dashed) draw->AddBezierCubic(from, {from.x + dx / 3, from.y}, {to.x - dx / 3, to.y}, to, stroke, weight);
    else for (int i = 0; i < 8; i += 2) draw->AddLine(at(i / 8.f), at((i + 1) / 8.f), stroke, weight);
    const auto tip = [&](ImVec2 p, float direction) {
        draw->AddTriangleFilled(p, {p.x - direction * 5, p.y - 3}, {p.x - direction * 5, p.y + 3}, stroke);
    };
    tip(to, 1);
    if (reverse) tip(from, -1);
    if (amount < 1) draw->AddCircleFilled(at(amount), 2.4f, ImGui::GetColorU32(color));
}

void graph_canvas(const graph_ui::Window& visible) {
    using shin::ui::tr;
    const auto& s = code_graph;
    static shin::ui::MonitorTween entrance;
    static std::uint64_t displayed = 0;
    if (displayed != s.revision) { displayed = s.revision; entrance.snap(0); }
    const float progress = entrance.step(1, monitor_motion.delta, monitor_motion.reduced, .24f);
    monitor_motion.active |= entrance.moving();
    const auto origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const auto count = std::max(visible.left.size(), visible.right.size());
    const float height = std::max(190.f, ImGui::GetContentRegionAvail().y - 54.f);
    const float step = std::min(96.f, (height-36.f) / std::max(1.f, float(count)));
    const float middle = origin.x + width * .5f, center = origin.y + 10 + height * .5f;
    auto* draw = ImGui::GetWindowDrawList();
    const float gap = std::clamp(width * .103f, 19.f, 144.f);
    const float box = std::min(198.f, (width - gap * 2 - 16) / 3.f);
    const auto text = [&](const std::string& label, ImVec2 point, float limit, ImVec4 color) {
        auto short_label = clipped(label, std::max(1.f, limit));
        draw->AddText({point.x - ImGui::CalcTextSize(short_label.c_str()).x * .5f, point.y},
                      ImGui::GetColorU32(color), short_label.c_str());
    };
    draw->AddRectFilled(origin, {origin.x + width, origin.y + height}, alpha_color(raised, .46f), 9);
    draw->PushClipRect(origin, {origin.x + width, origin.y + height}, true);
    for (float x = origin.x + 11; x < origin.x + width; x += 17)
        for (float y = origin.y + 30; y < origin.y + height; y += 17)
            draw->AddCircleFilled({x, y}, .85f, alpha_color(muted, .16f), 4);
    ImGui::PushFont(nullptr, 12);
    const auto column = [&](const auto& nodes, bool left) {
        const float x = middle + (left ? -1.f : 1.f) * (box + gap);
        text(left ? tr("Incoming") : tr("Outgoing"), {x, origin.y + 6}, box, muted);
        for (std::size_t r = 0; r < nodes.size(); ++r) {
            const auto i = nodes[r];
            const auto& item = s.page.neighbors.at(i);
            const bool chosen = s.node == i;
            const auto& edge = item.sites[chosen ? s.site : 0];
            const auto color = edge.callback() ? amber : left ? blue : green;
            const float y = center + (float(r) - (float(nodes.size()) - 1) * .5f) * step;
            const float port = center + (y - center) * 36.f / std::max(1.f, step * float(nodes.size()));
            const ImVec2 start{x - box * .5f, y - 21}, end{x + box * .5f, y + 21};
            ImGui::SetCursorScreenPos(start);
            ImGui::PushID(static_cast<int>(i));
            const bool pressed = ImGui::InvisibleButton("site", {box, 42}, ImGuiButtonFlags_EnableNav);
            const bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
            const auto glow = monitor_motion.hover(ImGui::GetID("spot"), hot);
            if (left) graph_link({end.x, y}, {middle - box * .5f, port}, color, edge.callback(), item.outgoing, progress, chosen || hot);
            else graph_link({middle + box * .5f, port}, {start.x, y}, color, edge.callback(), false, progress, chosen || hot);
            draw->AddRectFilled(start, end, ImGui::GetColorU32(raised), 7);
            draw->AddRectFilled(start, end, alpha_color(color, (chosen ? .13f : 0.f) + glow * .10f), 7);
            draw->AddRect(start, end, alpha_color(color, chosen || hot ? 1.f : .36f), 7, chosen || hot ? 1.6f : 1.f);
            auto title = item.path == s.focus.path ? std::string(tr("Same file")) : graph_file(item.path);
            auto label = std::string(graph_kind(edge));
            if (item.sites.size() > 1) label += " · " + std::to_string(item.sites.size());
            if (item.incoming && item.outgoing) label = tr("Both ways");
            text(title, {x, y - 15}, box - 8, ink);
            text(label, {x, y + 2}, box - 8, color);
            record_action(item.path + " · " + label, graph_node, true, item.path);
            if (hot) ImGui::SetTooltip("%s", item.path.c_str());
            if (pressed) queue_panel_action(graph_node, item.path);
            ImGui::PopID();
        }
    };
    column(visible.left, true);
    column(visible.right, false);
    const ImVec2 root{middle - box * .5f, center - 25}, end{middle + box * .5f, center + 25};
    draw->AddRectFilled({root.x - 4, root.y - 4}, {end.x + 4, end.y + 4}, alpha_color(sand, .09f), 11);
    draw->AddRectFilled(root, end, ImGui::GetColorU32(sand), 8);
    text(s.focus.symbol.empty() ? tr("Focus") : graph_file(s.focus.path), {middle, center - 17}, box - 10, background);
    ImGui::PushFont(nullptr, 14);
    text(s.focus.symbol.empty() ? graph_file(s.focus.path) : s.focus.symbol, {middle, center + 1}, box - 10, background);
    ImGui::PopFont();
    ImGui::PopFont();
    draw->PopClipRect();
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({width, height});
}

void graph_details() {
    using shin::ui::tr;
    const auto& s = code_graph;
    if (!s.node) {
        ImGui::TextColored(muted, "%s", tr("Select a file to see the source line."));
        return;
    }
    const auto& neighbor = s.page.neighbors.at(*s.node);
    const auto& edge = neighbor.sites.at(s.site);
    ImGui::PushStyleColor(ImGuiCol_Text, sand);
    ImGui::TextWrapped("%s", neighbor.path.c_str());
    ImGui::PopStyleColor();
    if (neighbor.path != s.focus.path) action_button(tr("Focus here"), graph_focus);
    if (neighbor.sites.size() > 1) {
        const auto label = std::string(tr("Next site")) + "  " + std::to_string(s.site + 1) +
            "/" + std::to_string(neighbor.sites.size());
        if (neighbor.path != s.focus.path && ImGui::GetContentRegionAvail().x > 275) ImGui::SameLine();
        action_button(label, graph_next_site);
    }
    const auto source = edge.caller.empty() ? graph_file(edge.source) : edge.caller;
    const auto target = edge.symbol.empty() ? graph_file(edge.target) : edge.symbol;
    ImGui::TextWrapped("%s · %s → %s", graph_kind(edge), source.c_str(), target.c_str());
    if (edge.callback()) {
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::TextWrapped("%s", tr("Dashed link · execution is not confirmed."));
        ImGui::PopStyleColor();
    }
    if (edge.line > 0) ImGui::TextWrapped("%s:%d", edge.source.c_str(), edge.line);
    if (s.pending) ImGui::TextColored(muted, "%s", tr("Reading source…"));
    else if (s.preview.empty()) ImGui::TextColored(muted, "%s", tr("Line preview unavailable"));
    else {
        ImGui::SetNextWindowSizeConstraints({0, 0}, {FLT_MAX, 172});
        ImGui::BeginChild("graph-source", {0, 0}, ImGuiChildFlags_FrameStyle | ImGuiChildFlags_AutoResizeY);
        ImGui::PushFont(console_font, 13);
        ImGui::PushTextWrapPos();
        ImGui::TextUnformatted(s.preview.data(), s.preview.data() + s.preview.size());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::EndChild();
    }
}

void render_graph_page() {
    using shin::ui::tr;
    auto& s = code_graph;
    ImGui::PushStyleColor(ImGuiCol_Text, sand);
    ImGui::TextWrapped("%s", s.focus.path.c_str());
    ImGui::PopStyleColor();
    if (s.pending == graph_ui::Operation::inspect) {
        ImGui::TextColored(muted, "%s", tr("Loading relationships…"));
        return;
    }
    const auto& page = s.page;
    if (!page.symbols.empty() || !s.focus.symbol.empty()) {
        ImGui::SetNextItemWidth(-1);
        std::optional<std::string> chosen;
        const auto title = s.focus.symbol.empty() ? std::string(tr("File relationships")) :
            std::string(tr("Incoming")) + " · " + s.focus.symbol;
        if (ImGui::BeginCombo("##symbols", title.c_str())) {
            if (ImGui::Selectable(tr("File relationships"), s.focus.symbol.empty())) chosen = "";
            if (!page.symbols.empty()) ImGui::TextColored(muted, "%s", tr("Incoming by symbol"));
            for (const auto& name : page.symbols)
                if (ImGui::Selectable(name.c_str(), name == s.focus.symbol)) chosen = name;
            ImGui::EndCombo();
        }
        if (chosen && *chosen != s.focus.symbol) {
            s.open({s.focus.path, *chosen, {}});
            return;
        }
    }
    const auto capacity = static_cast<std::size_t>(std::clamp((ImGui::GetContentRegionAvail().y - 160) / 58, 2.f, 8.f));
    if (page.neighbors.size() > capacity || s.filter[0]) {
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##filter", tr("Filter this page"), s.filter.data(), s.filter.size())) {
            s.deselect();
            s.portion = 0;
        }
    }
    auto visible = graph_ui::window(page, s.filter.data(), s.portion, capacity);
    if (s.portion && s.portion >= visible.count) {
        s.deselect();
        s.portion = 0;
        visible = graph_ui::window(page, s.filter.data(), 0, capacity);
    }
    ImGui::PushFont(nullptr, 13);
    ImGui::TextColored(muted, tr("Sites shown: %zu of %zu"), visible.sites, page.total);
    if (!page.next.empty() || page.offset || page.unresolved) {
        if (ImGui::GetContentRegionAvail().x > 285) ImGui::SameLine();
        ImGui::TextColored(amber, "%s", tr("Partial graph"));
    }
    ImGui::PopFont();
    if (visible.sites) graph_canvas(visible);
    else ImGui::TextWrapped("%s", page.total ? tr("No matching links on this page.") :
                            tr("No static links found in this view."));
    if (visible.count > 1) {
        action_button("‹", graph_previous, 31, s.portion > 0);
        ImGui::SameLine();
        ImGui::Text("%zu / %zu", s.portion + 1, visible.count);
        ImGui::SameLine();
        action_button("›", graph_forward, 31, s.portion + 1 < visible.count);
    }
    if (!page.next.empty()) {
        if (visible.count > 1 && ImGui::GetContentRegionAvail().x > 284) ImGui::SameLine();
        action_button(tr("Next page"), graph_more);
    }
    if (page.unresolved) ImGui::TextWrapped("%s", tr("Some links could not be resolved."));
}

void graph_search(bool ready) {
    using shin::ui::tr;
    auto& s = code_graph;
    const auto search = tr("Search");
    const float button = ImGui::CalcTextSize(search).x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(std::max(48.f, ImGui::GetContentRegionAvail().x - button - ImGui::GetStyle().ItemSpacing.x));
    const bool enter = ImGui::InputTextWithHint("##find-graph", tr("Symbol, file or question"), s.query.data(),
                                                s.query.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::IsItemEdited()) s.invalidate({});
    const bool enabled = ready && s.query[0] && !s.pending;
    ImGui::SameLine();
    primary_button(search, graph_find, enabled);
    if (enabled && enter) queue_panel_action(graph_find);
    if (s.failure == "graph-partial-coverage")
        ImGui::TextWrapped("%s", tr("The code graph requires full source coverage."));
    else if (!ready) ImGui::TextWrapped("%s", tr("A current index is required to explore links."));
    else if (s.pending) ImGui::TextColored(muted, "%s", tr("Searching…"));
    else if (!s.failure.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::TextWrapped("%s", s.failure == "source-snapshot-mismatch" ?
            tr("The snapshot changed. Search again to reopen the graph.") :
            tr("Graph unavailable. Check the project and try again."));
        ImGui::PopStyleColor();
    } else if (!s.searched) ImGui::TextWrapped("%s", tr("Find a starting file to explore its incoming and outgoing links."));
    else if (s.matches.empty()) ImGui::TextWrapped("%s", tr("No source matches. Try a symbol or a project-relative path."));
    else {
        heading(tr("Choose a starting file"));
        for (const auto& item : s.matches) {
            const auto label = item.path + ":" + std::to_string(item.line);
            const auto title = clipped(label, ImGui::GetContentRegionAvail().x - 24);
            ImGui::PushID(item.path.c_str());
            action_button(title, graph_match, 0, true, item.path);
            if (ImGui::IsItemHovered() && title != label) ImGui::SetTooltip("%s", label.c_str());
            ImGui::PopID();
        }
    }
}

void render_graph_inspector(const graph_ui::Map& page) {
    using shin::ui::tr;
    const auto index = graph_window.group;
    const auto& group = page.groups[index];
    const auto color = cluster_color(group.path);
    ImGui::TextColored(color, "%s", group.directory ? tr("Folder") : tr("File"));
    ImGui::PushFont(nullptr, 19);
    ImGui::TextWrapped("%s", group.path.c_str());
    ImGui::PopFont();
    ImGui::Text(tr("%zu files · %zu internal links"), group.files, group.internal);
    primary_button(group.directory ? tr("Explore folder") : tr("File relationships"), graph_enter);
    ImGui::Spacing();
    ImGui::Separator();
    heading(tr("Connected groups"));
    const auto& review = graph_layout.review;
    ImGui::TextWrapped(tr("Visible groups · %zu in · %zu out"),
                       review.incoming[index].count(), review.outgoing[index].count());
    if (review.high_fan_in(index))
        ImGui::TextWrapped("%s", tr("Highest incoming group count on this page."));
    if (review.in_cycle(index, index)) {
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::TextWrapped("%s", tr("Cycle between visible groups. Inspect the files to verify."));
        ImGui::PopStyleColor();
    }
    bool found = false;
    for (const auto& edge : page.flows) {
        if (index != edge.from && index != edge.to) continue;
        found = true;
        const auto peer = index == edge.from ? edge.to : edge.from;
        const auto& path = page.groups.at(peer).path;
        const auto name = std::string(index == edge.from ? "→  " : "←  ") +
            clipped(graph_file(path), ImGui::GetContentRegionAvail().x - 98) + "   " + std::to_string(edge.weight);
        ImGui::PushID(static_cast<int>(edge.from * graph_ui::Map::capacity + edge.to));
        const bool cycle = review.in_cycle(index, peer);
        if (cycle) ImGui::PushStyleColor(ImGuiCol_Text, amber);
        if (ImGui::Selectable(name.c_str())) {
            graph_window.select(peer);
        }
        if (cycle) ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", path.c_str());
        ImGui::PopID();
    }
    if (group.outside()) {
        ImGui::TextWrapped(tr("Off page · %zu incoming · %zu outgoing"), group.incoming, group.outgoing);
        action_button(tr("Show related group"), graph_related);
    } else if (!found) {
        if (!page.branch.empty() && page.portal == index)
            ImGui::TextWrapped("%s", tr("Links are inside this folder. Open it to see which groups connect."));
        else if (page.pairs > page.flows.size())
            ImGui::TextWrapped("%s", tr("Only the strongest links are shown on this page."));
        else ImGui::TextWrapped("%s", tr("No matching links on this page."));
    }
    ImGui::Spacing();
    ImGui::Separator();
    heading(tr("On this page"));
    for (std::size_t i = 0; i < page.groups.size(); ++i) {
        const auto& entry = page.groups[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Text, cluster_color(entry.path));
        const auto row = clipped(graph_file(entry.path), ImGui::GetContentRegionAvail().x - 80) + "   " + std::to_string(entry.files);
        if (ImGui::Selectable(row.c_str(), i == index)) {
            graph_window.select(i);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", entry.path.c_str());
        ImGui::PopStyleColor();
        ImGui::PopID();
    }
}

void graph_workspace() {
    using shin::ui::tr;
    auto& doc = graph_window;
    auto& s = doc.session;
    const auto size = ImGui::GetIO().DisplaySize;
    const bool map_mode = s.map && s.focus.path.empty();
    const bool back = doc.traveling() || !s.focus.path.empty() || !s.parents.empty() || (!map_mode && !s.pending);
    action_button(tr("Back"), graph_back, 0, back);
    ImGui::SameLine();
    action_button(tr("Project map"), graph_home, 0, doc.ready);
    ImGui::SameLine();
    action_button(tr("Search"), graph_results);
    const bool can_present = map_mode && !s.map->groups.empty();
    const auto show = tr("Start tour");
    const auto button = ImGui::CalcTextSize(show).x + 2*ImGui::GetStyle().FramePadding.x;
    if (size.x > 610) {
        ImGui::SameLine(0, 20);
        const float room = ImGui::GetContentRegionAvail().x - (can_present ? button+16 : 5);
        const bool inside = map_mode && !s.region.folder.empty();
        const auto breadcrumb = inside ? doc.name + "  /  " + s.region.folder : doc.name;
        const auto title = inside && ImGui::CalcTextSize(breadcrumb.c_str()).x > room ?
            clipped("… / " + graph_file(s.region.folder),room) : clipped(breadcrumb,room);
        ImGui::TextColored(sand, "%s", title.c_str());
        if (title != breadcrumb && ImGui::IsItemHovered()) ImGui::SetTooltip("%s",breadcrumb.c_str());
    }
    if (can_present) {
        ImGui::SameLine(size.x - ImGui::GetStyle().WindowPadding.x - button);
        primary_button(show,graph_tour,!doc.traveling());
    }
    ImGui::Spacing();
    ImGui::Separator();
    const auto available = ImGui::GetContentRegionAvail();
    const bool compact = available.x < 805;
    const float details = compact ? 0.f : std::clamp(available.x * .29f, 272.f, 392.f);
    const bool split = (map_mode && !s.map->groups.empty()) || (!s.focus.path.empty() && !s.page.neighbors.empty());
    const bool wide = !compact && split;
    const float canvas = wide ? available.x - details - 18.f : available.x;
    ImGui::BeginChild("graph-left", {canvas, available.y}, ImGuiChildFlags_None,
                      map_mode && wide ? ImGuiWindowFlags_NoScrollWithMouse : ImGuiWindowFlags_None);
    if (s.pending == graph_ui::Operation::map && !s.map) {
        ImGui::TextColored(muted, "%s", tr("Loading project map…"));
    } else if (map_mode) {
        const auto& map = *s.map;
        // Keep the projected area fixed when the destination has a longer
        // path or an extra page. Otherwise the camera jumps after landing.
        ImGui::AlignTextToFramePadding();
        ImGui::Text(tr("%zu files · %zu static links"), map.files, map.links);
        if (canvas > 510) ImGui::SameLine(canvas - 248);
        graph_controls();
        ImGui::PushFont(nullptr, 13);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(muted, tr("Groups: %zu–%zu of %zu · page pairs: %zu of %zu"),
                           map.total ? map.offset + 1 : 0, map.offset + map.groups.size(), map.total, map.flows.size(), map.pairs);
        if (map.outside) {
            ImGui::SameLine();
            ImGui::TextColored(sand, tr("· %zu links off page"), map.outside);
        }
        if (map.offset + map.groups.size() < map.total) {
            if (ImGui::GetItemRectMax().x + ImGui::CalcTextSize(tr("Next page")).x +
                ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x <
                ImGui::GetWindowPos().x + canvas) ImGui::SameLine();
            action_button(tr("Next page"), graph_more_groups);
        }
        ImGui::PopFont();
        if (map.groups.empty()) ImGui::TextWrapped("%s", tr("No source matches. Try a symbol or a project-relative path."));
        else {
            map_canvas(map, std::max(246.f, ImGui::GetContentRegionAvail().y - 53));
            ImGui::PushFont(nullptr, 13);
            if (map.flows.empty() && !map.branch.empty() && !doc.traveling()) {
                action_button(tr("Show nested links"), graph_reveal);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", map.branch.c_str());
                if (canvas > 490) ImGui::SameLine();
            }
            ImGui::PushStyleColor(ImGuiCol_Text, muted);
            ImGui::TextWrapped("%s", s.pending == graph_ui::Operation::map ? tr("Loading project map…") :
                map.flows.empty() && !map.branch.empty() ? tr("No links between these groups. Connections are deeper inside.") :
                map.flows.empty() && !map.links ? tr("No static links in this folder.") :
                map.links && map.links == map.same_file ? tr("All links stay within individual files. Open a file to explore them.") :
                map.flows.empty() && map.outside ? tr("Connected groups are on another page.") :
                map.flows.empty() ? tr("No links between the groups on this page.") :
                s.adjacent && !doc.traveling() ? tr("Folder preview · double-click to enter. Up to 196 dots per group.") :
                tr("Drag to pan · scroll to zoom · double-click to open. Up to 196 dots per group."));
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
    } else if (!s.focus.path.empty()) render_graph_page();
    else graph_search(doc.ready);
    if (compact && split && (!map_mode || s.map)) {
        ImGui::Separator();
        if (map_mode) render_graph_inspector(*s.map);
        else graph_details();
    }
    ImGui::EndChild();
    if (wide && (!map_mode || s.map)) {
        ImGui::SameLine(0, 18);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, header_surface);
        ImGui::BeginChild("graph-details", {details, available.y}, ImGuiChildFlags_AlwaysUseWindowPadding);
        if (map_mode) render_graph_inspector(*s.map);
        else {
            heading(tr("Selected link"));
            graph_details();
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextWrapped("%s", tr("Static links describe code, not runtime execution."));
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
}

void render_graph_window() {
    auto& doc = graph_window;
    auto& s = doc.session;
    ui_actions.clear();
    pending_panel_action.reset();
    monitor_motion.begin("graph/" + std::to_string(s.revision));
    if (doc.layout_revision != s.revision) {
        doc.layout_revision = s.revision;
        doc.stop_motion();
        doc.restore();
        doc.arrival.snap(0);
        if (s.map && s.focus.path.empty()) graph_layout.arrange(*s.map);
    }
    prepare_adjacent_layout();
    ImGui::SetNextWindowPos({0,0});
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("##ShinGraph", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushFont(nullptr, 15);
    if (doc.resume) ImGui::TextColored(muted, "%s", shin::ui::tr("Updating status"));
    else if (doc.tour.active()) graph_demo();
    else graph_workspace();
    ImGui::PopFont();
    ImGui::End();
    monitor_motion.initialized = true;
    finish_graph_flight();
    if (monitor_motion.active || ImGui::IsMouseDragging(0) || pending_panel_action) doc.redraw = 3;
    apply_panel_action();
}
