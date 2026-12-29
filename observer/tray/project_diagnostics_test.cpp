#include "../ui/project_diagnostics.h"
#include "../ui/model_projects.h"
#include "monitor_motion.h"
#include <cassert>
#include <iostream>
#include <limits>
#include <vector>

shin::ui::MonitorConnection connected_monitor() {
    shin::ui::MonitorConnection connection;
    connection.received(shin::ui::MonitorConnection::Clock::now());
    return connection;
}

void monitor_connection_status() {
    using namespace shin::ui;
    using namespace std::chrono_literals;
    MonitorConnection connection;
    const Json project{{"phase", "current"}, {"query_ready", true}};
    const auto check_updating = [&] {
        const auto presentation = project_presentation(project, connection);
        assert(connection.updating() && !connection.connected());
        assert(!presentation.searchable());
        assert(diagnostic_overview(project, presentation).title ==
            (language() == Language::ru ? "Обновляем статус" : "Updating status"));
    };
    check_updating();
    const auto start = MonitorConnection::Clock::time_point{} + 10s;
    connection.received(start);
    connection.check_freshness(start + 6s);
    assert(project_presentation(project, connection).searchable());
    connection.check_freshness(start + 6s + 1ms);
    check_updating();
    assert(connection.last_error() == "service-response-expired");
    assert(connection.consecutive_failures() == 0);

    connection.failed("service-timeout");
    check_updating();
    connection.failed("service-disconnected");
    check_updating();
    connection.failed("service-unavailable");
    const auto offline = project_presentation(project, connection);
    assert(!offline.searchable());
    assert(diagnostic_overview(project, offline).title == tr("Service offline"));
    auto report = Json::parse(diagnostic_summary(project, Json::object(), connection, "test"));
    assert(report.at("connection_state") == "offline");
    assert(report.at("connection_code") == "service-unavailable");
    assert(report.at("consecutive_poll_failures") == 3);

    connection.received(start + 11s);
    assert(project_presentation(project, connection).searchable());
    report = Json::parse(diagnostic_summary(project, Json::object(), connection, "test"));
    assert(report.at("connection_state") == "connected");
    assert(report.at("connection_code") == "");
    assert(report.at("last_connection_code") == "service-unavailable");
    assert(report.at("consecutive_poll_failures") == 0);
    connection.failed("service-timeout");
    check_updating();
}

void documentation_warning_overview() {
    using namespace shin::ui;
    const bool russian = language() == Language::ru;
    const std::string warning = russian ? "Готово: есть предупреждения в документации" : "Ready with documentation warnings";
    for (const auto* query_phase : {"ready", "standby"}) {
        Json project{{"phase", "current"}, {"query_phase", query_phase}, {"query_ready", true},
            {"active_issue", false}, {"documentation_warnings", 2}};
        const auto overview = diagnostic_overview(project, true);
        assert(overview.title == warning);
        assert(overview.summary.find(russian ? "Неработающих ссылок в документации: 2" : "Broken documentation links: 2") != std::string::npos);
        assert(overview.summary.find(russian ? "Доступным контекстом можно пользоваться." : "Available context remains usable.") != std::string::npos);
        assert(!active_issue(project));
        const auto report = Json::parse(diagnostic_summary(project, Json::object(), connected_monitor(), "2.0.5"));
        assert(report.at("documentation_warnings") == 2);
        assert(diagnostic_overview(project, false).title == tr("Service offline"));
        auto blocked = project;
        blocked["active_issue"] = true; blocked["error_code"] = "access-denied";
        assert(project_state(blocked, true) == ProjectState::blocked);
        assert(diagnostic_overview(blocked, true).title != warning);
        auto partial = project;
        partial["source_coverage"] = {{"reason", "source-observation-limited"}};
        assert(diagnostic_overview(partial, true).title == tr("Context partially available"));
        project["documentation_warnings"] = 0;
        assert(diagnostic_overview(project, true).title == tr("Ready"));
        assert(Json::parse(diagnostic_summary(project, Json::object(), connected_monitor(), "2.0.5")).at("documentation_warnings") == 0);
    }
}

