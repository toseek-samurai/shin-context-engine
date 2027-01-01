#include "shin/observer/local_mcp_scope.h"
#include "shin/observer/local_client_setup.h"
#include <chrono>
#include <iostream>
#include <future>
#ifndef _WIN32
#include <sys/stat.h>
#endif
using namespace shin::observer;
namespace {
void check(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
template<class F> void refused(const char* code, F action) {
    try { action(); }
    catch (const Error& error) { check(error.code == code, "unexpected refusal"); return; }
    throw std::runtime_error("unexpected admission");
}
struct Fixture {
    fs::path base = fs::canonical(fs::temp_directory_path()) / ("shin-mcp-scope-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path home = base / "home";
    Fixture() { ensure_private_directory(base, true); ensure_private_directory(home, true); ensure_private_directory(home / "projects", true); }
    ~Fixture() { std::error_code ignored; fs::remove_all(base, ignored); }
    fs::path root(const fs::path& parent) {
        ensure_private_directory(base / parent, true);
        const auto path = base / parent / "same-name";
        ensure_private_directory(path, true);
        ensure_private_directory(workspace(path), true);
        return path;
    }
    fs::path workspace(const fs::path& path) const { return home / "projects" / digest(path.string()); }
    Json binding(const fs::path& path) const {
        return {{"root", path.string()}, {"workspace_identity", directory_identity(workspace(path), true)}};
    }
};
}
int main() {
    try {
#ifndef _WIN32
        ::umask(0077);
#endif
        for (const auto* code : {"project-updating", "refresh-timeout", "source-discovery-timeout",
                                 "resident-preparation-timeout", "refresh-suspended", "service-busy"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "transient" && hint.at("max_attempts_per_checkpoint") == 1 &&
                hint.at("same_project_required") == true && hint.at("fresh_snapshot_required") == true,
                "transient retry must remain bounded and project/snapshot scoped");
        }
        const auto quick_status = local_mcp_recovery("project-updating", nullptr, "status");
        const Json admission{{"schema_version","shin.local-service-admission.v1"},{"reason","project-executing"},
            {"execution_started",false},{"query_workers",1},{"max_query_workers",2},
            {"waiting_requests",1},{"max_waiting_requests",4},{"wait_limit_ms",5000},{"execution_wait_limit_ms",500}};
        const auto busy = local_mcp_recovery("service-busy",admission,"status");
        check(busy.at("diagnostic") == admission && !busy.contains("failure_reason"),"admission metadata must not become project validation evidence");
        auto warming = admission; warming["reason"] = "reader-preparing"; warming["context_qualified"] = true;
        check(Error("project-updating", "pending", warming).diagnostic == warming,
            "typed reader warmup evidence was lost at the error boundary");
        check(local_mcp_recovery("project-updating", warming, "query").at("reader_state") == "warming",
              "reader warmup was reported as an unqualified project");
        auto capacity = warming;
        capacity["reason"] = "reader-capacity";
        check(bounded_admission_diagnostic(capacity).is_null(), "reader capacity without wait accepted");
        capacity["admission_wait_ms"] = {{"reader", 5000}};
        check(bounded_admission_diagnostic(capacity).is_null(), "missing capacity interval accepted");
        capacity["admission_wait_ms"] = {{"qualification", 3000}, {"capacity", 2000}};
        const auto exhausted = local_mcp_recovery("project-updating", capacity, "query");
        check(exhausted.at("reader_state") == "standby" && exhausted.at("project_state") == "qualified" &&
              exhausted.at("diagnostic") == capacity && exhausted.at("max_attempts_per_checkpoint") == 1 &&
              exhausted.at("message").get<std::string>().find("free reader slot") != std::string::npos,
              "no reader slot was reported as warmup or lost its accounting");
        capacity["context_qualified"] = false;
        check(bounded_admission_diagnostic(capacity).is_null(), "unqualified reader capacity accepted");
        auto standby = warming;
        standby["reason"] = "reader-standby";
        check(bounded_admission_diagnostic(standby) == standby, "qualified standby lost");
        standby["context_qualified"] = false;
        check(bounded_admission_diagnostic(standby).is_null(), "unqualified standby accepted");
        standby.erase("context_qualified");
        check(bounded_admission_diagnostic(standby).is_null(), "standby without qualification accepted");
        auto pending = warming;
        pending["reason"] = "waiting-for-qualification";
        check(bounded_admission_diagnostic(pending).is_null(), "inconsistent qualification evidence accepted");
        pending["context_qualified"] = false;
        auto delayed = pending;
        delayed["admission_wait_ms"] = {{"qualification", 3.5}, {"publication", 4997}};
        check(local_mcp_recovery("project-updating", delayed, "query").at("diagnostic") == delayed,
              "a timed out request lost the actual admission intervals");
        for (const auto& invalid : {Json::object(), Json("publication"), Json{{"source_index", 1}},
                                    Json{{"reader", -1}}, Json{{"capacity", 60001}}, Json{{"project", false}},
                                    Json{{"publication", "123"}}}) {
            auto malformed = delayed;
            malformed["admission_wait_ms"] = invalid;
            check(bounded_admission_diagnostic(malformed).is_null(), "invalid queue evidence escaped");
        }
        delayed = admission;
        delayed["reason"] = "waiting-capacity";
        delayed["admission_wait_ms"] = {{"reader", 2}};
        check(bounded_admission_diagnostic(delayed).is_null(), "an immediate refusal acquired a queue wait");
        auto active = pending;
        active["active_refresh_stage"] = "source-cache-transfer";
        active["refresh_elapsed_ms"] = 23000;
        check(local_mcp_recovery("project-updating", active, "query").at("diagnostic") == active,
              "qualification wait lost the active background stage");
        active["verified_source_selection"] = true;
        check(bounded_admission_diagnostic(active) == active, "stage hid verified selection from a status probe");
        for (const auto& change : Json::array({{{"active_refresh_stage", "/private/path"}},
                {{"active_refresh_stage", 12}}, {{"refresh_elapsed_ms", -1}}, {{"refresh_elapsed_ms", 180001}},
                {{"refresh_elapsed_ms", 0.2}}, {{"path", "/private/path"}}})) {
            auto unsafe = active; unsafe.update(change);
            check(bounded_admission_diagnostic(unsafe).is_null(), "unbounded background evidence accepted");
        }
        for (const auto* field : {"active_refresh_stage", "refresh_elapsed_ms"}) {
            auto incomplete = active; incomplete.erase(field);
            check(bounded_admission_diagnostic(incomplete).is_null(), "partial stage diagnostic accepted");
        }
        active.erase("verified_source_selection");
        active["reason"] = "reader-preparing";
        active["context_qualified"] = true;
        check(bounded_admission_diagnostic(active).is_null(), "ordinary warming acquired an unrelated refresh stage");
        const auto retry = local_mcp_recovery("refresh-timeout", pending, "status");
        check(retry.at("retry_after_ms") == 0 && retry.at("next_action") == "query-once-with-bounded-readiness-wait",
              "a confirmed retry slot must offer one useful query");
        auto full = pending;
        full["waiting_requests"] = 4;
        check(!recovery_query_available(full) && !recovery_query_available(nullptr) && !recovery_query_available(warming) &&
              local_mcp_recovery("refresh-timeout", pending, "query").at("retry_after_ms") != 0,
              "an unconfirmed or exhausted timeout offered another immediate query");
        const auto recovery = local_mcp_recovery("project-updating", pending, "query");
        check(recovery.at("reader_state") == "waiting-for-qualification" && recovery.at("diagnostic") == pending &&
              recovery.at("project_state") == "refreshing", "background qualification was reported as reader startup");
        auto invalid_warming = warming; invalid_warming["context_qualified"] = "/private/untrusted";
        check(bounded_admission_diagnostic(invalid_warming).is_null(), "reader warmup admitted an untyped diagnostic");
        invalid_warming = warming; invalid_warming["raw_path"] = "/private/untrusted";
        check(bounded_admission_diagnostic(invalid_warming).is_null(), "reader warmup admitted extra fields");
        check(busy.at("retry_after_ms") == 0 && busy.at("next_action") == "query-once-with-bounded-readiness-wait","busy status must stay nonblocking");
        auto connection_busy = admission; connection_busy["reason"] = "connection-capacity";
        check(local_mcp_recovery("service-busy", connection_busy).at("diagnostic") == connection_busy,
              "connection overload lost bounded recovery");
        const Json backlog{{"schema_version", "shin.local-transport-admission.v1"},
            {"reason", "connection-backlog"}, {"execution_started", false}};
        check(local_mcp_recovery("service-busy", backlog).at("diagnostic") == backlog,
              "backlog pressure lost bounded recovery");
        auto query_wait = admission; query_wait["wait_limit_ms"] = 20000;
        check(local_mcp_recovery("project-updating",query_wait,"query").at("diagnostic") == query_wait,
            "query readiness deadline must survive bounded diagnostics");
        for (const auto& change : Json::array({{{"path","/private/project"}},{{"execution_started",true}},
            {{"query_workers",3}},{{"waiting_requests",-1}},{{"wait_limit_ms",20001}},{{"reason","arbitrary-private-text"}}})) {
            auto unsafe = admission; unsafe.update(change);
            check(!local_mcp_recovery("service-busy",unsafe).contains("diagnostic"),"unbounded or inconsistent admission metadata escaped");
        }
        check(quick_status.at("retry_after_ms") == 0 && quick_status.at("next_action") == "query-once-with-bounded-readiness-wait",
            "fast status must allow a useful query without a status polling loop");
        check(local_mcp_recovery("project-updating", nullptr, "query").at("retry_after_ms") == 5000,
            "an already refused query must keep bounded recovery guidance");
        for (const auto* code : {"file-changed-during-verification", "query-source-changed",
                "source-read-hash-mismatch", "refresh-superseded", "query-snapshot-changed"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "transient" && hint.at("max_attempts_per_checkpoint") == 1 &&
                hint.at("next_tool") == "shin_query", "known source races must have one bounded retry");
        }
        const auto review = local_mcp_recovery("route-revision-conflict");
        check(review.at("kind") == "operator-review" && review.at("approval_required") == true &&
            review.at("same_project_required") == true && review.at("fresh_snapshot_required") == true &&
            !review.contains("retry_after_ms") && !review.contains("next_tool"),
            "policy review must not imply retry or MCP mutation authority");
        check(review.at("message").get<std::string>().find("profile-review") != std::string::npos,
            "route review must retain the established owner profile-review flow");
        for (const auto* code : {"binding-identity-changed", "project-detached", "mcp-project-changed", "source-binding-changed", "refresh-engine-changed"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "operator-review" && !hint.contains("retry_after_ms") &&
                !hint.contains("next_tool"), "binding and lifecycle changes need review, not retries");
        }
        for (const auto* code : {"storage-full", "storage-read-only", "access-denied", "source-io-error", "resource-exhausted"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "environment-action" && !hint.contains("retry_after_ms") &&
                !hint.contains("next_tool"), "environment conditions must not get generic retries");
        }
        const auto denied_hint = local_mcp_recovery("mcp-project-denied");
        check(denied_hint.at("kind") == "request-correction" &&
            denied_hint.at("next_action") == "discover-allowed-project-catalog", "denied selector guidance");
        const auto mismatch = local_mcp_recovery("mcp-snapshot-scope-mismatch");
        check(mismatch.at("kind") == "request-correction" && mismatch.at("same_project_required") == true &&
            mismatch.at("fresh_snapshot_required") == true, "snapshot mismatch must stay same-project scoped");
        const Json observation_diagnostic{{"schema_version", "shin.source-observation-diagnostic.v1"},
            {"stage", "source-inventory"}, {"operation", "read-source-content"}, {"category", "io-error"}};
        check(local_mcp_recovery("source-io-error", observation_diagnostic).at("diagnostic") == observation_diagnostic,
            "I/O diagnostic lost in guidance");
        auto unsafe_observation = observation_diagnostic;
        unsafe_observation["path"] = "/private/source";
        check(!local_mcp_recovery("source-io-error", unsafe_observation).contains("diagnostic"), "unsafe diagnostic admitted");
        const auto unverified = local_mcp_recovery("refresh-not-current", observation_diagnostic, "status");
        check(unverified.at("diagnostic") == observation_diagnostic && unverified.at("retry_same_request") == false &&
              unverified.at("fresh_snapshot_required") == true && !unverified.contains("next_tool") &&
              unverified.at("message").get<std::string>().find("retry automatically") != std::string::npos,
              "unverified index incorrectly required intervention or an immediate retry");
        const auto source_failure = local_mcp_recovery("source-observation-failed");
        const auto unknown = local_mcp_recovery("some-internal-code");
        for (const auto& hint : {source_failure, unknown})
            check(hint.at("kind") == "maintainer-diagnosis" && hint.at("cause_status") == "unconfirmed" &&
                hint.at("responsible_party") == "shin-maintainers" && !hint.contains("retry_after_ms") &&
                !hint.contains("next_tool"), "unclassified failures must not invent a cause or retry");
        const auto validation = local_mcp_recovery("refresh-validation-failed");
        check(validation.at("kind") == "project-check" && validation.at("message").get<std::string>().find(
            "does not establish that a file was deleted") != std::string::npos,
            "project check guidance must not infer deleted paths");
        Json malformed{{"schema_version", "shin.validation-diagnostic.v1"}, {"message", "secret source body"},
            {"absolute_path", "/Users/private/source.cpp"}, {"gates", Json::array({
                Json{{"id", "safe-gate"}, {"message", "secret source body"}, {"cases", Json::array({
                    Json{{"id", "safe-case"}, {"reasons", Json::array({"missing-required-path"})},
                        {"expected_paths", Json::array({"../../private", "/Users/private/source.cpp", "docs/guide.md"})}}
                })}}
            })}};
        const auto sanitized = local_mcp_recovery("project-check-failed", malformed);
        const auto rendered = sanitized.dump();
        check(sanitized.contains("diagnostic") && sanitized.at("failure_reason") == "missing-required-path" &&
            rendered.find("secret source body") == std::string::npos &&
            rendered.find("/Users/private") == std::string::npos &&
            rendered.find("../../private") == std::string::npos &&
            rendered.find("docs/guide.md") != std::string::npos,
            "project diagnostic must retain only bounded safe identifiers and relative paths");
        for (const auto* code : {"refresh-worker-disconnected", "refresh-worker-failed", "snapshot-memory-budget-exceeded"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("responsible_party") == "shin-maintainers" && hint.at("retry_same_request") == false &&
                hint.at("next_action") == (std::string_view(code) == "snapshot-memory-budget-exceeded" ?
                    "check-for-shin-update" : "wait-for-background-refresh"),
                "project index failures must not suggest reconnecting or changing source files");
        }
        for (const auto* code : {"service-unavailable", "service-version-mismatch", "service-disconnected"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "environment-action" && hint.at("responsible_party") == "operator" &&
                !hint.contains("retry_after_ms"), "service setup must not be diagnosed as an engine defect");
        }
        check(local_mcp_recovery("service-request-cancelled").at("kind") == "cancelled",
            "intentional cancellation must not request repair");
        check(local_mcp_recovery("source-snapshot-mismatch").at("kind") == "request-correction",
            "a stale follow-up needs a new same-project snapshot");
        check(local_mcp_recovery("refresh-source-budget").at("approval_required") == true,
            "resource limits must not grant automatic policy changes");
        for (const auto* code : {"invalid-project-exclusions", "unsafe-project-exclusions"}) {
            const auto hint = local_mcp_recovery(code);
            check(hint.at("kind") == "operator-review" && hint.at("next_action") == "review-project-exclusions" &&
                !hint.at("retry_same_request").get<bool>() && !hint.contains("next_tool"),
                "invalid exclusions require owner correction before another query");
        }
        for (const auto* code : {"project-updating", "route-revision-conflict", "refresh-validation-failed", "unknown"})
            check(local_mcp_recovery(code, malformed).dump().size() < 8192, "guidance exceeds its bounded surface");
        check(local_mcp_recovery("source-read-document-only").at("next_action") == "read-authorized-document-directly",
            "document evidence must not request index repair");
        const auto unbound = local_mcp_recovery("source-read-unknown-file");
        check(unbound.at("kind") == "request-correction" && unbound.at("file_existence_assessed") == false &&
              unbound.at("retry_same_request") == false, "unbound file is not evidence of a missing file");
        check(local_mcp_recovery("source-read-snapshot-mismatch").at("fresh_snapshot_required") == true,
            "Core snapshot mismatches need same-project query recovery");
        const auto help = local_mcp_help();
        check(help.at("ok") == true && help.at("schema_version") == "shin.mcp-help.v1" &&
            help.at("scope") == "static-guidance" && help.at("readiness_assessed") == false &&
            help.at("automatic_upload") == false && !help.contains("projects"), "help must be static and unscoped");
        check(local_mcp_help("source-observation-failed").at("recovery").at("cause_status") == "unconfirmed",
            "help must use the recovery classifier");
        refused("invalid-arguments", [&] { (void)local_mcp_help("bad code with secrets"); });
        Fixture f;
        const auto a = f.root("a"), b = f.root(fs::path(u8"\u043f\u0440\u043e\u0435\u043a\u0442")), denied = f.root("denied");
        LocalMcpScope scopes(f.home, {a, b});
        const auto catalog = scopes.catalog();
        check(catalog.at("projects").size() == 2 && catalog.at("readiness_assessed") == false, "catalog scope");
        const auto pa = catalog.at("projects")[0].at("project").get<std::string>();
        const auto pb = catalog.at("projects")[1].at("project").get<std::string>();
        check(pa != pb && catalog.at("projects")[0].at("name") == catalog.at("projects")[1].at("name"), "labels conflated identities");
        const LocalMcpScope reopened(f.home, {b, a});
        check(reopened.select(pa).root == a && reopened.select(pb).root == b, "selectors changed on reconnect/order");
        refused("mcp-project-denied", [&] { (void)scopes.select(denied.string()); });
        refused("invalid-arguments", [&] { LocalMcpScope empty(f.home, {fs::path(), a}); });
        refused("invalid-arguments", [&] { LocalMcpScope duplicate(f.home, {a, a / "."}); });
        refused("invalid-arguments", [&] { LocalMcpScope excessive(f.home, std::vector<fs::path>(17, a)); });
        // Even identical native snapshots must not turn a foreign receipt into
        // a valid continuation for another project.
        const auto snapshot = std::string("fnv1a64:0123456789abcdef");
        const auto sa = scopes.snapshot(pa, snapshot), sb = scopes.snapshot(pb, snapshot);
        check(sa != sb && scopes.native_snapshot(pa, sa) == snapshot, "snapshot scoping");
        scopes.verify_comparison({pa, pb});
        refused("mcp-project-denied", [&] { scopes.verify_comparison({pa, "missing", pb}); });
        refused("mcp-snapshot-invalid", [&] { (void)scopes.native_snapshot(pa, pa + "/"); });
        refused("mcp-snapshot-invalid", [&] { (void)scopes.native_snapshot(pa, pa + "/a/b"); });
        refused("mcp-snapshot-scope-mismatch", [&] { (void)scopes.native_snapshot(pb, sa); });
        refused("mcp-snapshot-scope-mismatch", [&] { (void)scopes.native_snapshot(pa, snapshot); });
        auto left = std::async(std::launch::async, [&] { for (int i=0;i<20;++i) check(scopes.select(pa).root == a, "parallel A changed"); });
        auto right = std::async(std::launch::async, [&] { for (int i=0;i<20;++i) check(scopes.select(pb).root == b, "parallel B changed"); });
        left.get(); right.get();
        const auto missing = f.base / "missing";
        const LocalMcpScope partial(f.home, {missing, b});
        const auto missing_handle = partial.catalog().at("projects")[0].at("project").get<std::string>();
        check(!partial.catalog().at("projects")[0].at("binding_active").get<bool>() && partial.select(pb).root == b,
              "unavailable startup member disabled neighbor");
        ensure_private_directory(missing, true);
        refused("project-unavailable", [&] { partial.verify(missing_handle); });
        set_local_project_lifecycle(f.workspace(a), f.binding(a), "detached");
        refused("project-detached", [&] { scopes.verify(pa); });
        const LocalMcpScope detached_start(f.home, {a, b});
        check(!detached_start.catalog().at("projects")[0].at("binding_active").get<bool>() && detached_start.select(pb).root == b, "detached startup member disabled neighbor");
        check(!scopes.catalog().at("projects")[0].at("binding_active").get<bool>() && scopes.select(pb).root == b, "detach affected neighbor");
        set_local_project_lifecycle(f.workspace(a), f.binding(a), "active");
        refused("mcp-project-changed", [&] { scopes.verify(pa); });
        refused("mcp-project-changed", [&] { scopes.verify_comparison({pb, pa}); });
        const LocalMcpScope reattached(f.home, {a, b});
        const auto fresh = reattached.catalog().at("projects")[0].at("project").get<std::string>();
        check(fresh != pa, "reattach reused revoked selector");
        refused("mcp-project-denied", [&] { (void)reattached.select(pa); });
        {
            Fixture live;
            const auto first = live.root("first"), added = live.root("added");
            const auto executable = current_executable_path();
            for (const auto* format : {"codex", "claude", "opencode", "command-code", "hermes"}) {
                const auto config = live.base / (std::string(format) + ".config");
                Json server{{"command", executable.string()}, {"args", Json::array({"--root", first.string(), "--home", live.home.string(),
                    "--client-config", config.string(), "--client-format", format})}};
                const auto save = [&] {
                    std::string content;
                    if (std::string_view(format) == "codex") content = "[mcp_servers.shin]\ncommand = " + server.at("command").dump() + "\nargs = " + server.at("args").dump() + "\n";
                    else if (std::string_view(format) == "opencode") {
                        auto command = server.at("args"); command.insert(command.begin(), server.at("command"));
                        content = Json{{"mcp", {{"shin", {{"type", "local"}, {"command", command}}}}}}.dump();
                    } else content = Json{{std::string_view(format) == "hermes" ? "mcp_servers" : "mcpServers", {{"shin", server}}}}.dump();
                    if (fs::exists(config)) replace_user_config(config, read_text(config, kMaximumStateBytes, false), content, directory_identity(config.parent_path()));
                    else write_private_archive(config, content);
                };
                save();
                LocalMcpScope dynamic(live.home, {first}, executable, config, format);
                const auto handle = dynamic.catalog().at("projects")[0].at("project").get<std::string>();
                server["args"].push_back("--root"); server["args"].push_back(added.string()); save();
                check(dynamic.catalog().at("projects").size() == 2 && dynamic.select(handle).root == first, "live addition replaced continuing grant");
                const auto valid = server;
                for (int mutation = 0; mutation < 4; ++mutation) {
                    server = valid;
                    if (mutation == 0) server["command"] = (live.base / "foreign-executable").string();
                    if (mutation == 1) server["args"][5] = (live.base / "other-agent.config").string();
                    if (mutation == 2) server["args"][7] = "unknown-client";
                    if (mutation == 3) { server["args"].push_back("--root"); server["args"].push_back(first.string()); }
                    save();
                    refused("client-access-unavailable", [&] { dynamic.catalog(); });
                }
                server = valid; save();
                auto foreign = server; server["args"][3] = (live.base / "foreign-home").string(); save();
                refused("client-access-unavailable", [&] { dynamic.verify(handle); });
                server = foreign; save();
                const auto renewed = dynamic.catalog().at("projects")[0].at("project").get<std::string>();
                check(renewed != handle, "unverifiable access reused revoked selector");
                refused("mcp-project-denied", [&] { dynamic.select(handle); });
                // Directory replacement must remain blocked despite a readable config.
                fs::rename(first, first.parent_path() / "previous"); ensure_private_directory(first, true);
                refused("binding-identity-changed", [&] { dynamic.verify(renewed); });
                fs::remove(first); fs::rename(first.parent_path() / "previous", first);
                const auto original = read_text(config, kMaximumStateBytes, false);
                replace_user_config(config, original, "invalid-private-settings", directory_identity(config.parent_path()));
                try { dynamic.catalog(); throw std::runtime_error("malformed live settings admitted"); }
                catch (const Error& error) { check(std::string(error.what()).find("invalid-private-settings") == std::string::npos, "settings leaked into error"); }
                replace_user_config(config, "invalid-private-settings", original, directory_identity(config.parent_path()));
                check(dynamic.catalog().at("projects").size() == 2, "live catalog failed recovery after settings repair");
                const auto linked = live.base / (std::string(format) + ".linked");
                fs::create_hard_link(config, linked);
                refused("unsafe-file", [&] { dynamic.catalog(); });
                fs::remove(linked);
#ifndef _WIN32
                fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_write);
                refused("unsafe-file", [&] { dynamic.catalog(); });
                fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write);
#endif
                check(dynamic.catalog().at("projects").size() == 2, "safe access did not recover after metadata review");
            }
        }
        // OS path replacement cannot be adopted by an existing connection.
        fs::rename(b, b.parent_path() / "previous");
        ensure_private_directory(b, true);
        refused("binding-identity-changed", [&] { scopes.verify(pb); });
        std::cout << "MCP explicit scope, parallel isolation, snapshots, lifecycle and replacement passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
