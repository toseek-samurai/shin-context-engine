#pragma once

void history_chart(const shin::ui::RetainedCharts& history, shin::ui::HistoryMetric metric, bool connected, float height,
                   bool sparkline = false) {
    const auto origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float label_width = sparkline ? 2.0f : 37.0f, plot_width = std::max(1.0f, width - label_width - 6);
    const float bottom = height - (sparkline ? 3 : 21), amplitude = std::max(1.0f, bottom - (sparkline ? 3 : 7));
    const bool memory = metric == shin::ui::HistoryMetric::memory;
    const bool search = metric == shin::ui::HistoryMetric::search_time;
    const auto tint = !connected ? muted : memory ? sand : search ? blue : green;
    auto* draw = ImGui::GetWindowDrawList();
    const double now = history.end, start = history.begin, interval = history.interval;
    const bool minutes = interval == 60000;
    const auto index = static_cast<std::size_t>(metric);
    const auto& points = history.series[index];
    const auto peak = history.peaks[index];
    double maximum = peak.value_or(0), minimum = maximum;
    if (memory) for (const auto& point : points) if (point.value) minimum = std::min(minimum, *point.value);
    const double step = memory || search ? 25 : maximum > 10 ? 10 : 1;
    minimum = memory && peak ? std::floor(minimum / step) * step : 0;
    maximum = std::max(minimum + step, std::ceil(maximum / step) * step);
    const auto to_y = [&](double value) { return origin.y + bottom - static_cast<float>((value - minimum) / (maximum - minimum)) * amplitude; };
    for (int i = 0; !sparkline && i < (memory ? 3 : 2); ++i) {
        const double value = memory ? maximum - (maximum - minimum) * i / 2 : (i == 0 ? maximum : minimum);
        const float y = to_y(value);
        draw->AddLineH(origin.x + label_width, origin.x + width, y, ImGui::GetColorU32(rule));
        if (peak) {
            const auto label = number(value, "");
            draw->AddText({origin.x, y - 6}, ImGui::GetColorU32(muted), label.c_str());
        }
    }
    ImVec2 previous{};
    for (const auto& observation : points) {
        if (!observation.value || now <= start) continue;
        const auto x = std::clamp(static_cast<float>((observation.at - start) / (now - start)), 0.0f, 1.0f) * plot_width;
        const auto color = ImGui::GetColorU32(tint);
        const ImVec2 point{origin.x + label_width + x, to_y(*observation.value)};
        if (observation.connect) {
            draw->AddQuadFilled(previous, point, {point.x, origin.y + bottom}, {previous.x, origin.y + bottom}, alpha_color(tint, .11f));
            draw->AddLine(previous, point, color, 1.8f);
        } else draw->AddCircleFilled(point, 2.0f, color);
        if (memory && observation.value == peak) draw->AddCircleFilled(point, 3.0f, color);
        previous = point;
    }
    // Only mark a measured endpoint. A gap at the end is still a gap.
    if (connected && now > start && !points.empty() && points.back().value) {
        draw->AddCircleFilled(previous, 5.5f, alpha_color(tint, .18f));
        draw->AddCircleFilled(previous, 2.7f, ImGui::GetColorU32(tint));
    }
    if (!sparkline && peak) {
        const auto from = minutes ? clock_label(static_cast<std::int64_t>(start)) : day_label(static_cast<std::int64_t>(start));
        const auto until = minutes ? clock_label(static_cast<std::int64_t>(now)) : day_label(static_cast<std::int64_t>(now));
        draw->AddText({origin.x + label_width, origin.y + bottom + 4}, ImGui::GetColorU32(muted), from.c_str());
        draw->AddText({origin.x + width - ImGui::CalcTextSize(until.c_str()).x, origin.y + bottom + 4}, ImGui::GetColorU32(muted), until.c_str());
    } else if (!sparkline) {
        const auto empty = clipped(shin::ui::tr("No measurements for this period"), width - 12);
        draw->AddText({origin.x + 6, origin.y + bottom / 2}, ImGui::GetColorU32(muted), empty.c_str());
    }
    ImGui::Dummy({width, height});
    if (peak && now > start && ImGui::IsItemHovered()) {
        const double at = start + std::clamp((ImGui::GetIO().MousePos.x - origin.x - label_width) / plot_width, 0.0f, 1.0f) * (now - start);
        const auto bucket = std::find_if(points.begin(), points.end(), [&](const auto& point) {
            return at >= point.at && at < point.at + interval;
        });
        ImGui::BeginTooltip();
        if (bucket != points.end() && bucket->value) {
            const double time = bucket->at;
            const char* unit = memory ? shin::ui::tr("MiB") : search ? shin::ui::tr("ms") : shin::ui::tr(minutes ? "/ min" : "/ h");
            ImGui::Text("%s · %s", clock_label(static_cast<std::int64_t>(time)).c_str(), number(*bucket->value, unit).c_str());
            const float x = origin.x + label_width + std::clamp(static_cast<float>((time - start) / (now - start)), 0.0f, 1.0f) * plot_width;
            const float y = to_y(*bucket->value);
            draw->AddLineV(x, origin.y + 4, origin.y + bottom, alpha_color(muted, .5f));
            draw->AddCircleFilled({x, y}, 2.5f, ImGui::GetColorU32(connected ? sand : muted));
        } else ImGui::Text("%s · %s", clock_label(static_cast<std::int64_t>(at)).c_str(), shin::ui::tr("Not measured"));
        ImGui::EndTooltip();
    }
}

