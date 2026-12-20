#pragma once

// The hosts own icons, preferences, and update transactions. These controls
// use one ImGui item per action, with the same hit area for keyboard and AX.
enum class ButtonKind { normal, primary, external, danger, back };

// At the same line height Segoe UI has a smaller x-height than SF.
constexpr float preference_font(float points) {
#ifdef _WIN32
    return points + 2;
#else
    return points;
#endif
}

float preference_width(const char* label, bool icon = true, bool external = false) {
    return ImGui::CalcTextSize(label).x + 22 + (icon ? 23 : 0) + (external ? 21 : 0);
}

void preference_hit(const std::string& label, int code, ImVec2 size, bool enabled = true) {
    ImGui::PushID(code);
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::InvisibleButton("##preference", size, ImGuiButtonFlags_EnableNav);
    record_action(label, code, enabled);
    ImGui::EndDisabled();
    ImGui::PopID();
    if (pressed) queue_panel_action(code);
}

void preference_focus() {
    if (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRect({a.x + 1, a.y + 1}, {b.x - 1, b.y - 1}, ImGui::GetColorU32(sand), 7, 1.5f);
    }
}

void preference_button(const char* label, int code, std::optional<Icon> icon,
                       ButtonKind kind = ButtonKind::normal, float width = 0, float height = 34, bool enabled = true) {
    const bool external = kind == ButtonKind::external;
    const bool back = kind == ButtonKind::back;
    const bool primary = kind == ButtonKind::primary;
    const bool danger = kind == ButtonKind::danger;
    const float ideal = preference_width(label, icon.has_value(), external);
    width = std::max(1.0f, std::min(ImGui::GetContentRegionAvail().x, width > 0 ? width : ideal));
    preference_hit(label, code, {width, height}, enabled);
    if (!ImGui::IsItemVisible()) return;
    auto* draw = ImGui::GetWindowDrawList();
    const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const auto fill = primary ? sand : danger ? ImVec4{.216f,.169f,.153f,1} : ImVec4{.204f,.224f,.188f,1};
    const auto tint = primary ? background : danger ? red : ink;
    const float mid = a.y + height / 2;
    const bool hovered = ImGui::IsItemHovered();
    const auto fade = monitor_motion.hover(ImGui::GetItemID(), hovered);
    draw->AddRectFilled(a, b, alpha_color(fill, enabled ? 1 : .6f), 8);
    if (fade > 0) draw->AddRectFilled(a, b, alpha_color(ink, .1f * fade), 8);
    if (ImGui::IsItemActive()) draw->AddRectFilled(a, b, alpha_color(background, .22f), 8);
    if (!primary) draw->AddRect(a, b, alpha_color(danger ? red : muted, hovered ? .55f : .24f), 8);
    if (back) {
        draw_icon(Icon::back, {a.x + (width - 16) / 2, mid - 8}, 16, ink);
        if (hovered) ImGui::SetTooltip("%s", label);
    } else {
        const auto shown = clipped(label, width - 18 - (icon ? 23 : 0) - (external ? 21 : 0));
        const auto text = ImGui::CalcTextSize(shown.c_str());
        float x = a.x + (external ? 11 : std::max(7.0f, (width - text.x - (icon ? 23 : 0)) / 2));
        if (icon) {
            draw_icon(*icon, {x, mid - 8}, 16, tint);
            x += 23;
        }
        draw->AddText({x, mid - text.y / 2}, ImGui::GetColorU32(tint), shown.c_str());
        if (external) draw_icon(Icon::external, {b.x - 25, mid - 7}, 14, muted);
        if (hovered && shown != label) ImGui::SetTooltip("%s", label);
    }
    preference_focus();
}

struct PreferenceRow {
    int code;
    Icon icon;
    ImVec4 tint;
    const char* label;
    const char* detail = "";
    const char* value = "";
};