void search_warning_overview() {
    using namespace shin::ui;
    Json project{{"phase", "current"}, {"query_ready", true}, {"active_issue", false},
        {"quality_warning", {{"state", "degraded"}, {"diagnostic", {{"schema_version", "shin.validation-diagnostic.v1"},
            {"gates", Json::array()}, {"truncated", false}}}}}};
    assert(diagnostic_overview(project, true).title == tr("Ready with search warnings"));
    assert(project_state(project, true) == ProjectState::current);
    assert(!active_issue(project));
    assert(Json::parse(diagnostic_summary(project, Json::object(), connected_monitor(), "test")).contains("quality_warning"));
    project["active_issue"] = true;
    assert(project_state(project, true) == ProjectState::blocked);
    assert(diagnostic_overview(project, true).title != tr("Ready with search warnings"));
}

void coverage_availability() {
    using namespace shin::ui;
    const Json available{{"phase", "current"}, {"query_ready", true}, {"active_issue", false},
        {"source_coverage", {{"state", "partial"}, {"reason", "profile-revision-pending"}}}};
    const auto overview = diagnostic_overview(available, true);
    assert(overview.title == tr("Context partially available"));
    assert(project_state(available, true) == ProjectState::current);
    auto blocked = available;
    blocked["active_issue"] = true; blocked["error_code"] = "access-denied";
    assert(diagnostic_overview(blocked, true).title != overview.title);
    assert(recovery_options(blocked, true).title == tr("Action needed"));
    auto standby = available;
    standby["query_phase"] = "standby";
    auto documentation = available;
    documentation.erase("source_coverage"); documentation["documentation_warnings"] = 3;
    const auto rows = Json::array({available, blocked, standby, documentation});
    const auto totals = project_availability(rows, true);
    assert(totals.ready == 3 && totals.blocked == 1 && totals.notices == 3);
    const auto disconnected = project_availability(rows, false);
    assert(disconnected.ready == 0 && disconnected.blocked == 0 && disconnected.notices == 0);
}

