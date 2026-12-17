#include "context_internal.h"
#include "generated_snapshot.h"
#include "generated_row_decoder.h"
#include "source_relations.h"

namespace shin::context {
namespace {

constexpr std::size_t kMaxRelationInputs = 200000;
constexpr std::uintmax_t kMaxGraphBytes = 64U * 1024U * 1024U;

bool relative_source_path(const std::string& path) {
    if (path.empty() || path.size() > 4096 || path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
        return false;
    }
    const fs::path value(path);
    return !value.is_absolute() && value.lexically_normal().generic_string() == path &&
           std::none_of(value.begin(), value.end(), [](const fs::path& p) { return p == ".." || p == "."; });
}

void require_relation_budget(std::size_t size) {
    if (size > kMaxRelationInputs) {
        throw CliError("source-relations-limit", "resource", "Source relation count exceeds its bounded limit.",
                       1, false, "Narrow the profile source inventory.");
    }
}

void require_relation_fields(const LinkRow& link) {
    if (link.path.size() > 4096 || link.target.size() > 4096 || link.resolved_path.size() > 4096 ||
        link.text.size() > 4096 || link.line < 1) {
        throw CliError("source-relations-limit", "resource", "Source relation fields exceed their bounded contract.",
                       1, false, "Narrow or correct the source relation target before publication.");
    }
}

}  // namespace

bool source_relation_kind(std::string_view kind) noexcept {
    return kind == "source-include" || kind == "source-payload" || named_source_relation_kind(kind);
}

bool function_reference_kind(std::string_view kind) noexcept {
    return kind == "source-callback" || kind == "source-jsx-prop";
}

bool script_site_kind(std::string_view kind) noexcept {
    return kind == "source-call" || kind == "source-jsx" || kind == "source-construct" ||
        function_reference_kind(kind);
}

bool named_source_relation_kind(std::string_view kind) noexcept {
    return kind == "source-reference" || kind == "source-import" || script_site_kind(kind) ||
        kind == "source-module" || kind == "source-dependency" || kind == "source-implements" ||
        kind == "source-handler" || kind == "source-member";
}

bool jsx_usage_site(const LinkRow& link) noexcept {
    const auto& path = link.path;
    return link.kind == "source-jsx" && link.target_start_line > 0 &&
           !path.ends_with(".test.tsx") && !path.ends_with(".spec.tsx") &&
           !path.ends_with(".test.jsx") && !path.ends_with(".spec.jsx");
}

std::vector<LinkRow> resolve_source_relations(const std::vector<SourceRelationInputs>& inputs,
                                             const std::set<std::string>& indexed_paths) {
    using Key = std::pair<std::string, std::string>;
    std::map<Key, std::vector<const SourceBinding*>> bindings;
    std::map<std::string_view, std::string_view> namespaces;
    std::vector<LinkRow> links;
    std::size_t input_count = 0;
    std::set<std::pair<std::string_view, std::string_view>> imported_symbols;
    const auto local_symbol = [](std::string_view scope) {
        return scope.starts_with(kPythonSymbolScope) || scope.starts_with(kScriptExportScope) || scope.starts_with(kScriptLocalScope) ||
               scope.starts_with("member:");
    };
    for (const SourceRelationInputs& input : inputs) {
        input_count += input.direct.size() + input.references.size() + input.imports.size();
        require_relation_budget(input_count);
        for (const auto& reference : input.references) {
            if (local_symbol(reference.scope))
                imported_symbols.emplace(reference.scope, reference.target_symbol);
        }
    }
    links.reserve(input_count);
    for (const SourceRelationInputs& input : inputs) {
        for (const SourceBinding& binding : input.bindings) {
            // Keep declaration facts for search. Only referenced module
            // exports need entries in the graph.
            if (local_symbol(binding.scope) &&
                !imported_symbols.contains({binding.scope, binding.symbol})) continue;
            require_relation_budget(++input_count);
            if (!binding.scope.empty() && !binding.symbol.empty() &&
                indexed_paths.contains(binding.declaration_path)) {
                bindings[{binding.scope, binding.symbol}].push_back(&binding);
                if (binding.scope.starts_with("member:property:") && !input.namespaces.empty())
                    namespaces.emplace(binding.declaration_path, input.namespaces.front());
            }
        }
        for (LinkRow link : input.direct) {
            require_relation_fields(link);
            if (!source_relation_kind(link.kind) || !indexed_paths.contains(link.path)) {
                throw std::logic_error("Invalid structural source relation adapter output.");
            }
            link.status = relative_source_path(link.resolved_path) && indexed_paths.contains(link.resolved_path)
                              ? "resolved" : "unresolved";
            if (link.status != "resolved") link.resolved_path.clear();
            links.push_back(std::move(link));
        }
    }
    for (const SourceRelationInputs& input : inputs) {
        for (const SourceReference& reference : input.references) {
            if (!indexed_paths.contains(reference.path)) continue;
            const auto found = bindings.find({reference.scope, reference.target_symbol});
            // Dependency names can designate external packages. Only a
            // matching in-project declaration is evidence of a local edge.
            if (function_reference_kind(reference.kind) &&
                (found == bindings.end() || found->second.size() != 1 || !found->second.front()->function_value))
                continue;
            if (found == bindings.end() && (reference.scope.starts_with("member:") ||
                reference.kind == "source-dependency" || reference.kind == "source-implements")) continue;
            std::string target;
            std::string status = "unresolved";
            if (found != bindings.end() && found->second.size() == 1) {
                const auto& binding = *found->second.front();
                if (reference.kind == "source-member") {
                    const auto ns = namespaces.find(binding.declaration_path);
                    if (ns == namespaces.end() || std::find(input.namespaces.begin(), input.namespaces.end(),
                                                          ns->second) == input.namespaces.end()) continue;
                }
                target = binding.payload_path.empty() ? binding.declaration_path : binding.payload_path;
                if (relative_source_path(target) && indexed_paths.contains(target)) status = "resolved";
            } else if (found != bindings.end()) {
                status = "ambiguous";
            }
            if (status != "resolved") target.clear();
            if (!named_source_relation_kind(reference.kind)) {
                throw std::logic_error("Invalid named source relation kind.");
            }
            links.push_back({reference.path, reference.kind, reference.target_symbol,
                             reference.target_symbol, status, std::move(target), reference.line});
            if (status == "resolved") {
                const auto& binding = *found->second.front();
                if (!binding.declared_name.empty()) links.back().target = binding.declared_name;
                if (binding.payload_path.empty() && binding.end_line >= binding.line && binding.line > 0) {
                    if (binding.range_origin != "rsx-opening-tag" && binding.range_origin != "syntax-declaration")
                        throw std::logic_error("Invalid structural declaration range origin.");
                    links.back().target_start_line = binding.line;
                    links.back().target_end_line = binding.end_line;
                    links.back().target_range_origin = binding.range_origin;
                    links.back().source_symbol = reference.source_symbol;
                    links.back().source_start_line = reference.source_start_line;
                }
            }
        }
        for (const SourceImportCandidates& import : input.imports) {
            if (!indexed_paths.contains(import.path)) continue;
            std::set<std::string> matched;
            for (const std::string& candidate : import.candidates) {
                if (relative_source_path(candidate) && indexed_paths.contains(candidate)) matched.insert(candidate);
            }
            const std::string status = matched.empty() ? "unresolved" : matched.size() == 1 ? "resolved" : "ambiguous";
            links.push_back({import.path, "source-import", import.target, import.target, status,
                             matched.size() == 1 ? *matched.begin() : "", import.line});
        }
    }
    for (const LinkRow& link : links) require_relation_fields(link);
    const auto key = [](const LinkRow& row) {
        return std::tie(row.path, row.line, row.kind, row.target, row.status, row.resolved_path,
                        row.source_symbol, row.source_start_line, row.resolution_reason);
    };
    std::sort(links.begin(), links.end(), [&](const LinkRow& a, const LinkRow& b) { return key(a) < key(b); });
    links.erase(std::unique(links.begin(), links.end(), [&](const LinkRow& a, const LinkRow& b) {
        return key(a) == key(b);
    }), links.end());
    return links;
}

SourceGraph load_source_graph(const RuntimeOptions& options) {
    const fs::path path = options.out_root / kGeneratedDir / "links.jsonl";
    SourceGraph graph;
    auto append = [&](std::string_view line) {
        require_relation_budget(graph.links.size() + 1);
        LinkRow link = decode_generated_link_row(line);
        if (source_relation_kind(link.kind) &&
            (link.line < 1 || link.path.size() > 4096 || link.target.size() > 4096 ||
             link.text.size() > 4096 || link.resolved_path.size() > 4096)) {
            throw_index_error("index-corrupt", "Generated relation has an invalid path or line bound.");
        }
        const std::size_t index = graph.links.size();
        // Keys already in either adjacency map were validated byte for byte
        // in this publication. Avoid normalizing a popular target per caller.
        bool connected = false;
        if (link.line >= 1 && (link.status == "resolved" || link.status == "ok")) {
            auto out = graph.outgoing.lower_bound(link.path);
            auto in = graph.incoming.lower_bound(link.resolved_path);
            if (((out != graph.outgoing.end() && out->first == link.path) || relative_source_path(link.path)) &&
                ((in != graph.incoming.end() && in->first == link.resolved_path) || relative_source_path(link.resolved_path))) {
                graph.outgoing.try_emplace(out, link.path)->second.push_back(index);
                graph.incoming.try_emplace(in, link.resolved_path)->second.push_back(index);
                connected = true;
            }
        }
        if (connected && !link.source_symbol.empty() &&
            (link.kind == "source-call" || jsx_usage_site(link) || link.kind == "source-construct")) {
            static_assert(kMaxRelationInputs <= UINT32_MAX);
            graph.named_callers.push_back(static_cast<std::uint32_t>(index));
        }
        if (!connected && source_relation_kind(link.kind)) ++graph.unresolved;
        if (!link.resolution_reason.empty()) ++graph.resolution_issues[link.path][link.resolution_reason];
        graph.links.push_back(std::move(link));
    };
    if (options.generated_snapshot) {
        const std::string_view bytes = options.generated_snapshot->file(path);
        if (bytes.size() > kMaxGraphBytes) {
            throw CliError("source-graph-unavailable", "index", "Source graph is unsafe, missing or exceeds 64 MiB.",
                           1, false, "Rebuild a bounded verified index.");
        }
        graph.links.reserve(std::min(kMaxRelationInputs, static_cast<std::size_t>(std::count(bytes.begin(), bytes.end(), '\n'))));
        for (std::size_t start = 0; start < bytes.size();) {
            const auto end = bytes.find('\n', start);
            const auto line = bytes.substr(start, end - start);
            if (line.find_first_not_of(" \t\r") != line.npos) append(line);
            if (end == bytes.npos) break;
            start = end + 1;
        }
    } else {
        std::error_code error;
        const auto status = fs::symlink_status(path, error);
        if (error || !fs::is_regular_file(status) || fs::is_symlink(status) ||
            fs::file_size(path, error) > kMaxGraphBytes || error) {
            throw CliError("source-graph-unavailable", "index", "Source graph is unsafe, missing or exceeds 64 MiB.",
                           1, false, "Rebuild a bounded verified index.");
        }
        for_each_jsonl_line_if_exists(path, append);
    }
    // Keep consumer order stable within a declaration, independent of
    // the order used by file inspection and its pagination cursors.
    std::sort(graph.named_callers.begin(), graph.named_callers.end(), [&](auto a, auto b) {
        const auto& left = graph.links[a];
        const auto& right = graph.links[b];
        return std::tie(left.resolved_path, left.target, a) < std::tie(right.resolved_path, right.target, b);
    });
    return graph;
}

std::shared_ptr<const SourceGraph> reader_source_graph(const RuntimeOptions& options) {
    const auto& snapshot = options.generated_snapshot;
    if (!snapshot || snapshot->options().out_root != options.out_root)
        return std::make_shared<const SourceGraph>(load_source_graph(options));
    std::call_once(snapshot->graph_once_, [&] {
        auto graph = load_source_graph(options);
        // Only locators and typed targets are consumed by resident queries.
        // The original link text remains available in the verified artifact.
        for (auto& edge : graph.links) std::string{}.swap(edge.text);
        snapshot->graph_ = std::make_shared<const SourceGraph>(std::move(graph));
    });
    return snapshot->graph_;
}

}  // namespace shin::context