void preference_group(std::initializer_list<PreferenceRow> rows, bool compact) {
    using shin::ui::tr;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8, 0});
    ImGui::PushFont(nullptr, preference_font(ImGui::GetFontSize()));
    auto* draw = ImGui::GetWindowDrawList();
    for (const auto& row : rows) {
        const bool first = &row == rows.begin(), last = &row == rows.end() - 1;
        const bool language = row.code == choose_language, toggle = row.code == compact_view;
        const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const float inset = width < 320 ? 8.0f : 12.0f;
        const float tile = compact || width < 320 ? 28.0f : 32.0f;
        const std::string value = toggle ? tr(compact ? "Enabled" : "Disabled") : row.value;
        const bool status = !language && !toggle && !value.empty();
        const float label_width = ImGui::CalcTextSize(row.label).x;
        ImGui::PushFont(nullptr, preference_font(12));
        const float value_width = status ? ImGui::CalcTextSize(row.value).x : 0.0f;
        ImGui::PopFont();
        const bool stacked = status && label_width + 12 + value_width > width - 3 * inset - tile - 21;
        const bool details = stacked || (!compact && *row.detail);
        const float height = details ? (compact ? 50.0f : 58.0f) : (compact ? 44.0f : 52.0f);
        std::string description = row.label;
        if (*row.detail) description += std::string(" · ") + row.detail;
        if (!value.empty()) description += " · " + value;
        preference_hit(description, row.code, {width, height});
        if (!ImGui::IsItemVisible()) continue;
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const float mid = a.y + height / 2;
        const auto corners = first && last ? ImDrawFlags_RoundAll :
            first ? ImDrawFlags_RoundTop : last ? ImDrawFlags_RoundBottom : ImDrawFlags_RoundNone;
        const float fade = monitor_motion.hover(ImGui::GetItemID(), ImGui::IsItemHovered());
        draw->AddRectFilled(a, b, ImGui::GetColorU32(raised), 11, corners);
        if (fade > 0) draw->AddRectFilled(a, b, alpha_color(ink, fade * .072f), 11, corners);
        if (ImGui::IsItemActive()) draw->AddRectFilled(a, b, alpha_color(sand, .12f), 11, corners);
        if (!first) draw->AddLineH(a.x + 1, b.x - 1, a.y, ImGui::GetColorU32(rule));
        draw->AddRectFilled({a.x + inset, mid - tile / 2}, {a.x + inset + tile, mid + tile / 2},
            alpha_color(row.tint, .14f), 8);
        draw_icon(row.icon, {a.x + inset + (tile - 19) / 2, mid - 9.5f}, 19, row.tint);
        const float x = a.x + inset * 2 + tile;
        float right = b.x - inset;
        if (toggle) {
            draw->AddRectFilled({right - 37, mid - 11}, {right, mid + 11}, ImGui::GetColorU32(compact ? green : rule), 11);
            if (!compact) draw->AddRect({right - 37, mid - 11}, {right, mid + 11}, alpha_color(muted, .55f), 11);
            draw->AddCircleFilled({right - (compact ? 11 : 26), mid}, 8, ImGui::GetColorU32(compact ? background : ink));
            right -= 47;
        } else if (language) {
            ImGui::PushFont(nullptr, preference_font(13));
            const float left = right - ImGui::CalcTextSize(row.value).x - 40;
            draw->AddRectFilled({left, mid - 15}, {right, mid + 15}, ImGui::GetColorU32(hover_surface), 7);
            draw->AddRect({left, mid - 15}, {right, mid + 15}, alpha_color(muted, .32f), 7);
            draw->AddText({left + 10, mid - ImGui::GetFontSize() / 2}, ImGui::GetColorU32(ink), row.value);
            draw_icon(Icon::down, {right - 21, mid - 6}, 12, ink);
            ImGui::PopFont();
            right = left - 8;
        } else {
            draw_icon(Icon::next, {right - 13, mid - 6.5f}, 13, muted);
            right -= 21;
        }
        bool truncated = false;
        if (status && !stacked) {
            ImGui::PushFont(nullptr, preference_font(12));
            draw->AddText({right - value_width, mid - ImGui::GetFontSize() / 2}, ImGui::GetColorU32(row.tint), row.value);
            right -= value_width + 12;
            ImGui::PopFont();
        }
        const auto shown = clipped(row.label, right - x);
        draw->AddText({x, mid - ImGui::GetFontSize() / 2 - (details ? 9 : 0)}, ImGui::GetColorU32(ink), shown.c_str());
        if (details) {
            ImGui::PushFont(nullptr, preference_font(12));
            const auto subtitle = stacked ? row.value : row.detail;
            const auto detail = clipped(subtitle, right - x);
            draw->AddText({x, mid + 3}, ImGui::GetColorU32(stacked ? row.tint : muted), detail.c_str());
            truncated = detail != subtitle;
            ImGui::PopFont();
        }
        if (ImGui::IsItemHovered() && (truncated || shown != row.label || (compact && *row.detail)))
            ImGui::SetTooltip("%s", description.c_str());
        preference_focus();
    }
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::Spacing();
}