void history_state(const Json& history, bool connected, bool partial) {
    ImGui::PushFont(nullptr, 13);
    const auto state = history.value("status", "disabled");
    const bool gaps = history.value("dropped_current_run", 0ULL) || history.value("unconfirmed_current_run", 0ULL) || history.value("future_rows", 0ULL);
    const char* label = !connected ? shin::ui::tr("History: no fresh response") : state == "ready" ?
        (gaps ? shin::ui::tr("History: gaps present") : shin::ui::tr("History saved locally")) :
        state == "starting" ? shin::ui::tr("Connecting history") : shin::ui::tr("History unavailable");
    status_badge(!connected ? Icon::offline : state == "ready" ? (gaps ? Icon::blocked : Icon::history) :
        state == "starting" ? Icon::pending : Icon::blocked, label, connected && (gaps || state != "ready") ? amber : muted, 51, 15);
    ImGui::SameLine();
    if (connected && partial) ImGui::TextColored(muted, "%s", shin::ui::tr("Reduced detail"));
    else if (connected && state == "ready") ImGui::TextColored(muted, shin::ui::tr("History · records: %llu"), history.value("rows", 0ULL));
    else ImGui::TextColored(muted, "%s", shin::ui::tr("History"));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip(shin::ui::tr("%sRecords: %llu · %.0f KiB\n%s\nQueued: %llu · Dropped: %llu · Pruned: %llu"),
        partial ? shin::ui::tr("Some details were shortened only in this response.\nRetained history and current statuses were preserved.\n") : "",
        history.value("rows", 0ULL), history.value("database_bytes", 0.0) / 1024,
        history.value("error_code", "").c_str(), history.value("pending", 0ULL), history.value("dropped_current_run", 0ULL), history.value("pruned_current_run", 0ULL));
    ImGui::PopFont();
}

