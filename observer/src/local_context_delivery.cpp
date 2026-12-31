#include "local_context_delivery.h"
#include "shin/observer/local_project.h"
#include "source_view.h"
#include "context_internal.h"

#include <algorithm>

namespace shin::observer {
namespace {
enum class Usage { jsx, calls, values };
Json direct_usage(const Json& bodies, const Json& shown, Usage kind) {
    const bool values = kind == Usage::values, calls = kind == Usage::calls;
    const char* sites = values ? "function_value_sites" : calls ? "call_sites" : "jsx_reference_sites";
    Json usage = Json::array();
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& owner = bodies[i];
        if (!owner.contains(sites)) continue;
        const auto found = owner.at(sites).get<std::size_t>();
        // Count only explicit reference lines in the final delivery receipt.
        // A ranked fragment can overlap a site or contain just its import.
        std::size_t examples = 0;
        for (const auto& number : shown) {
            const auto& site = bodies.at(number.get<std::size_t>() - 1);
            const auto relation = site.value("relation_kind", "");
            const bool matches = values ? (relation == "source-callback" || relation == "source-jsx-prop")
                                        : relation == (calls ? "source-call" : "source-jsx");
            if (matches && site.at("state") == "complete" &&
                site.at("range_origin") == "declared-reference-site" && site.at("target_path") == owner.at("path") &&
                site.at("target_symbol") == owner.at("target_symbol")) ++examples;
        }
        if (examples > found) throw Error("source-view-invalid", "Usage examples exceed the observed reference count.");
        usage.push_back({{"symbol", owner.at("target_symbol")}, {"declaration_source", i + 1},
                         {"consumer_files", owner.at(values ? "function_value_files" : calls ? "caller_files" : "jsx_consumer_files")}, {"sites_found", found},
                         {"sites_shown", examples}, {"sites_omitted", found - examples}});
    }
    return usage;
}

bool has_visible_site(const Json& usage) {
    return std::any_of(usage.begin(), usage.end(), [](const Json& entry) {
        return entry.at("sites_shown").get<std::size_t>() > 0;
    });
}
} // namespace

Json source_read_selection(const LocalProjectRequest& request) {
    const bool file = request.record.empty();
    Json selection{{"schema_version", file ? "shin.source-read-request.v2" : "shin.source-read-request.v1"},
        {"snapshot_id", request.snapshot},
        {file ? "file_paths" : "record_ids", Json::array({file ? request.path : request.record})}};
    if (request.source_range.is_array()) {
        selection["file_paths"] = Json::array();
        selection["ranges"] = Json::array();
        for (const auto& item : request.source_range) {
            selection["file_paths"].push_back(item.at("path"));
            selection["ranges"].push_back(item.at("range"));
        }
    } else if (!request.source_range.is_null()) selection["range"] = request.source_range;
    return selection;
}

Json LocalContextDelivery::view_binding(const char* schema) const {
    return {{"schema_version", schema}, {"binding_key", config_.binding_key},
        {"project_id", config_.binding.at("project_id")}, {"workspace_id", config_.binding.at("workspace_id")},
        {"live_source_verified", true}};
}

void LocalContextDelivery::query(Json documents, const Json& source, const Json& scope) {
    auto projection = project_source_view(view_binding("shin.observer-source-context.v1"), 8192, &source);
    receipt_ = std::move(projection.receipt);
    const auto& context = source.at("context");
    upstream_ = context.at("omissions").size();
    const auto& bodies = context.at("bodies");
    const auto& shown = receipt_.at("shown");
    readable_ = std::any_of(shown.begin(), shown.end(), [&](const Json& number) {
        const auto& text = bodies.at(number.get<std::size_t>() - 1).at("text").get_ref<const std::string&>();
        return text.find_first_not_of(" \t\r\n") != std::string::npos;
    });
    jsx_usage_ = direct_usage(bodies, shown, Usage::jsx);
    call_usage_ = direct_usage(bodies, shown, Usage::calls);
    if (context.contains("call_ambiguity")) call_ambiguity_ = context.at("call_ambiguity");
    if (context.contains("call_path")) {
        call_path_ = context.at("call_path");
        call_path_["all_fragments_shown"] = call_path_.contains("steps") && shown.size() == bodies.size();
    }
    function_usage_ = direct_usage(bodies, shown, Usage::values);
    response_["source_context"] = std::move(projection.text);
    response_["source_scope"] = scope;
    response_["snapshot_id"] = source.at("snapshot_id");
    response_["document_context"] = std::move(documents);
    response_["answer_complete"] = false;
    response_["query_persisted"] = false;
}