void render_settings(const ViewState& view, const Json& telemetry, const Json& history) {
    using shin::ui::tr;
    if (settings_view == SettingsPage::history) {
        history_state(history, view.connected(), telemetry.value("projection", Json::object()).value("truncated", false));
        ImGui::TextWrapped("%s", tr("Agent token history is separate from calls to Shin. Totals may be incomplete."));
        action_button(tr("Choose agent history…"), 43);
        return;
    }
    const bool compact = platform_compact_view();
    heading(tr("Appearance"));
    preference_group({
        {choose_language, Icon::language, blue, tr("Language"), "", language_choices().at(language_preference)},
        {compact_view, Icon::compact_rows, {.77f,.72f,.89f,1}, tr("Compact view")}
    }, compact);
    heading(tr("System settings"));
#ifdef __APPLE__
    const auto login = tr("Login items in macOS settings");
#else
    const auto login = tr("Windows startup apps");
#endif
    preference_group({
        {112, Icon::power, { .95f,.69f,.52f,1 }, tr("Start at login"), login},
        {83, Icon::storage, { .56f,.84f,.77f,1 }, tr("Storage"), tr("Indexes and cache cleanup")},
        {history_settings, Icon::history, blue, tr("Recording history"), tr("Requests and token usage")}
    }, compact);
#ifdef __APPLE__
    if (platform_offers_native_removal())
        preference_button(tr("Remove Shin…"), remove_shin, Icon::trash, ButtonKind::danger);
#endif
}

void render_release_banner(bool brew, bool compact) {
    using shin::ui::tr;
    const bool offer = !brew && !release_update_version.empty();
    const bool checking = !brew && release_check_state == ReleaseCheck::checking;
    const auto primary = brew ? tr("Update with Homebrew") :
        checking ? tr("Checking for updates…") : offer ? tr("Review update") :
        release_check_state == ReleaseCheck::failed ? tr("Check again") : tr("Check for updates");
    const auto notes = tr("What’s new");
    std::string message;
    ImVec4 tone = muted;
    if (!brew && !checking) {
        if (offer) { message = std::string(tr("Update available")) + " · " + release_update_version; tone = sand; }
        else if (release_check_state == ReleaseCheck::failed) { message = tr("Could not check for updates"); tone = red; }
        else if (release_check_state == ReleaseCheck::current) { message = tr("Shin is up to date"); tone = green; }
        else if (release_check_state == ReleaseCheck::incompatible) {
            message = std::string(tr("Minimum macOS version")) + " " + minimum_update_macos;
            tone = amber;
        }
    }
    const auto origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x, inset = width < 320 ? 9.0f : 15.0f;
    const float inner = width - 2 * inset;
    const float logo = compact ? 42.0f : 60.0f, gap = compact ? 8.0f : 13.0f;
    const float text_x = origin.x + inset + logo + gap;
    const float text_width = inner - logo - gap;
    const float button_height = compact ? 31.0f : 36.0f;
    ImGui::PushFont(nullptr, preference_font(13));
    const float primary_width = std::min(inner, preference_width(primary));
    const float notes_width = std::min(inner, preference_width(notes, false, true));
    const bool wrap = primary_width + 8 + notes_width > inner;
    const float notice = message.empty() ? 0.0f : ImGui::CalcTextSize(message.c_str(), nullptr, false, inner).y + 8;
    const float controls_y = origin.y + inset + logo + gap + notice;
    const ImVec2 end{origin.x + width, controls_y + button_height * (wrap ? 2 : 1) + (wrap ? 7 : 0) + inset};
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, end, IM_COL32(52, 53, 42, 255), 12);
    draw->PushClipRect({origin.x + 2, origin.y + 2}, {end.x - 2, end.y - 2}, true);
    const float bend = std::min(width * .18f, 63.0f);
    for (int i = 0; i < 20; ++i) {
        const float y = origin.y + i * 5.0f;
        draw->AddBezierCubic({end.x - width * .54f, y + 97}, {end.x - width * .28f, y + 121},
            {end.x - width * .29f, y + 2}, {end.x - bend, y - 12}, alpha_color(sand, .075f), 1, 18);
        draw->AddBezierCubic({end.x - bend, y - 12}, {end.x - bend * .4f, y - 20}, {end.x - bend * .52f, y - 46},
            {end.x + 6, y - 59}, alpha_color(sand, .075f), 1, 12);
    }
    draw->PopClipRect();
    draw->AddRect(origin, end, alpha_color(sand, .29f), 12);
    draw_brand({origin.x + inset, origin.y + inset}, logo);
    const float mid = origin.y + inset + logo / 2;
    ImGui::PushFont(nullptr, preference_font(compact ? 17.0f : 21.0f));
    const auto name = clipped("Shin Context Engine", text_width);
    draw->AddText({text_x, mid - ImGui::GetFontSize() - 2}, ImGui::GetColorU32(ink), name.c_str());
    ImGui::PopFont();
    ImGui::SetCursorScreenPos({text_x, mid + 4});
    ImGui::TextColored(muted, "%s", SHIN_OBSERVER_VERSION);
    session_accessible(SHIN_OBSERVER_VERSION, "monitor-version", 87);
    const auto preview = " · Preview";
    if (ImGui::GetItemRectMax().x + ImGui::CalcTextSize(preview).x <= end.x - inset)
        draw->AddText({ImGui::GetItemRectMax().x, ImGui::GetItemRectMin().y}, ImGui::GetColorU32(sand), preview);
    if (!message.empty()) {
        ImGui::SetCursorScreenPos({origin.x + inset, controls_y - notice});
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
        ImGui::TextColored(tone, "%s", message.c_str());
        session_accessible(message, "release-check");
        ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorScreenPos({origin.x + inset, controls_y});
    preference_button(primary, offer ? review_update : check_updates, offer ? Icon::download : Icon::checking,
        ButtonKind::primary, primary_width, button_height, !checking);
    ImGui::SetCursorScreenPos({origin.x + inset + (wrap ? 0 : primary_width + 8),
        controls_y + (wrap ? button_height + 7 : 0)});
    preference_button(notes, open_release_notes, {}, ButtonKind::external, notes_width, button_height);
    ImGui::SetCursorScreenPos({origin.x, end.y});
    ImGui::Dummy({0,0});
    ImGui::PopFont();
}