void render_overview(const ViewState& view, const Json& telemetry, const Json& history) {
    using shin::ui::tr;
    using shin::ui::HistoryMetric;
    const auto metrics = telemetry.value("request_metrics", Json::object());
    const auto samples = telemetry.value("samples", Json::array());
    const auto recent = metrics.value("recent", Json::array());
    const auto retained = shin::ui::retained_charts(history, history_hours);
    const auto projection = telemetry.value("projection", Json::object());
    const bool reduced = history_hours && (retained.partial || (projection.is_object() &&
        shin::ui::count(projection.value("omitted_rows", Json::object()),
            history_hours == 1 ? "/history/minute_timeline" : "/history/timeline") != 0));
    auto peak = retained.peaks[static_cast<std::size_t>(HistoryMetric::memory)];
    if (!history_hours) for (const auto& row : samples)
        if (const auto rss = shin::ui::telemetry_measurement(row.at("rss_bytes")))
            peak = std::max(peak.value_or(0), *rss / 1048576);
    const bool compact = layout_height() < 570 || ImGui::GetIO().DisplaySize.x < 420;
    const bool minimal_charts = layout_height() <= 440;
    // A desktop window can be taller than the popup. Only use its fixed
    // viewport for extra plot space, never the measured height of a popup.
    const float extra = panel_automatic_layout ? 0.0f :
        std::clamp(layout_height() - (compact ? 502.0f : 562.0f), 0.0f, 260.0f);
    const bool visible = view.connected() || !telemetry.empty();
    const bool live_memory = view.connected() && !samples.empty() && samples.back().at("rss_bytes").is_number();
    const auto memory = live_memory ? number(samples.back().at("rss_bytes").get<double>() / 1048576, tr("MiB")) : "—";
    const bool time_known = visible && (history_hours ? !reduced && retained.mean_search_ms.has_value() :
        metrics.value("query_sample_count", 0ULL) > 0 && metrics.value("query_p50_ms", Json()).is_number());
    const auto duration = time_known ? number(history_hours ? *retained.mean_search_ms :
        metrics.at("query_p50_ms").get<double>(), tr("ms")) : "—";
    const auto requests = visible && (history_hours ? retained.available && !reduced : !metrics.empty()) ?
        std::to_string(history_hours ? retained.requests : telemetry.value("requests_started", 0ULL)) : "—";
    const char* period = !history_hours ? tr("Now ▾") : history_hours == 1 ? tr("Last hour ▾") :
        history_hours == 24 ? tr("24 hours ▾") : tr("7 days ▾");
    const float period_width = ImGui::CalcTextSize(period).x + 20;
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    // Keep the same title row when a poll is late or history is reduced.
    const bool cached = !view.connected() && !telemetry.empty();
    const auto* title = cached ? tr("Last received data") : reduced ? tr("Reduced detail") : tr("Statistics");
    ImGui::PushFont(nullptr, layout_height() < 400 ? 17.0f : 20.0f);
    const auto shown = clipped(title, ImGui::GetContentRegionAvail().x - period_width - 8);
    ImGui::TextColored(cached ? muted : reduced ? amber : ink, "%s", shown.c_str());
    if (ImGui::IsItemHovered() && (cached || shown != title)) {
        if (cached && reduced) ImGui::SetTooltip("%s · %s", title, tr("Reduced detail"));
        else ImGui::SetTooltip("%s", title);
    }
    ImGui::PopFont();
    ImGui::SameLine(right - period_width);
    view_tab(period, 44, false, period_width);
    begin_surface("overview-memory", ImVec4{.159f, .166f, .130f, 1});
    if (ImGui::BeginTable("memory-summary", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("now", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("maximum", ImGuiTableColumnFlags_WidthStretch, 1);
        ImGui::TableNextColumn();
        metric(tr("Memory now (service + workers)"), memory, ink, compact ? 26.0f : 32.0f,
            Icon::memory, view.connected() ? sand : muted, tr("Memory now"));
        ImGui::TableNextColumn();
        metric(tr("Chart maximum"), visible && peak ? number(*peak, tr("MiB")) : "—", sand, 19.0f,
            std::nullopt, muted, tr("Peak"));
        ImGui::EndTable();
    }
    const float memory_height = (minimal_charts ? 58.0f : compact ? 88.0f : 124.0f) + extra * .6f;
    if (history_hours) history_chart(retained, HistoryMetric::memory, view.connected(), memory_height);
    else graph(samples, 0, view.connected(), memory_height);
    end_surface();

    ImGui::Separator();
    const float activity_height = (compact ? 61.0f : 78.0f) + extra * .4f;
    const float activity_value_size = compact ? 20.0f : 24.0f;
    const auto activity_chart = [&](HistoryMetric series) {
        if (!minimal_charts) history_chart(retained, series, view.connected(), activity_height);
        else if (ImGui::GetContentRegionAvail().x - ImGui::GetItemRectSize().x >= 56) {
            ImGui::SameLine();
            history_chart(retained, series, view.connected(), activity_value_size, true);
        }
    };
    if (ImGui::BeginTable("overview-activity", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableNextColumn();
        metric(tr("Requests"), requests, ink, activity_value_size, Icon::requests, view.connected() ? green : muted);
        if (history_hours) activity_chart(HistoryMetric::requests);
        else ImGui::TextColored(muted, "%s", tr("Current service run"));
        ImGui::TableNextColumn();
        metric(tr(history_hours ? "Search time, mean" : "Search, p50"), duration, ink, activity_value_size,
            Icon::pending, view.connected() ? blue : muted, history_hours ? tr("Search, mean") : nullptr);
        if (history_hours) activity_chart(HistoryMetric::search_time);
        else if (!minimal_charts) graph(recent, 2, view.connected(), activity_height);
        ImGui::EndTable();
    }
}
