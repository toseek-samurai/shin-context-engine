#include "inspection_analysis.h"
#include "inspection_inputs.h"
#include "context_internal.h"
#include "generated_snapshot.h"
#include "project_files.h"
#include "session_contract.h"

namespace shin::context {
namespace {

[[noreturn]] void invalid_options() {
    throw_usage_error("invalid-inspect-view", "Use surface or contracts alone, context with symbol and optional declaration line, "
                      "or impact with 1-16 current line ranges or deletion markers.");
}

bool valid_line(const Json& line) {
    return line.is_number_integer() && line.get<std::uint64_t>() > 0 && line.get<std::uint64_t>() <= 1024 * 1024;
}

std::string page_cursor(const std::string& binding, std::size_t offset) {
    const auto index = std::to_string(offset);
    return "a1." + index + "." + fnv1a64(binding + ":" + index);
}

std::size_t page_offset(const std::string& binding, const std::string& cursor) {
    if (cursor.empty()) return 0;
    if (cursor.size() <= 64 && cursor.starts_with("a1.")) {
        std::size_t offset = 0;
        const auto* end = cursor.data() + cursor.size();
        auto [next, ec] = std::from_chars(cursor.data() + 3, end, offset);
        if (ec == std::errc{} && next < end && offset && page_cursor(binding, offset) == cursor) return offset;
    }
    throw_usage_error("invalid-inspect-cursor", "Repeat the same inspection, including its view and snapshot.");
}

} // namespace

void validate_inspection(const Json& analysis, const std::string& symbol) {
    if (!analysis.is_object() || !analysis.contains("view")) invalid_options();
    const auto& view = analysis.at("view");
    if (view == "context" && !symbol.empty() &&
        (analysis.size() == 1 || (analysis.size() == 2 && analysis.contains("line") &&
                                  valid_line(analysis.at("line"))))) return;
    if (!symbol.empty()) invalid_options();
    if ((view == "surface" || view == "contracts") && analysis.size() == 1) return;
    if (view == "contracts" && analysis.size() == 2 && analysis.contains("distinct_first") &&
        analysis.at("distinct_first") == true) return;
    if (view == "contracts" && analysis.size() == 2 && analysis.contains("keys") &&
        !analysis.at("keys").empty() && valid_contract_keys(analysis.at("keys"))) return;
    if (view != "impact" || analysis.size() != 2 || !analysis.contains("changes")) invalid_options();
    const auto& ranges = analysis.at("changes");
    if (!ranges.is_array() || ranges.empty() || ranges.size() > 16) invalid_options();
    for (const auto& range : ranges) {
        if (range.is_object() && range.size() == 1 && range.contains("deleted") && range.at("deleted") == true)
            continue;
        if (!range.is_object() || range.size() != 2 || !range.contains("start_line") ||
            !range.contains("end_line") || !valid_line(range.at("start_line")) ||
            !valid_line(range.at("end_line")) || range.at("start_line") > range.at("end_line")) invalid_options();
    }
}

void inspection_option(Json& analysis, std::string_view option, std::string_view value) {
    const std::string key(option.substr(2));
    if (analysis.contains(key) || value.empty() || value.size() > 2048) invalid_options();
    if (key == "view") analysis[key] = std::string(value);
    else if (key == "line") {
        int line = 0;
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), line);
        if (ec != std::errc{} || end != value.data() + value.size()) invalid_options();
        analysis[key] = line;
    } else if (key == "changes") {
        try { analysis[key] = parse_session_document(value); }
        catch (const CliError&) { invalid_options(); }
    } else invalid_options();
}

InspectionInputs::InspectionInputs(const RuntimeOptions& options, const Json& manifest)
    : bindings(options.generated_snapshot && &manifest == &options.generated_snapshot->manifest()
                   ? options.generated_snapshot->scanned_sources() : local.emplace(manifest)),
      root(options.root), reader(root) {}

bool InspectionInputs::available(const std::string& path) const {
    const auto* source = bindings.find(path);
    if (!source || opened.size() >= 16) return false;
    const auto size = source->at("bytes").get<std::uintmax_t>();
    return size <= 1024 * 1024 && size <= remaining;
}

std::string InspectionInputs::read(const std::string& path) {
    if (!available(path)) throw_usage_error("inspect-page-budget", "Source exceeds the bounded inspection window.");
    const auto& source = *bindings.find(path);
    const auto before = file_metadata(root / path);
    auto content = reader.read(path, source.at("content_hash"), 1024 * 1024);
    if (before != file_metadata(root / path) || content.size() != source.at("bytes").get<std::uintmax_t>())
        throw_file_changed_during_verification(root / path);
    opened.try_emplace(path, before);
    remaining -= content.size();
    return content;
}

// Keep a single bounded page: one row per key, then a second definition
// when it can establish ambiguity, then repeated uses in encounter order.
// The admission decision can use only this page, even for a very large file.
void InspectionRows::add_contract_site(Json item) {
    ++total;
    const auto same = [&](const auto& row) {
        return row.at("protocol") == item.at("protocol") && row.at("role") == item.at("role") &&
               row.at("name") == item.at("name");
    };
    using Difference = Json::difference_type;
    const auto first_end = items.begin() + static_cast<Difference>(first_sites);
    std::size_t slot;
    if (std::none_of(items.begin(), first_end, same)) {
        if (first_sites == page_limit) return;
        slot = first_sites++;
    } else if ((item.at("role") == "definition" || item.at("role") == "resource") &&
               priority_sites < page_limit &&
               std::none_of(first_end, items.begin() + static_cast<Difference>(priority_sites), same)) {
        slot = priority_sites;
    } else {
        if (items.size() < page_limit) items.push_back(std::move(item));
        return;
    }
    priority_sites = std::min(page_limit, priority_sites + 1);
    if (items.size() == page_limit) items.erase(items.end() - 1);
    items.insert(items.begin() + static_cast<Difference>(slot), std::move(item));
}