void render_about(const ViewState& view) {
    using shin::ui::tr;
    const bool brew = monitor_homebrew();
    const float width = ImGui::GetContentRegionAvail().x;
    const bool compact = width < 375 || platform_compact_view() || layout_height() < 465;
    render_release_banner(brew, compact);
    ImGui::Spacing();
    if (brew) {
        preference_group({{open_homebrew_guide, Icon::book, blue, tr("How to update with Homebrew")}}, compact);
    } else {
        const auto receipt = last_installation;
        const auto value = receipt == ReceiptStatus::installed ? tr("Successful") :
            receipt == ReceiptStatus::review ? tr("Needs attention") :
            receipt == ReceiptStatus::active ? tr("In progress") :
            receipt == ReceiptStatus::previous ? tr("Previous kit") :
            receipt == ReceiptStatus::none ? tr("No record") : "";
        const ImVec4 tint = receipt == ReceiptStatus::installed ? green :
            receipt == ReceiptStatus::review ? amber : blue;
        preference_group({{last_update_result, Icon::history, tint, tr("Last update"), "", value}}, compact);
    }

    const std::array<std::pair<const char*, std::string>, 6> rows{{
        {tr("Monitor"), SHIN_OBSERVER_VERSION},
        {tr("Service"), view.connected() ? shin::ui::text_field(view.data, "version", 64) : shin::ui::service_connection_label(view.connection)},
        {"Core", view.connected() ? shin::ui::text_field(view.data, "core_version", 64) : "—"},
        {tr("Channel"), "Preview"},
        {tr("Installation"), installation_label()},
        {tr("License"), "Apache-2.0"},
    }};
    version_details = "Shin Context Engine\n";
    ImGui::Separator();
    ImGui::PushFont(nullptr, preference_font(13));
    const auto copy = version_details_copied ? tr("Copied") : tr("Copy");
    const auto copy_width = preference_width(copy);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(muted, "%s", tr("Build details"));
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), width + ImGui::GetStyle().WindowPadding.x - copy_width));
    preference_button(copy, copy_version_details, Icon::copy, ButtonKind::normal, copy_width, 28);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8, compact ? 5.0f : 9.0f});
    for (const auto& [key, raw] : rows) {
        const auto value = raw.empty() ? std::string("—") : raw;
        version_details += std::string(key) + " " + value + "\n";
        const auto x = ImGui::GetCursorPosX();
        const float right = x + width - ImGui::CalcTextSize(value.c_str()).x;
        ImGui::TextColored(muted, "%s", key);
        if (right >= x + ImGui::GetItemRectSize().x + 8) ImGui::SameLine(right);
        ImGui::TextWrapped("%s", value.c_str());
    }
    ImGui::PopStyleVar();
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    const auto licenses = tr("Third-party licenses");
    const float minimum = preference_width("GitHub", true, true);
    const float needed = preference_width(licenses, true, true);
    const bool wrap = minimum + needed + 8 > width;
    const float first = wrap ? width : minimum + (width - minimum - needed - 8) / 2;
    preference_button("GitHub", open_repository, Icon::code, ButtonKind::external, first, 38);
    if (!wrap) ImGui::SameLine();
    preference_button(licenses, open_licenses, Icon::book, ButtonKind::external, ImGui::GetContentRegionAvail().x, 38);
    ImGui::PopFont();
}