void LocalContextDelivery::followup(const Json& source, const Json& selection) {
    if (response_.at("command") == "inspect") {
        response_["source_inventory"] = parse_json(project_source_view(
            view_binding("shin.observer-source-inspection.v1"), 8192, &source).text);
    } else {
        auto projection = project_source_view(view_binding("shin.observer-source-read.v1"), 32768, &source);
        if (source.contains("range") || selection.is_array()) {
            const auto& omissions = source.at("evidence").at("omissions");
            if (!omissions.empty() && omissions.front().at("reason") == "source-file-too-large")
                throw Error("source-read-file-budget", "The verified file exceeds the source read limit.");
            if (!omissions.empty() || !projection.receipt.at("omitted_for_view_budget").empty())
                throw Error("source-read-range-budget", "The range exceeds the response budget. Select a smaller range.");
            if (selection.is_array()) {
                const auto& bodies = source.at("evidence").at("bodies");
                if (bodies.size() != selection.size()) throw Error("source-read-span-mismatch", "Fragment count changed.");
                for (std::size_t i = 0; i < bodies.size(); ++i) {
                    const auto& row = bodies.at(i);
                    const auto& expected = selection.at(i);
                    if (row.at("path") != expected.at("path") || row.at("span_hash") != expected.at("span_hash") ||
                        row.at("source_content_hash") != expected.at("source_content_hash") ||
                        row.at("byte_start") != expected.at("range").at("byte_start") ||
                        row.at("byte_end") != expected.at("range").at("byte_end"))
                        throw Error("source-read-span-mismatch", "Read differs from the original query locator.");
                }
            }
        }
        response_["source_context"] = std::move(projection.text);
        response_["read_complete"] = projection.receipt.at("all_native_bodies_shown");
        response_["native_read_complete"] = source.at("complete");
    }
    response_["snapshot_id"] = source.at("snapshot_id");
    response_["answer_complete"] = false;
    response_["query_persisted"] = false;
}

// A delivery summary, never a model-answer or whole-repository coverage verdict.
void LocalContextDelivery::summarize(double measured_retrieval_ms) const {
    auto& result = response_;
    if (result.value("command", std::string{}) != "query" || !result.contains("document_context")) return;
    const auto documents = result.at("document_context").value("evidence", Json::array()).size();
    const bool measured = !receipt_.is_null();
    const auto shown = measured ? receipt_.at("shown").size() : 0;
    const bool partial = result.value("source_coverage", Json::object()).value("state", std::string{}) == "partial";
    const bool found = documents > 0 || readable_;
    const auto evidence = partial ? "partial" : found ? "found" : measured ? "empty" : "not-assessed";
    const auto phases = result.value("phase_ms", Json::object());
    const auto peak = shin::context::process_peak_rss_bytes();
    result["context_result"] = {{"availability", result.value("ok", false) ? "ready" : "unavailable"},
        {"evidence", evidence}, {"document_records", documents}, {"source_fragments_shown", measured ? Json(shown) : Json(nullptr)},
        {"answer_assessed", false}, {"next_action", found ? "inspect-returned-sources" : "use-authorized-direct-sources"},
        {"performance", {{"retrieval_ms", phases.value("retrieval", measured_retrieval_ms)},
            {"verification_ms", phases.value("final_verification", 0.0)},
            {"process_peak_rss_bytes", peak > 0 ? Json(peak) : Json(nullptr)},
            {"memory_scope", "reader-process-lifetime-peak-not-query-allocation"}}}};
    auto& summary = result["context_result"];
    if (!call_usage_.empty()) summary["call_usage"] = call_usage_;
    if (!call_ambiguity_.is_null()) summary["call_ambiguity"] = call_ambiguity_;
    if (!call_path_.is_null()) summary["call_path"] = call_path_;
    if (!function_usage_.empty()) summary["function_value_usage"] = function_usage_;
    if (!jsx_usage_.empty()) summary["jsx_usage"] = jsx_usage_;

    // Describe what the agent can inspect. A hit, a verified file hash or a
    // site count alone says nothing about whether the question was answered.
    if (measured) {
        const auto& omitted = receipt_.at("omitted_for_view_budget");
        if (!omitted.empty()) summary["omitted_sources"] = omitted;
        if (upstream_) summary["upstream_omissions"] = upstream_;
        if (call_path_.is_object() && call_path_.value("status", "") == "observed") {
            summary["source_basis"] = "static-reference-examples";
            summary["guidance"] = call_path_.at("all_fragments_shown") == true ?
                "Check each call line and the final declaration. A static path cannot prove execution." :
                "Read the omitted path fragments at this snapshot before relying on this static path.";
        } else if (!call_ambiguity_.is_null()) {
            summary["source_basis"] = "search-candidates";
            summary["guidance"] = "Several declarations have observed callers. Select a group by file and inspect its declaration line.";
        } else if (has_visible_site(call_usage_) || has_visible_site(function_usage_) || has_visible_site(jsx_usage_)) {
            summary["source_basis"] = "static-reference-examples";
            summary["guidance"] = "Check the shown sites and their relation kinds. Static references cannot prove execution.";
        } else if (readable_) {
            summary["source_basis"] = "search-candidates";
            summary["guidance"] = "Verify the relevant statement in TEXT. For missing context read a narrow range at this snapshot.";
        } else if (!omitted.empty()) {
            summary["source_basis"] = "locators-only";
            summary["guidance"] = "No source text fit. Read a narrow range of a relevant SOURCE at this snapshot.";
        } else {
            summary["source_basis"] = "none";
            summary["guidance"] = "No source text was shown. This cannot establish absence.";
        }
    } else {
        summary["source_basis"] = "not-assessed";
    }
    const auto readiness = result.value("background_readiness", result.value("readiness", Json::object()));
    const bool resource_warning = readiness.value("qualified_resources", Json::object())
        .value("resource_check", Json::object()).value("ok", true) == false;
    if (!result.value("quality_warning", Json()).is_null() || resource_warning) {
        summary["search_checks"] = "warning";
        summary["diagnostic_owner"] = "shin";
        summary["notice"] = "Inspect the returned evidence and omissions. Report a reproducible search miss to Shin with the original query and expected location.";
    }
}

bool LocalContextDelivery::shows_leading_source() const {
    if (receipt_.is_null()) return false;
    const auto& shown = receipt_.at("shown");
    return std::find(shown.begin(), shown.end(), 1) != shown.end();
}
} // namespace shin::observer