void InspectionRows::add(Json item) {
    if (contract_keys) {
        // Both explicit files and discovery reserve page slots for compatible
        // methods. Different verbs are bounded, optional negative evidence.
        const auto relevant = [&](const auto& key) {
            return matching_contract_sites(key, item);
        };
        if (std::none_of(contract_keys->begin(), contract_keys->end(), relevant)) {
            if (item.at("protocol") == "http" && !item.value("hint", false)) {
                for (const auto& key : *contract_keys) {
                    if (key.at("protocol") == "http" && key.at("name") == item.at("name") &&
                        key.at("role") != item.at("role")) {
                        other_http_methods.emplace(item.at("name").get<std::string>(), item.at("role").get<std::string>());
                        break;
                    }
                }
            }
            return;
        }
        if (!contract_path.empty()) item["path"] = contract_path;
    }
    if ((distinct_first || contract_keys) && item.at("protocol") != "http")
        return add_contract_site(std::move(item));
    if (total++ < offset || items.size() >= page_limit) return;
    items.push_back(std::move(item));
}

namespace {

Json finish_inspection(const InspectionInputs& files, InspectionRows& rows, const std::string& snapshot,
                       const std::string& path, const Json& analysis, const std::string& binding) {
    if (rows.offset && rows.offset >= rows.total)
        throw_usage_error("invalid-inspect-cursor", "This page is outside the inspection.");
    Json result = make_result_document("shin.file-inspection.v1", "inspect", true);
    result.update({{"root", files.root.generic_string()}, {"path", path}, {"snapshot_id", snapshot},
                   {"verification_paths", Json::array()}, {"analysis", std::move(rows.summary)}});
    for (const auto& [file, before] : files.opened) {
        if (profile_path_contains_symlink(files.root, file) || file_metadata(files.root / file) != before)
            throw_file_changed_during_verification(files.root / file);
        result["verification_paths"].push_back({{"path", file}});
    }
    auto& out = result["analysis"];
    out.update({{"view", analysis.at("view")}, {"exhaustive", false}, {"gaps", rows.gaps},
                {"offset", rows.offset}, {"observed", rows.total}, {"items", std::move(rows.items)}});
    auto& items = out["items"];
    for (;;) {
        const auto next = rows.offset + items.size();
        out["remaining"] = rows.total - next;
        out["next_cursor"] = !binding.empty() && next < rows.total ? Json(page_cursor(binding, next)) : Json(nullptr);
        // Leave room for the client's snapshot and workspace envelope.
        if (out.dump(0).size() <= 6144 && result.dump(2).size() + 1 <= 64 * 1024) break;
        if (items.size() <= 1) throw_usage_error("inspect-page-budget", "A single analysis item exceeds the inspection budget.");
        items.erase(items.size() - 1);
    }
    if (!rows.other_http_methods.empty()) {
        out["other_http_methods"] = rows.other_http_methods;
        if (out.dump(0).size() > 6144 || result.dump(2).size() + 1 > 64 * 1024)
            out.erase("other_http_methods");
    }
    return result;
}

} // namespace

Json inspect_analysis(const RuntimeOptions& options, const Json& manifest, const std::string& snapshot,
                      const std::string& path, const std::string& symbol, const std::string& cursor,
                      const Json& analysis) {
    const bool comparison = analysis.contains("keys") || analysis.contains("distinct_first");
    if (comparison && !cursor.empty())
        throw_usage_error("invalid-inspect-cursor", "Page each file separately without the comparison filter.");
    const auto binding = comparison ? std::string{} :
        Json::array({options.root.generic_string(), snapshot, path, symbol, analysis}).dump();
    InspectionRows rows;
    rows.offset = page_offset(binding, cursor);
    InspectionInputs files(options, manifest);
    if (!files.bindings.contains(path))
        throw_usage_error("source-read-unknown-file", "Inspection requires a scanned file from the current snapshot.");
    if (analysis.at("view") == "surface") inspect_script_surface(files, path, rows);
    else if (analysis.at("view") == "contracts") {
        rows.distinct_first = analysis.contains("distinct_first");
        if (rows.distinct_first) rows.summary["selection"] = "distinct-contracts-first";
        if (analysis.contains("keys")) rows.contract_keys = &analysis.at("keys");
        inspect_contracts(files, path, rows);
    }
    else inspect_symbols(options, files, path, symbol, analysis, rows);
    return finish_inspection(files, rows, snapshot, path, analysis, binding);
}

Json inspect_contract_candidates(const RuntimeOptions& options, const Json& manifest, const std::string& snapshot,
                                 const Json& analysis, const std::vector<std::string>& paths, bool truncated) {
    InspectionInputs files(options, manifest);
    InspectionRows rows;
    rows.contract_keys = &analysis.at("keys");
    for (const auto& path : paths) {
        if (!files.bindings.contains(path))
            throw_index_error("source-read-invalid-binding", "Unbound contract candidate.", false);
        if (!files.available(path) || Json(path).dump().size() > 1800) {
            rows.gaps.emplace("contract-file-budget");
            truncated = true;
            continue;
        }
        rows.contract_path = path;
        inspect_contracts(files, path, rows);
    }
    rows.summary = {{"scope", "indexed-contract-candidates"}, {"files_checked", files.opened.size()},
                    {"candidates_truncated", truncated}, {"runtime_verified", false}};
    return finish_inspection(files, rows, snapshot, {}, analysis, {});
}

} // namespace shin::context
