#pragma once
// client_connections.h belongs at translation-unit scope in the native host.
// Sand management pages reuse the native CLI's authority and revision contracts.
std::future<Json> start_management_command(fs::path executable, std::vector<std::string> args,
        std::shared_ptr<std::atomic<unsigned>> progress = {}, std::string input = {}) {
    return std::async(std::launch::async, [executable=std::move(executable), args=std::move(args),
            progress=std::move(progress), input=std::move(input)] {
        try {
            return windows_command(executable, args, std::chrono::seconds(120), progress ? std::function<void(int)>([progress](int stage) {
                progress->fetch_or(1U << stage);
            }) : std::function<void(int)>{}, nullptr, input);
        } catch (const Error& error) {
            return Json{{"ok",false},{"error",{{"code",error.code},{"message",error.what()}}}};
        } catch (...) {
            return Json{{"ok",false},{"error",{{"code","monitor-command-failed"}}}};
        }
    });
}

struct WindowsManagement {
    enum class Page { setup, storage, project, login } page = Page::setup;
    struct Agent { Json target; bool selected = false; Json review; };
    fs::path home;
    std::string root, operation, message;
    std::vector<Agent> agents;
    std::size_t skill_index = 0;
    Json skill_review;
    Json storage = Json::object();
    Json report = Json::object();
    std::future<Json> pending;
    std::shared_ptr<std::atomic<unsigned>> connection_progress;
    std::chrono::steady_clock::time_point connection_started;
    double connection_seconds = 0;
    bool busy() const { return pending.valid(); }
    fs::path cli() const { return current_executable_path().parent_path()/"shin-ce.exe"; }
    std::vector<std::string> arguments(const std::string& command) const { return {command,"--home",home.string()}; }
    void run(const std::string& name, std::vector<std::string> args, std::string input = {}) {
        if (busy() || test_mode) return;
        operation = name; message.clear(); project_management_busy=true;
        if (name == "add") {
            args.push_back("--progress-json");
            connection_progress = std::make_shared<std::atomic<unsigned>>(0);
            connection_started = std::chrono::steady_clock::now(); connection_seconds = 0;
        }
        const auto progress = name == "add" ? connection_progress : nullptr;
        pending = start_management_command(cli(), std::move(args), progress, std::move(input));
    }
    void discover() {
        skill_review = Json();
        auto args=arguments("client-targets");
        if (!root.empty()) args.insert(args.end(),{"--root",root});
        run("targets",std::move(args));
    }
    void inventory() {
        storage = Json::object();
        auto args=arguments("storage-status");
        if (!root.empty()) { args.push_back("--root"); args.push_back(root); }
        run("storage",std::move(args));
    }
    void poll() {
        if (!busy() || pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready) return;
        const auto result=pending.get();
        if (operation == "add") connection_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - connection_started).count();
        report=result;
        if (operation == "skill-review" || operation == "skill-apply") {
            skill_review = Json();
            if (result.value("ok", false) && skill_index < agents.size()) {
                agents[skill_index].target["skill"] = result;
                if (operation == "skill-review") skill_review = result;
                message = shin::ui::tr(shin::ui::client_skill_label(result.value("state", "unavailable"), result.value("managed", false)));
            } else {
                message = shin::ui::tr("Instructions could not be checked");
                if (result.contains("error")) message += "\n" + result.at("error").value("code", "");
            }
            project_management_busy = false;
            return;
        }
        if (operation=="connect" || operation=="preview") {
            const bool applying=operation=="connect";
            const auto rows=result.value("results",Json::array());
            std::size_t index=0;
            for (auto& agent:agents) {
                agent.review=Json();
                if (!agent.selected || index>=rows.size()) continue;
                const auto& row=rows.at(index++);
                const auto access=row.value("access_state","review-required");
                agent.target["access_state"]=access;
                if (!applying && result.value("ok",false)) agent.review=row;
                if (applying || !row.value("ok",false)) {
                    const auto label=agent.target.value("label",agent.target.value("client",""));
                    if (!message.empty()) message+='\n';
                    message+=label+": "+(row.value("ok",false) ? shin::ui::tr(shin::ui::client_access_label(access)) :
                        row.at("error").value("message",shin::ui::tr("Could not update agent settings.")));
                }
            }
            if (!message.empty()) message+='\n';
            if (result.value("ok",false)) {
                message+=shin::ui::tr(!applying ? "Review the selected configuration paths, then confirm connection." :
                    result.value("restart_required",false) ? "Access saved. Reconnect older MCP connections once; subsequent projects appear without restarting the agent." :
                    "Access saved. Connected agents see this project on their next shin_projects call; no restart is needed.");
            } else {
                const auto error=result.value("error",Json::object());
                const auto code=error.value("code","");
                message+=code=="client-config-duplicate" ? shin::ui::tr("Choose a different settings file for each target.") :
                    shin::ui::tr("Operation was not confirmed. Review the report before retrying.");
                if (!code.empty() && code!="client-config-duplicate") message+="\n"+code;
            }
            project_management_busy=false;
            return;
        }
        const bool service_failed=result.contains("service") && (!result.at("service").value("ok",false) ||
            (result.at("service").contains("error") && result.at("service").at("error").is_object()));
        if (!result.value("ok",false) || service_failed) {
            const auto& failure=service_failed ? result.at("service") : result;
            message=shin::ui::tr("Operation was not confirmed. Review the report before retrying.");
            if (failure.contains("error")) message+="\n"+failure.at("error").value("code","");
            if (failure.contains("error") && failure.at("error").value("code", "") == "snapshot-memory-budget-exceeded") {
                message=shin::ui::tr("The generated project index exceeds a load budget. Review the index size and project limits before retrying.");
                message+="\nsnapshot-memory-budget-exceeded\n"+failure.at("error").value("message", std::string{}).substr(0,1024);
            }
            storage=Json::object();
        } else if (operation=="targets") {
            agents.clear();
            for (const auto& connection:result.at("targets")) agents.push_back({connection,false,Json()});
        } else if (operation=="add") { discover(); message=shin::ui::tr("Project added. Select the agents that should have access."); }
        else if (operation=="storage") storage=result;
        else if (operation=="detach") {
            message=shin::ui::tr("The project was removed from observation. Sources, indexes, history and Shin settings were preserved.");
            page=Page::storage; storage=Json::object();
        } else { message=shin::ui::tr("Operation completed."); storage=Json::object(); }
        project_management_busy=busy();
    }
    void connections(bool apply) {
        if (busy() || root.empty() || test_mode) return;
        Json targets=Json::array();
        for (const auto& agent:agents) if (agent.selected) {
            Json entry{{"client",agent.target.at("client")},{"config",agent.target.value("config","")}};
            if (apply) entry["revision"]=agent.review.at("revision");
            targets.push_back(std::move(entry));
        }
        auto input=targets.dump();
        if(input.size()>kMaximumStateBytes) { message=shin::ui::tr("The selected settings list is too large."); return; }
        auto args=arguments("client-connect-batch");
        args.insert(args.end(),{"--root",root});
        if (apply) args.push_back("--apply");
        run(apply?"connect":"preview",std::move(args),std::move(input));
    }
};
WindowsManagement management;