int check_language() try {
    using namespace shin::ui;
    const auto expected = [](const char* en, const char* ru) { return shin::ui::language() == shin::ui::Language::en ? en : ru; };
    const Json retry{{"phase", "blocked"}, {"query_phase", "blocked"}, {"active_issue", true},
                     {"query_ready", false}, {"recovering", true}, {"error_code", "refresh-timeout"}};
    const auto during = project_presentation(retry, true);
    assert(during.state == ProjectState::retrying && !during.searchable() && active_issue(retry));
    assert(diagnostic_overview(retry, during).title == expected("Retrying check", "Повторная проверка"));
    assert(recovery_options(retry, true).automatic && project_state(retry, false) == ProjectState::offline);
    auto unverified = retry;
    unverified["error_code"] = "refresh-not-current";
    const auto presentation = project_presentation(unverified, true);
    assert(presentation.state == ProjectState::retrying && !presentation.searchable());
    const auto detail = diagnostic_overview(unverified, presentation);
    assert(detail.title == expected("Retrying check", "Повторная проверка"));
    assert(detail.summary.find(expected("current index", "актуальность индекса")) != std::string::npos);
    assert(detail.next.find(expected("No project changes", "Менять проект не нужно")) != std::string::npos);
    assert(recovery_options(unverified, true).next == detail.next);
    unverified["recovering"] = false;
    assert(project_state(unverified, true) == ProjectState::blocked);
    auto conflict = retry;
    conflict["error_code"] = "route-revision-conflict";
    assert(project_state(conflict, true) == ProjectState::blocked && !recovery_options(conflict, true).automatic);
    for (const auto& [code, action] : std::vector<std::pair<std::string, RecoveryAction>>{
        {"refresh-timeout", RecoveryAction::report}, {"route-revision-conflict", RecoveryAction::profile},
        {"refresh-validation-failed", RecoveryAction::search}, {"storage-free-space-low", RecoveryAction::storage},
        {"access-denied", RecoveryAction::folder}, {"incomplete-source-observation", RecoveryAction::folder},
        {"invalid-project-exclusions", RecoveryAction::folder}, {"unsafe-project-exclusions", RecoveryAction::folder},
        {"refresh-authority-changed", RecoveryAction::report}, {"unknown-code", RecoveryAction::report}}) {
        Json row{{"phase", "blocked"}, {"active_issue", true}, {"error_code", code}};
        const auto options = recovery_options(row, true);
        assert(options.action == action && !options.title.empty() && !options.next.empty());
        if (code == "invalid-project-exclusions" || code == "unsafe-project-exclusions")
            assert(options.next.find(".shinignore") != std::string::npos);
        assert(options.automatic == (code == "refresh-timeout"));
        assert(recovery_options(row, false).action == RecoveryAction::none);
        row["active_issue"] = false; row["phase"] = "current";
        assert(recovery_options(row, true).action == RecoveryAction::none);
    }
    assert(!recovery_options(Json{{"phase", "stopped"}, {"active_issue", true}, {"error_code", "refresh-timeout"}}, true).automatic);
    assert(recovery_options(Json{{"phase", "coalescing"}, {"active_issue", false}}, true).automatic);
    documentation_warning_overview();
    search_warning_overview();
    coverage_availability();
    MonitorTween tween;
    tween.snap(0);
    const float first = tween.step(1, .04f, false);
    assert(first > 0 && first < 1 && tween.moving());
    for (int i = 0; i < 4; ++i) tween.step(1, .04f, false);
    assert(tween.value() == 1 && !tween.moving());
    assert(tween.step(0, .01f, false) < 1);
    assert(tween.step(1, .01f, true) == 1 && !tween.moving());
    assert(tween.step(0, 2, false) == 0 && !tween.moving()); // Hidden-window resume snaps.
    const auto coverage = model_usage_coverage({{"status", "available"}, {"fresh", true}, {"complete", false},
        {"unassigned_sessions", 42}, {"skipped_sessions", 93}, {"sources", {{"codex", {{"state", "partial"},
        {"skipped_reasons", {{"rollout-missing", 92}, {"rollout-too-large", 1}}}}}}}});
    assert(coverage.find(expected("History file not found: 92", "Файл истории не найден: 92")) != std::string::npos);
    assert(coverage.find(expected("History file exceeds 4 GiB: 1", "Файл истории больше 4 ГиБ: 1")) != std::string::npos);
    assert(coverage.find("partial") == std::string::npos);
    assert(coverage.find("CMD") == std::string::npos);
    assert(model_usage_coverage({{"fresh", false}}).find(expected("stale", "устарела")) != std::string::npos);
    assert(std::string(usage_skip_reason("usage-source-unavailable")).find(expected("previous collector", "прежним сборщиком")) != std::string::npos);
    const Json usage{{"projects", Json::array({{{"id", ""}, {"name", "All"}},
        {{"id", "custom"}, {"name", "Group"}, {"workspace_keys", Json::array({"a", "b"})}}})}};
    const Json enrolled = Json::array({{{"id", "a"}, {"name", "First"}},
        {{"id", "b"}, {"name", "Second"}}, {{"id", "c"}, {"name", "Group"}}});
    const auto choices = model_project_choices(usage, enrolled);
    const auto labels = project_display_labels(usage, enrolled);
    assert(labels.at(0).at("name") == "Group / First");
    assert(labels.at(1).at("name") == "Group / Second");
    assert(labels.at(2) == enrolled.at(2));
    const auto single = project_display_labels(usage, Json::array({enrolled.at(0)}));
    assert(single.at(0).at("name") == "Group" && single.at(0).at("id") == "a");
    assert(project_display_labels(Json::object(), enrolled) == enrolled);
    assert(choices.size() == 3 && choices.at(0).at("key") == "");
    assert(choices.at(0).at("name") == shin::ui::tr("All usage projects"));
    assert(mapped_model_projects(usage, enrolled) == 2);
    assert(model_project_choices(Json::object(), enrolled).size() == 3);
    assert(mapped_model_projects(Json::object(), enrolled) == 0);
    assert(model_project_choices(usage, Json::array()).size() == 2);
    bool missing = false;
    for (const auto& item : choices) if (item.at("key") == "workspace/c") {
        missing = true; assert(item.at("usage_id").is_null() && item.at("configured") == false);
    }
    assert(missing); // Same name is not authority to borrow another project's usage.
    assert(project_table_layout(296, 9).page_size == 9);
    assert(project_table_layout(316, 9).page_size == 9);
    assert(project_table_layout(316, 9).pages == 1);
    assert(project_table_layout(296, 16).pages == 2);
    assert(project_table_layout(296, 1).table_height == project_table_layout(296, 16).table_height);
    assert(project_table_layout(0, 0).page_size == 1);
    const auto detailed = project_table_layout(296, 16, 44);
    assert(detailed.page_size == 5 && detailed.pages == 4);
    assert(detailed.table_height + ProjectTableLayout::controls_height <= 296);
    const auto comfortable = project_table_layout(600, 16, 68);
    assert(comfortable.page_size * 68 + ProjectTableLayout::header_height + ProjectTableLayout::controls_height <= 600);
    assert(comfortable.pages > 1);
    assert(project_table_layout(std::numeric_limits<float>::quiet_NaN(), 16).page_size == 1);
    assert(centered_item_y(24, 17) == 3);
    assert(centered_item_y(24, 13) == 5);
    assert(std::abs((centered_item_y(24, 17) + 8.5f) - (centered_item_y(24, 13) + 6.5f)) < 0.01f);
    const Json residents = Json::array({{{"root", "/a"}, {"rss_bytes", 10485760}}});
    const auto memory = resident_memory(residents, "/a", true);
    assert(memory && *memory == 10);
    assert(!resident_memory(residents, "/a", false));
    assert(!resident_memory(residents, "/b", true));
    assert(!resident_memory(Json::array({{{"root", "/a"}, {"rss_bytes", nullptr}}}), "/a", true));
    assert(!resident_memory(Json::array({{{"root", "/a"}, {"rss_bytes", -1}}}), "/a", true));
    Json project{{"id", "project-id"}, {"name", "project"}, {"root", "/tmp/project"},
        {"phase", "checking"}, {"last_completed_phase", "current"}, {"last_success_age_ms", 3000},
        {"activity_age_ms", 400}, {"last_check_age_ms", 3000}, {"active_issue", false},
        {"last_error_code", "refresh-validation-failed"}, {"error_code", ""}, {"failures", 3},
        {"ticks", 12}, {"publications", 2}, {"preparations", 1}, {"last_tick_ms", 42},
        {"authority", "local-canonical"}};
    assert(project_state(project, true) == ProjectState::checking);
    assert(std::string(state_text(project_state(project, true))) == shin::ui::tr("Checking files"));
    assert(!active_issue(project));
    assert(recovered(project));
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Checking changes"));
    assert(diagnostic_overview(project, false).title == shin::ui::tr("Service offline"));
    assert(diagnostic_history_status(project, false) == shin::ui::tr("Currently offline"));
    assert(diagnostic_history_status(project, true) == shin::ui::tr("Checks recovered"));
    assert(!retained_project(project, Json{{"status", "ready"}, {"projects", Json::array()}}));
    const Json saved_history{{"status", "ready"}, {"projects", Json::array({{{"id", "project-id"}, {"requests", 12}}})}};
    assert(retained_project(project, saved_history)->at("requests") == 12);
    assert(!retained_project(project, Json{{"status", "unavailable"}, {"projects", saved_history.at("projects")}}));
    assert(diagnostic_history_status(Json::object(), true) == shin::ui::tr("Previous check details unavailable"));
    const Json missing_history{{"telemetry", {{"history", {{"status", "ready"}, {"projects", Json::array()}}}}}};
    assert(Json::parse(diagnostic_summary(project, missing_history, connected_monitor(), "2.0.4")).at("retained_errors").is_null());
    Json selecting{{"phase", "coalescing"}, {"query_ready", false}, {"query_phase", "verified-sources"},
                   {"verified_source_selection", true}, {"active_issue", false}};
    assert(project_state(selecting, true) == ProjectState::verified_sources);
    assert(project_presentation(selecting, true).searchable());
    assert(project_availability(Json::array({selecting}), true).ready == 1);
    assert(diagnostic_overview(selecting, true).title == tr("Search available during indexing"));
    assert(recovery_options(selecting, true).action == RecoveryAction::none);
    assert(!project_presentation(selecting, false).searchable());
    selecting["active_issue"] = true;
    assert(project_state(selecting, true) == ProjectState::blocked);
    selecting.erase("active_issue");
    selecting["query_phase"] = "blocked";
    assert(!project_presentation(selecting, true).searchable());
    assert(diagnostic_overview(Json{{"phase", "current"}, {"query_ready", false}, {"query_phase", "preparing"}}, true).title == shin::ui::tr("Preparing search"));
    project["query_ready"] = true;
    assert(project_state(project, true) == ProjectState::current);
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Ready"));
    project["source_coverage"] = {{"state", "partial"}, {"reason", "profile-revision-pending"}};
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Context partially available"));
    assert(diagnostic_overview(project, false).title == shin::ui::tr("Service offline"));
    project.erase("source_coverage");
    project["query_ready"] = false;
    assert(project_state(project, true) == ProjectState::pending);
    project["query_phase"] = "standby";
    assert(project_state(project, true) == ProjectState::standby);
    assert(std::string(state_text(ProjectState::standby)) == state_text(ProjectState::current));
    assert(std::string(state_text(ProjectState::standby)) == expected("Ready", "Готов"));
    assert(std::string(state_text(ProjectState::verified_sources)) != state_text(ProjectState::current));
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Ready"));
    project.erase("query_phase");
    project["active_issue"] = true;
    assert(project_state(project, true) == ProjectState::blocked);
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Check failed"));
    assert(diagnostic_overview(project, false).title == shin::ui::tr("Service offline"));
    project["validation_diagnostic"] = {{"schema_version", "shin.validation-diagnostic.v1"},
        {"gates", Json::array({{{"id", "eval"}, {"reasons", Json::array({"query-failures"})},
            {"cases", Json::array({{{"id", "case-one"}, {"reasons", Json::array({"missing-required-path"})},
                {"expected_paths", Json::array({"docs/expected.md", "/private/path"})}}})}}})}};
    const auto missing_path_overview = diagnostic_overview(project, true);
    assert(missing_path_overview.title == shin::ui::tr("Search check failed"));
    assert(missing_path_overview.summary.find("docs/expected.md") != std::string::npos);
    assert(missing_path_overview.summary.find(expected("search results", "результатах поиска")) != std::string::npos);
    assert(missing_path_overview.summary.find(expected("missing on disk", "нет на диске")) != std::string::npos);
    assert(missing_path_overview.summary.find("/private/path") == std::string::npos);
    assert(missing_path_overview.next.find(expected("Shin will check the project again after changes", "После изменений Shin проверит проект снова")) != std::string::npos);
    assert(missing_path_overview.next.find(expected("If the file is present", "Если файл на месте")) != std::string::npos);
    assert(missing_path_overview.next.find(expected("save a report for Shin support", "сохраните отчёт для поддержки Shin")) != std::string::npos);
    assert(missing_path_overview.next.find(expected("check settings do not need changing", "менять настройки проверки не требуется")) != std::string::npos);
    assert(missing_path_overview.next.find(expected("fix the file", "исправьте файл")) == std::string::npos);
    project["active_issue"] = false;
    project["query_ready"] = true;
    project["query_phase"] = "ready";
    assert(diagnostic_overview(project, true).title == shin::ui::tr("Ready"));
    project["active_issue"] = true;
    project["validation_diagnostic"]["gates"][0]["cases"] = Json::array();
    project["validation_diagnostic"]["gates"][0]["reasons"] = Json::array({"SENTINEL/private-path", "broken-local-link"});
    assert(diagnostic_overview(project, true).summary.find("broken-local-link") != std::string::npos);
    assert(diagnostic_overview(project, true).summary.find("SENTINEL") == std::string::npos);
    project.erase("validation_diagnostic");
    assert(diagnostic_history_status(project, true) == shin::ui::tr("Issue still active"));
    project["active_issue"] = false;
    project.erase("query_ready");
    project["recovering"] = true;
    assert(project_state(project, true) == ProjectState::recovering);
    assert(std::string(state_text(ProjectState::recovering)) == shin::ui::tr("Recovering index"));
    project["recovering"] = false;
    assert(project_state(project, false) == ProjectState::offline);
    project["last_completed_phase"] = "coalescing";
    assert(project_state(project, true) == ProjectState::pending);
    assert(!recovered(project)); // A successful check may predate the last failure.
    project["active_issue"] = true;
    assert(project_state(project, true) == ProjectState::blocked);
    assert(!recovered(project));
    project["phase"] = "checking";
    project["last_completed_phase"] = "blocked";
    project["error_code"] = "refresh-validation-failed";
    assert(project_state(project, true) == ProjectState::blocked);
    project["active_issue"] = false;
    project["last_completed_phase"] = "current";
    project["error_code"] = "";
    assert(project_state(project, true) == ProjectState::checking);
    assert(recovered(project));
    assert(count(project, "failures") == 3);
    project["last_completed_phase"] = "coalescing";
    project["phase"] = "blocked";
    project["active_issue"] = false;
    assert(project_state(project, true) != ProjectState::blocked);
    project.erase("active_issue");
    assert(active_issue(project));

    const Json legacy{{"phase", "checking"}, {"failures", 3}, {"error_code", "refresh-validation-failed"}};
    assert(!active_issue(legacy));
    assert(!recovered(legacy));
    assert(!age_ms(legacy, "last_success_age_ms"));
    assert(historical_code(legacy).empty());
    assert(age_text({}) == shin::ui::tr("unknown"));
    assert(age_text(999) == shin::ui::tr("just now"));
    assert(age_text(60000) == expected("1 min ago", "1 мин назад"));
    const auto age = age_ms(Json{{"age", 1000}}, "age", 1000);
    assert(age && *age == 2000);
    assert(!age_ms(Json{{"age", -1}}, "age"));
    assert(!age_ms(Json{{"age", nullptr}}, "age"));
    assert(!age_ms(Json{{"age", "1000"}}, "age"));
    assert(!age_ms(Json{{"age", std::numeric_limits<double>::infinity()}}, "age"));

    for (const auto* code : {"refresh-validation-failed", "writer-busy", "refresh-authority-changed",
                            "storage-full", "storage-read-only", "access-denied", "root-unavailable",
                            "storage-quota-exceeded", "storage-free-space-low",
                            "incomplete-source-observation", "project-check-failed",
                            "refresh-grant-invalid", "refresh-timeout", "service-timeout",
                            "service-disconnected", "stale-index", "refresh-superseded"}) {
        const auto explanation = explain(code);
        assert(!explanation.cause.empty());
        assert(!explanation.next.empty());
        assert(explanation.cause != explain("unknown-code-123").cause);
    }
    for (const auto* code : {"refresh-worker-disconnected", "refresh-worker-failed", "snapshot-memory-budget-exceeded"}) {
        const bool budget = std::string_view(code) == "snapshot-memory-budget-exceeded";
        const Json failed_project{{"phase", "blocked"}, {"active_issue", true}, {"error_code", code},
            {"source_coverage", {{"reason", "profile-revision-pending"}}}};
        const auto overview = diagnostic_overview(failed_project, true);
        const auto recovery = recovery_options(failed_project, true);
        assert(overview.title == (budget ? expected("Index size limit", "Лимит размера индекса") :
            expected("Indexing interrupted", "Индексация прервалась")));
        assert(!overview.summary.empty() && !overview.next.empty() && recovery.next == overview.next);
        assert(recovery.action == (budget ? RecoveryAction::updates : RecoveryAction::report));
        assert(recovery.automatic == !budget);
        assert(diagnostic_overview(failed_project, false).title == tr("Service offline"));
        assert(recovery_options(failed_project, false).action == RecoveryAction::none);
    }
    for (const auto* code : {"storage-quota-exceeded", "storage-free-space-low"}) {
        const auto explanation = explain(code);
        assert(explanation.next.find(expected("Storage", "Хранилище")) != std::string::npos);
        const Json refused{{"phase", "blocked"}, {"active_issue", true}, {"error_code", code}};
        const auto overview = diagnostic_overview(refused, true);
        assert(overview.next.find(expected("Storage", "Хранилище")) != std::string::npos);
        assert(overview.title != shin::ui::tr("Needs attention"));
    }
    const Json pending_profile{{"active_issue", false}, {"phase", "partial"}, {"query_ready", true},
        {"source_coverage", {{"state", "partial"}, {"reason", "profile-revision-pending"}}}};
    assert(project_state(pending_profile, true) == ProjectState::current);
    assert(project_state(pending_profile, false) == ProjectState::offline);
    auto limited = pending_profile;
    limited["source_coverage"]["reason"] = "source-observation-limited";
    const auto limited_view = diagnostic_overview(limited, true);
    assert(limited_view.title == shin::ui::tr("Context partially available"));
    assert(limited_view.summary == shin::ui::tr("Configured source limits were reached. Only unchanged, verified files from the approved context are available."));
    assert(diagnostic_overview(limited, false).title == shin::ui::tr("Service offline"));
    limited["source_coverage"]["source_counts"] = {{"candidate_files", 11}, {"capped_files", 1},
        {"source_facts", 10}, {"raw", "SENTINEL_SOURCE_BODY"}};
    const auto limited_report = Json::parse(diagnostic_summary(limited, Json::object(), connected_monitor(), "2.0.5"));
    assert(limited_report.at("source_coverage").at("source_counts").at("capped_files") == 1);
    assert(limited_report.dump().find("SENTINEL") == std::string::npos);
    assert(error_code(Json{{"code", "NEW_UNRECOGNIZED_CODE"}}, "code") == "NEW_UNRECOGNIZED_CODE");
    assert(error_code(Json{{"code", "token=secret\nsource body"}}, "code") == "unclassified");
    assert(error_code(Json{{"code", std::string(1000, 'x')}}, "code") == "unclassified");
    assert(text_field(Json{{"name", "a\nb\tc"}}, "name") == "a b c");
    const auto utf8 = text_field(Json{{"name", "Проверка"}}, "name", 3);
    assert(utf8 == "П…");

    project["active_issue"] = false;
    project["phase"] = "checking";
    project["prompt"] = "SENTINEL_PROMPT_SECRET";
    project["last_result"] = {{"error", {{"message", "SENTINEL_RAW_ERROR"}}}};
    project["token"] = "SENTINEL_TOKEN_SECRET";
    project["recoveries"] = 2;
    project["superseded_refreshes"] = 4;
    project["validation_diagnostic"] = {{"schema_version", "shin.validation-diagnostic.v1"},
        {"query", "SENTINEL_QUERY_SECRET"}, {"gates", Json::array({{{"id", "eval"},
            {"error_code", "file-changed-during-verification"}, {"message", "SENTINEL_GATE_SECRET"},
            {"reasons", Json::array({"index-not-current", "SENTINEL/path"})},
            {"cases", Json::array({{{"id", "case-one"}, {"source", "SENTINEL_SOURCE_SECRET"},
                {"reasons", Json::array({"missing-required-path"})}}})}}})}};
    Json service{{"version", "2.0-observer"}, {"core_version", "2.0-core"},
        {"telemetry", {{"captured_at_ms", 100000}, {"query", "SENTINEL_QUERY_SECRET"}}},
        {"source_body", "SENTINEL_SOURCE_SECRET"}};
    MonitorConnection connection;
    connection.failed("service-timeout");
    const auto summary = diagnostic_summary(project, service, connection, "0.4");
    const auto parsed = Json::parse(summary);
    assert(summary.size() < 4096);
    assert(summary.find("SENTINEL") == std::string::npos);
    assert(parsed.at("failures") == 3);
    assert(parsed.at("recoveries") == 2);
    assert(parsed.at("superseded_refreshes") == 4);
    assert(parsed.at("estimated_last_success_at_ms") == 97000);
    assert(parsed.at("captured_at_ms") == 100000);
    assert(parsed.at("last_completed_phase") == "coalescing");
    assert(parsed.at("connection_code") == "service-timeout");
    assert(parsed.at("last_error_code") == "refresh-validation-failed");
    assert(parsed.at("connected") == false);
    assert(parsed.at("validation_diagnostic").at("gates").at(0).at("cases").at(0).at("id") == "case-one");
    assert(parsed.at("validation_diagnostic").at("gates").at(0).at("error_code") == "file-changed-during-verification");
    assert(parsed.at("validation_diagnostic").at("gates").at(0).at("reasons") == Json::array({"index-not-current"}));
    project["name"] = std::string(10000, 'x');
    project["root"] = std::string(10000, 'x');
    assert(diagnostic_summary(project, service, connected_monitor(), "0.4").size() < 4096);
    assert(count(Json{{"failures", -1}}, "failures") == 0);
    assert(count(Json{}, "failures") == 0);
    assert(count(Json{{"failures", std::numeric_limits<std::uint64_t>::max()}}, "failures") == std::numeric_limits<std::uint64_t>::max());
    std::cout << "tray project diagnostics: passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "tray diagnostics: " << error.what() << '\n';
    return 1;
} catch (...) {
    return 1;
}

int main() {
    for (auto language : {shin::ui::Language::en, shin::ui::Language::ru}) {
        shin::ui::set_language(language);
        monitor_connection_status();
        if (check_language()) return 1;
    }
}