std::uint64_t disconnect_ticket = 0;
std::future<Json> disconnect_reply;
void platform_disconnect(const DisconnectRequest& request) {
    try {
        if (!test_mode) {
            auto arguments = management.arguments("detach");
            arguments.insert(arguments.end(), {"--root", request.root});
            disconnect_reply = start_management_command(management.cli(), std::move(arguments));
            disconnect_ticket = request.ticket;
            return;
        }
    } catch (const std::exception&) {
        // The request still needs a visible outcome if the worker could not start.
    }
    complete_panel_disconnect(request.ticket, Json());
}

void poll_inline_disconnect() {
    if (disconnect_reply.valid() && disconnect_reply.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        complete_panel_disconnect(disconnect_ticket, disconnect_reply.get());
}
std::optional<fs::path> management_picker(bool folder) {
    ComPtr<IFileOpenDialog> dialog;
    checked(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)),"Cannot open picker.");
    dialog->SetOptions(FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST|FOS_NOCHANGEDIR|(folder?FOS_PICKFOLDERS:FOS_FILEMUSTEXIST));
    modal=true; const auto result=dialog->Show(panel); modal=false;
    if(result==HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    checked(result,"Cannot select path."); ComPtr<IShellItem> item; checked(dialog->GetResult(&item),"Cannot read path.");
    PWSTR raw=nullptr; checked(item->GetDisplayName(SIGDN_FILESYSPATH,&raw),"Cannot read path.");
    const fs::path path(raw); CoTaskMemFree(raw); return path;
}
void open_management(int code) {
    if (management.busy()) { management_page=true; show_panel(); return; }
    management_page=true; updates_page=false; management.message.clear(); project_management_busy=false;
    if(code==83) { management.page=WindowsManagement::Page::storage; management.root.clear(); management.inventory(); }
    else if(code==84) { management.page=WindowsManagement::Page::project; management.root=diagnostic_root; }
    else if(code==112) management.page=WindowsManagement::Page::login;
    else {
        management.page=WindowsManagement::Page::setup;
        if(code==116) { management.root=diagnostic_root; if (monitor) monitor->show_agent_access({}); }
        management.discover();
    }
    show_panel();
}
bool management_button(const char* label,int id,bool enabled=true) {
    ImGui::PushID(id); ImGui::BeginDisabled(!enabled);
    const bool pressed=ImGui::Button(label,{ImGui::GetContentRegionAvail().x,28});
    if(ImGui::IsItemVisible()) {
        const auto lo=ImGui::GetItemRectMin(),hi=ImGui::GetItemRectMax(),clip=ImGui::GetWindowDrawList()->GetClipRectMax();
        ui_actions.push_back({label,"",lo,{std::min(hi.x,clip.x)-lo.x,std::min(hi.y,clip.y)-lo.y},id,enabled,false,ImGui::GetItemID()});
    }
    ImGui::EndDisabled(); ImGui::PopID(); return pressed;
}
void render_management() {
    using shin::ui::tr;
    management.poll(); ui_actions.clear();
    ImGui::SetNextWindowPos({0,0}); ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("Shin management",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushFont(nullptr,14);
    const auto page=management.page;
    const char* title=page==WindowsManagement::Page::setup?tr("Connect projects and agents…"):
        page==WindowsManagement::Page::storage?tr("Storage and cleanup…"):page==WindowsManagement::Page::project?tr("Project actions"):tr("Login settings…");
    ImGui::PushFont(nullptr,20); ImGui::TextWrapped("%s",title); ImGui::PopFont(); ImGui::Separator();
    const float footer=ImGui::GetWindowHeight()-42;
    ImGui::BeginChild("management-content",{0,std::max(1.0f,footer-ImGui::GetCursorPosY()-8)});
    if(!management.root.empty()) { ImGui::TextWrapped("%s",management.root.c_str()); ImGui::Spacing(); }
    const bool idle=!management.busy();
    ImGui::BeginDisabled(!idle);
    if(page==WindowsManagement::Page::setup) {
        if(management_button(tr("Choose project folder…"),301)) {
            if(const auto folder=management_picker(true)) {
                management.root=folder->string(); management.agents.clear();
                auto args=management.arguments("project-add"); args.insert(args.end(),{"--root",management.root});
                management.run("add",std::move(args));
            }
        }
        if (management.operation != "add") {
        ImGui::Spacing(); ImGui::TextWrapped("%s",tr("Only checked agents are changed. Existing settings are preserved and backed up."));
        bool selected_agent=false, reviewed=true;
        for(std::size_t i=0;i<management.agents.size();++i) {
            auto& agent=management.agents[i]; ImGui::PushID(static_cast<int>(i));
            const auto label=agent.target.value("label",agent.target.value("client",""));
            if(ImGui::Checkbox(label.c_str(),&agent.selected)) for(auto& item:management.agents) item.review=Json();
            ImGui::TextColored(muted,"%s",agent.target.value("detected",false)?tr("Detected"):tr("Not detected"));
            const auto state=agent.target.value("access_state","not-configured");
            ImGui::TextColored(state=="configured"?green:state=="not-configured"?muted:sand,"%s",tr(shin::ui::client_access_label(state)));
            ImGui::TextWrapped("%s",agent.target.value("config","").c_str());
            const auto skill_home = agent.target.value("skill_home", "");
            if (agent.target.value("client", "") == "codex" || !skill_home.empty()) {
                const bool claude = agent.target.value("client", "") == "claude";
                const std::vector<std::string> skill_args{claude ? "claude-skill" : "codex-skill",
                    claude ? "--config-dir" : "--config", claude ? skill_home : agent.target.value("config", "")};
                const auto skill = agent.target.value("skill", Json::object());
                ImGui::TextWrapped("%s", tr(shin::ui::client_skill_label(skill.value("state", "unavailable"), skill.value("managed", false))));
                if (ImGui::SmallButton(tr("Review instructions…"))) {
                    management.skill_index = i; management.skill_review = Json();
                    management.run("skill-review", skill_args);
                }
                if (i == management.skill_index && management.skill_review.is_object()) {
                    const auto& review = management.skill_review;
                    ImGui::TextWrapped("%s", tr("Only unchanged Shin instructions can update automatically with the kit. Your edits and agent settings are preserved."));
                    ImGui::TextWrapped("%s", review.value("directory", "").c_str());
                    for (const auto& file : review.value("modified_files", Json::array())) ImGui::TextWrapped("%s", file.get_ref<const std::string&>().c_str());
                    const auto skill_state = review.value("state", "unavailable");
                    if (review.value("can_apply", false) && (skill_state == "recovery-required" || review.value("changed", false) || !review.value("managed", false))) {
                        if (ImGui::SmallButton(tr(shin::ui::client_skill_action(skill_state)))) {
                            auto apply_args = skill_args;
                            apply_args.insert(apply_args.end(), {"--revision", review.at("revision").get<std::string>()});
                            management.run("skill-apply", std::move(apply_args));
                        }
                    }
                }
            }
            if(ImGui::SmallButton(tr("Choose settings file…"))) if(const auto path=management_picker(false)) {
                agent.target["config"]=path->string(); for(auto& item:management.agents) item.review=Json();
                agent.target["access_state"]="review-required";
                agent.target.erase("skill"); management.skill_review = Json();
            }
            if(agent.selected && agent.review.is_object() && agent.review.value("ok",false))
                ImGui::TextColored(sand,"%s",agent.review.value("changed",false)?tr("Ready to connect"):tr("Already connected"));
            if(agent.selected) { selected_agent=true; reviewed=reviewed&&agent.review.is_object()&&agent.review.value("ok",false); }
            ImGui::Separator(); ImGui::PopID();
        }
        if(management_button(tr("Review connections"),302,idle&&selected_agent&&!management.root.empty())) management.connections(false);
        if(management_button(tr("Connect selected agents"),303,idle&&selected_agent&&reviewed&&!management.root.empty())) management.connections(true);
        if(management_button(tr("Check project"),304,idle&&!management.root.empty())) {
            auto args=management.arguments("status"); args.insert(args.end(),{"--root",management.root}); management.run("status",std::move(args));
        }
        }
    } else if(page==WindowsManagement::Page::storage) {
        const auto& data=management.storage;
        if(data.value("ok",false)) {
            for(const auto& [key,label]:std::array<std::pair<const char*,const char*>,4>{{{"used_bytes",tr("Used")},{"quota_bytes",tr("Budget")},{"reclaimable_bytes",tr("Reclaimable")},{"reserve_free_bytes",tr("Free-space reserve")}}})
                ImGui::Text("%s: %.1f MiB",label,static_cast<double>(data.value(key,0ULL))/(1024*1024));
            bool automatic=data.value("auto_clean",false);
            if(ImGui::Checkbox(tr("Automatically clean disconnected project caches"),&automatic)) {
                auto args=management.arguments("storage-policy"); args.insert(args.end(),{"--auto-clean",automatic?"on":"off"}); management.run("policy",std::move(args));
            }
            for(const auto& row:data.value("projects",Json::array()))
                ImGui::TextWrapped("%s · %.1f MiB",row.value("name",row.value("root","")).c_str(),static_cast<double>(row.value("used_bytes",0ULL))/(1024*1024));
            if(management_button(tr("Clean caches"),305,idle&&data.value("reclaimable_bytes",0ULL)>0&&data.contains("revision"))) {
                modal=true; const auto answer=MessageBoxW(panel,wide(tr("Sources, indexes, history and settings are preserved. Clean the reviewed disconnected caches?")).c_str(),L"Shin",MB_YESNO|MB_ICONQUESTION); modal=false;
                if(answer==IDYES) {
                    auto args=management.arguments("storage-clean"); args.insert(args.end(),{"--revision",data.at("revision")});
                    if(!management.root.empty()) args.insert(args.end(),{"--root",management.root}); management.run("clean",std::move(args));
                }
            }
        }
        if(management_button(tr("Refresh"),306,idle)) management.inventory();
    } else if(page==WindowsManagement::Page::project) {
        if(management_button(tr("Connect agent…"),307,idle&&!management.root.empty())) open_management(116);
        if(management_button(tr("Disconnect"),308,idle&&!management.root.empty())) {
            modal=true; const auto answer=MessageBoxW(panel,wide(tr("Disconnect this project? Sources, indexes, history and settings are preserved.")).c_str(),L"Shin",MB_YESNO|MB_ICONQUESTION); modal=false;
            if(answer==IDYES) { auto args=management.arguments("detach"); args.insert(args.end(),{"--root",management.root}); management.run("detach",std::move(args)); }
        }
        if(management_button(tr("Storage and cleanup…"),309,idle)) { management.page=WindowsManagement::Page::storage; management.inventory(); }
    } else {
        ImGui::TextWrapped("%s",tr("Monitor and the background service have separate startup settings. The MSI manages the service; Windows Startup Apps manages Monitor."));
        if(management_button(tr("Open Windows Startup Apps"),310)) ShellExecuteW(panel,L"open",L"ms-settings:startupapps",nullptr,nullptr,SW_SHOWNORMAL);
    }
    ImGui::EndDisabled();
    if (page == WindowsManagement::Page::setup && management.operation == "add" && management.connection_progress) {
        ImGui::Spacing();
        ImGui::TextColored(idle ? red : sand,"%s",tr(idle ? "Project not connected" : "Preparing project…"));
        const auto mask = management.connection_progress->load();
        int current = -1;
        for (int i = 0; i < static_cast<int>(shin::ui::project_connection_stages.size()); ++i) if (mask & (1U << i)) current = i;
        for (int i = 0; i < static_cast<int>(shin::ui::project_connection_stages.size()); ++i) {
            const bool seen = mask & (1U << i);
            const char* mark = i == current ? (idle ? "!" : ">") : seen ? "+" : i < current ? "-" : " ";
            ImGui::TextColored(i == current ? (idle ? red : sand) : seen ? green : muted,"%s  %s",mark,shin::ui::project_connection_label(i));
        }
        const auto seconds = static_cast<long long>(idle ? management.connection_seconds :
            std::chrono::duration<double>(std::chrono::steady_clock::now()-management.connection_started).count());
        ImGui::TextColored(muted,tr("Elapsed: %lld s"),seconds);
    } else if(!idle) ImGui::TextColored(sand,"%s",tr("Operation in progress…"));
    if(!management.message.empty()) ImGui::TextWrapped("%s",management.message.c_str());
    if(!management.report.empty() && management_button(tr("Copy diagnostic report"),312)) platform_copy(management.report.dump(2));
    ImGui::EndChild(); ImGui::SetCursorPosY(footer);
    if(management_button(tr("Back to Monitor"),311)) { management_page=false; show_panel(); }
    ImGui::PopFont();
    ImGui::End();
}
