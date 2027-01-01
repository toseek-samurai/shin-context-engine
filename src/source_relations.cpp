#include "context_internal.h"
#include "generated_snapshot.h"
#include "generated_row_decoder.h"
#include "project_files.h"
#include "source_relations.h"
#include <utility>

namespace shin::context {
namespace {

constexpr std::size_t kMaxRelationInputs = 200000;
constexpr std::uintmax_t kMaxGraphBytes = 64U * 1024U * 1024U;
constexpr std::string_view kCSharpMember = "member:cs:";
constexpr std::string_view kCSharpReceiver = "member:cs-receiver:";

// Only imported Java receivers provide both a qualified owner and the
// invocation arity. Keep the ordinary symbol ambiguous for all other uses.
struct JavaOverloads {
    std::string_view path;
    std::map<int, const SourceBinding*> methods;
    bool uncertain = false;

    void add(const SourceBinding& method) {
        if (path.empty()) path = method.declaration_path;
        if (method.member_arity <= 0 || method.declaration_path != path) uncertain = true;
        if (uncertain) return;
        auto [at, unique] = methods.emplace(method.member_arity, &method);
        if (!unique) at->second = nullptr;
    }
};

struct CSharpType {
    const SourceBinding* declaration;
    int flags;
    bool ambiguous = false;
};
using CSharpTypes = std::map<std::string_view, CSharpType, std::less<>>;

const CSharpType* csharp_receiver(const CSharpTypes& types, std::string_view scope,
                                 const std::vector<std::string>& imports) {
    scope.remove_prefix(kCSharpReceiver.size());
    const auto separator = scope.find(':');
    const auto spelling = scope.substr(separator + 1);
    auto enclosing = scope.substr(0, separator);
    const CSharpType* result = nullptr;
    bool ambiguous = false;
    const auto consider = [&](std::string_view name) {
        const auto found = types.find(name);
        if (found == types.end() || result == &found->second) return;
        ambiguous |= result != nullptr || found->second.ambiguous;
        result = &found->second;
    };
    const auto qualified = [&](std::string_view ns) {
        consider(ns.empty() ? std::string(spelling) : std::string(ns) + "." + std::string(spelling));
    };
    for (;;) {
        qualified(enclosing);
        if (enclosing.empty()) break;
        const auto dot = enclosing.rfind('.');
        enclosing = enclosing.substr(0, dot == enclosing.npos ? 0 : dot);
    }
    // First entry is the file namespace, handled with its enclosing scopes above.
    for (std::size_t i = 1; !ambiguous && i < imports.size(); ++i) qualified(imports[i]);
    return ambiguous ? nullptr : result;
}

bool relative_source_path(const std::string& path) {
    if (path.empty() || project_path_too_long(path) || path.find('\\') != std::string::npos ||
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
    if (project_path_too_long(link.path) || link.target.size() > 4096 || project_path_too_long(link.resolved_path) ||
        link.text.size() > 4096 || link.line < 1) {
        throw CliError("source-relations-limit", "resource", "Source relation fields exceed their bounded contract.",
                       1, false, "Narrow or correct the source relation target before publication.");
    }
}

// Conservative upper bound for links_jsonl, including field names, decimal
// positions, delimiters and worst-case JSON escaping of every variable byte.
constexpr std::size_t link_envelope = 384;
std::size_t link_budget(const LinkRow& row) {
    return link_envelope + 6 * (row.path.size() + row.kind.size() + row.text.size() + row.target.size() +
        row.status.size() + row.resolved_path.size() + row.target_range_origin.size() +
        row.source_symbol.size() + row.resolution_reason.size() + row.target_class.size());
}

// A call through this or an implicit receiver was bound inside the class.
// Keep compact slots until all mandatory, cross-file work has been charged.
void append_local_calls(const std::vector<SourceRelationInputs>& inputs, std::size_t used,
                        std::span<const LinkRow> documents, const std::set<std::string>& indexed_paths,
                        std::vector<LinkRow>& links) {
    if (documents.size() >= kMaxRelationInputs - used) return;
    std::vector<const SourceRelationInputs*> pending;
    for (const auto& input : inputs)
        if (!input.java_calls.empty()) pending.push_back(&input);
    if (pending.empty()) return;
    auto rows = kMaxRelationInputs - used - documents.size();
    std::size_t bytes = kMaxGraphBytes;
    for (const auto& row : documents) bytes -= std::min(bytes, link_budget(row));
    for (const auto& row : links) bytes -= std::min(bytes, link_budget(row));

    // Visit one site per file per pass. No fixed per-file quota: a busy
    // class can use all remaining room once the shorter lists are done.
    for (std::size_t i = 0; !pending.empty(); ++i) {
        std::size_t next = 0;
        for (const auto* input : pending) {
            if (!rows || bytes < link_envelope) return;
            const auto& site = input->java_calls[i];
            const auto& target = input->bindings.at(static_cast<std::size_t>(site.target) - 1);
            const auto& path = target.declaration_path;
            if (!indexed_paths.contains(path) || !target.scope.starts_with("member:java:") ||
                target.range_origin != "syntax-declaration" || target.line < 1 || target.end_line < target.line)
                throw std::logic_error("Invalid local Java declaration.");
            LinkRow edge{path, site.deferred ? "source-deferred-call" : "source-call", target.symbol, target.symbol, "resolved", path,
                         site.line, target.line, target.end_line, target.range_origin};
            edge.target_class = target.scope.substr(target.scope.find_last_of(":.") + 1);
            if (site.caller) {
                const auto& owner = input->bindings.at(static_cast<std::size_t>(site.caller) - 1);
                if (owner.declaration_path != path || owner.scope != target.scope ||
                    owner.line > site.line || site.line > owner.end_line)
                    throw std::logic_error("Invalid local Java caller.");
                edge.source_symbol = owner.symbol;
                edge.source_start_line = owner.line;
            }
            const auto cost = link_budget(edge);
            if (cost > bytes) continue;
            bytes -= cost;
            --rows;
            links.push_back(std::move(edge));
            if (i + 1 < input->java_calls.size()) pending[next++] = input;
        }
        pending.resize(next);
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
    return kind == "source-call" || kind == "source-deferred-call" || kind == "source-jsx" || kind == "source-construct" ||
        function_reference_kind(kind);
}

bool named_source_relation_kind(std::string_view kind) noexcept {
    return kind == "source-reference" || kind == "source-import" || script_site_kind(kind) ||
        kind == "source-module" || kind == "source-dependency" || kind == "source-implements" ||
        kind == "source-handler" || kind == "source-member" || kind == "source-workflow-predecessor" ||
        kind == "source-resource-binding";
}

bool test_or_example(std::string_view path) {
    for (const auto part : {"test/", "tests/", "e2e/", "__tests__/", "examples/", "demo/", "stories/"})
        if (path.starts_with(part) || path.find(std::string("/") + part) != path.npos) return true;
    const auto file = path.substr(path.rfind('/') + 1);
    return file.find(".spec.") != file.npos || file.find(".test.") != file.npos ||
        file.find(".stories.") != file.npos || file.ends_with("Test.java") || file.ends_with("Tests.java") ||
        file.ends_with("Tests.cs") || file.ends_with("Test.cs") || file.ends_with("_test.py") ||
        (file.starts_with("test_") && file.ends_with(".py"));
}

bool jsx_usage_site(const GraphLink& link) noexcept {
    const auto& path = link.path;
    return link.kind == "source-jsx" && link.target_start_line > 0 &&
           !path.ends_with(".test.tsx") && !path.ends_with(".spec.tsx") &&
           !path.ends_with(".test.jsx") && !path.ends_with(".spec.jsx");
}

std::vector<LinkRow> resolve_source_relations(std::vector<SourceRelationInputs> inputs,
                                             const std::set<std::string>& indexed_paths,
                                             std::span<const LinkRow> documents) {
    // Bindings and namespaces stay pinned through the join. Consume direct
    // edges and references as their last readers finish. An ambiguous key
    // still cannot nominate a declaration.
    using Key = std::pair<std::string_view, std::string_view>;
    std::map<Key, const SourceBinding*> bindings;
    std::map<Key, JavaOverloads> java_overloads;
    CSharpTypes csharp_types;
    std::map<std::string_view, std::string_view> namespaces;
    std::vector<LinkRow> links;
    std::size_t input_count = 0;
    std::set<Key> imported_symbols;
    std::set<std::string_view> csharp_receiver_members;
    const auto local_symbol = [](std::string_view scope) {
        return scope.starts_with(kPythonSymbolScope) || scope.starts_with(kScriptExportScope) || scope.starts_with(kScriptLocalScope) ||
               scope.starts_with("member:") || scope.starts_with("retool-workflow-uuid:") || scope == "retool-resource-uuid";
    };
    for (const SourceRelationInputs& input : inputs) {
        input_count += input.direct.size() + input.references.size() + input.imports.size();
        require_relation_budget(input_count);
        for (const auto& reference : input.references) {
            if (local_symbol(reference.scope))
                imported_symbols.emplace(reference.scope, reference.target_symbol);
            if (reference.scope.starts_with(kCSharpReceiver) && reference.member_arity)
                csharp_receiver_members.insert(reference.target_symbol);
        }
    }
    // The generation merges its document prefix after relation deduplication.
    // Leave room to prepend it without allocating a second large edge array.
    links.reserve(input_count + std::min(documents.size(), kMaxRelationInputs - input_count));
    // Repeated imports can share a verified target from the immutable
    // indexed set. A collision or a new spelling requires a fresh check.
    std::array<std::string_view, 2048> targets{};
    const auto target_valid = [&](const std::string& path) {
        if (path.empty() || project_path_too_long(path)) return false;
        auto& slot = targets[std::hash<std::string_view>{}(path) % targets.size()];
        if (slot == path) return true;
        const auto found = indexed_paths.find(path);
        if (found == indexed_paths.end() || !relative_source_path(*found)) return false;
        slot = *found;
        return true;
    };
    for (auto& input : inputs) {
        for (const SourceBinding& binding : input.bindings) {
            if (binding.scope == "csharp-type") {
                require_relation_budget(++input_count);
                if (!indexed_paths.contains(binding.declaration_path)) continue;
                const auto [at, fresh] = csharp_types.try_emplace(binding.symbol,
                    CSharpType{&binding, binding.csharp_type_flags});
                if (!fresh) {
                    at->second.ambiguous |= !(at->second.flags & binding.csharp_type_flags & csharp_partial);
                    at->second.flags |= binding.csharp_type_flags;
                }
                continue;
            }
            // Keep declaration facts for search. Only referenced module
            // exports need entries in the graph.
            if (local_symbol(binding.scope) &&
                !imported_symbols.contains({binding.scope, binding.symbol}) &&
                !(binding.scope.starts_with(kCSharpMember) && csharp_receiver_members.contains(binding.symbol))) continue;
            require_relation_budget(++input_count);
            if (!binding.scope.empty() && !binding.symbol.empty() &&
                indexed_paths.contains(binding.declaration_path)) {
                auto [at, unique] = bindings.emplace(Key{binding.scope, binding.symbol}, &binding);
                if (!unique) {
                    if (binding.scope.starts_with("member:java:")) {
                        auto& overloads = java_overloads[at->first];
                        if (at->second) overloads.add(*at->second);
                        overloads.add(binding);
                    }
                    at->second = nullptr;
                }
                if (binding.scope.starts_with("member:property:") && !input.namespaces.empty())
                    namespaces.emplace(binding.declaration_path, input.namespaces.front());
            }
        }
        for (LinkRow& link : input.direct) {
            require_relation_fields(link);
            if (!source_relation_kind(link.kind) || !indexed_paths.contains(link.path)) {
                throw std::logic_error("Invalid structural source relation adapter output.");
            }
            link.status = target_valid(link.resolved_path) ? "resolved" : "unresolved";
            if (link.status != "resolved") link.resolved_path.clear();
            links.push_back(std::move(link));
        }
        std::vector<LinkRow>().swap(input.direct);
    }
    // These sets borrow names from references. Drop them before releasing
    // any reference storage. The remaining lookup keys borrow bindings only.
    imported_symbols.clear();
    csharp_receiver_members.clear();
    for (auto& input : inputs) {
        std::map<std::string_view, const CSharpType*> receiver_types;
        for (const SourceReference& reference : input.references) {
            if (!indexed_paths.contains(reference.path)) continue;
            const bool cs_receiver = reference.scope.starts_with(kCSharpReceiver);
            const bool cs_method = reference.member_arity && (cs_receiver || reference.scope.starts_with(kCSharpMember));
            std::string receiver_scope;
            const CSharpType* cs_type = nullptr;
            if (cs_receiver) {
                const auto [entry, fresh] = receiver_types.try_emplace(reference.scope, nullptr);
                if (fresh) entry->second = csharp_receiver(csharp_types, reference.scope, input.namespaces);
                cs_type = entry->second;
                if (!cs_type) continue;
                if (reference.kind == "source-implements") {
                    if (cs_type->flags & csharp_interface) {
                        const auto& type = *cs_type->declaration;
                        links.push_back({reference.path, reference.kind, reference.target_symbol, type.symbol,
                            "resolved", type.declaration_path, reference.line, type.line, type.end_line, type.range_origin});
                    }
                    continue;
                }
                receiver_scope = std::string(kCSharpMember) + cs_type->declaration->symbol;
            } else if (cs_method) {
                const auto it = csharp_types.find(std::string_view(reference.scope).substr(kCSharpMember.size()));
                if (it == csharp_types.end() || it->second.ambiguous) continue;
                cs_type = &it->second;
            }
            // The indexed declaration is the static target. Inherited overload sets
            // and constructed generic types need more evidence than a member name.
            if (cs_type && (cs_type->flags & (csharp_has_bases | csharp_generic | csharp_conditional_members))) continue;
            const auto found = bindings.find({cs_receiver ? receiver_scope : reference.scope, reference.target_symbol});
            // Dependency names can designate external packages. Only a
            // matching in-project declaration is evidence of a local edge.
            if (function_reference_kind(reference.kind) &&
                (found == bindings.end() || !found->second || !found->second->function_value))
                continue;
            if (found == bindings.end() && (reference.scope.starts_with("member:") ||
                reference.kind == "source-dependency" || reference.kind == "source-implements" ||
                reference.kind == "source-resource-binding")) continue;
            std::string target;
            std::string status = "unresolved";
            const SourceBinding* selected = found == bindings.end() ? nullptr : found->second;
            if (!selected && found != bindings.end() && reference.member_arity > 0 &&
                (reference.kind == "source-call" || reference.kind == "source-deferred-call")) {
                const auto group = java_overloads.find(found->first);
                if (group != java_overloads.end() && !group->second.uncertain) {
                    const auto method = group->second.methods.find(reference.member_arity);
                    if (method != group->second.methods.end()) selected = method->second;
                }
            }
            if (selected) {
                const auto& binding = *selected;
                if (reference.member_arity && binding.member_arity != reference.member_arity) continue;
                if (reference.kind == "source-member") {
                    const auto ns = namespaces.find(binding.declaration_path);
                    if (ns == namespaces.end() || std::find(input.namespaces.begin(), input.namespaces.end(),
                                                          ns->second) == input.namespaces.end()) continue;
                }
                target = binding.payload_path.empty() ? binding.declaration_path : binding.payload_path;
                if (target_valid(target)) status = "resolved";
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
                const auto& binding = *selected;
                if (!binding.declared_name.empty()) links.back().target = binding.declared_name;
                if (binding.payload_path.empty() && binding.end_line >= binding.line && binding.line > 0) {
                    if (binding.range_origin != "rsx-opening-tag" && binding.range_origin != "syntax-declaration")
                        throw std::logic_error("Invalid structural declaration range origin.");
                    links.back().target_start_line = binding.line;
                    links.back().target_end_line = binding.end_line;
                    links.back().target_range_origin = binding.range_origin;
                    links.back().source_symbol = reference.source_symbol;
                    links.back().target_class = reference.target_class;
                    if ((reference.kind == "source-call" || reference.kind == "source-deferred-call") &&
                        (binding.scope.starts_with("member:java:") || cs_method)) {
                        const auto& key = binding.scope;
                        links.back().target_class = key.substr(key.find_last_of(":.") + 1);
                    }
                    links.back().call_resolution = cs_receiver ? CallResolution::declared_receiver : reference.call_resolution;
                    links.back().source_start_line = reference.source_start_line;
                }
            }
        }
        receiver_types.clear();
        std::vector<SourceReference>().swap(input.references);
        for (const SourceImportCandidates& import : input.imports) {
            if (!indexed_paths.contains(import.path)) continue;
            std::set<std::string> matched;
            for (const std::string& candidate : import.candidates) {
                if (target_valid(candidate)) matched.insert(candidate);
            }
            const std::string status = matched.empty() ? "unresolved" : matched.size() == 1 ? "resolved" : "ambiguous";
            links.push_back({import.path, "source-import", import.target, import.target, status,
                             matched.size() == 1 ? *matched.begin() : "", import.line});
        }
        std::vector<SourceImportCandidates>().swap(input.imports);
    }
    append_local_calls(inputs, input_count, documents, indexed_paths, links);
    for (const LinkRow& link : links) require_relation_fields(link);
    const auto key = [](const LinkRow& row) {
        return std::tie(row.path, row.line, row.kind, row.target, row.status, row.resolved_path,
                        row.source_symbol, row.source_start_line, row.resolution_reason,
                        row.target_class, row.target_start_line, row.target_end_line, row.call_resolution);
    };
    std::sort(links.begin(), links.end(), [&](const LinkRow& a, const LinkRow& b) { return key(a) < key(b); });
    links.erase(std::unique(links.begin(), links.end(), [&](const LinkRow& a, const LinkRow& b) {
        return key(a) == key(b);
    }), links.end());
    return links;
}

// Before call vertices exist, the two vacant ID slots thread file edges
// backwards in input order. Drain both chains before assigning vertex IDs.
// This needs no per-file vector, second path lookup or edge-sized scratch.
class FileEdgeBuilder {
public:
    void append(GraphLink& edge, std::uint32_t id, FileEdges& out, FileEdges& in) {
        edge.owner = std::exchange(out.tail_, id);
        edge.destination = std::exchange(in.tail_, id);
        ++out.count_;
        ++in.count_;
        ++connected_;
    }

    void finish(SourceGraph& graph) const {
        graph.file_edges.resize(connected_ * 2);
        auto* next = graph.file_edges.data();
        const auto drain = [&](auto& paths, std::uint32_t GraphLink::*slot) {
            for (auto& [path, list] : paths) {
                list.first_ = next;
                next += list.count_;
                auto* cursor = next;
                auto id = std::exchange(list.tail_, GraphLink::absent);
                while (id != GraphLink::absent) {
                    *--cursor = id;
                    id = std::exchange(graph.links[id].*slot, GraphLink::absent);
                }
            }
        };
        drain(graph.incoming, &GraphLink::destination);
        drain(graph.outgoing, &GraphLink::owner);
    }

private:
    std::size_t connected_ = 0;
};

namespace {
enum class LinkText { retain, discard };

// Merge the two existing sorted indexes. Equal declaration keys get the
// same ID whether they appear as callers, callees or both. A leaf owns
// an empty range. No third name table or sort is needed.
void index_call_vertices(SourceGraph& graph) {
    const auto caller = [&](std::size_t i) {
        const auto& row = graph.links[graph.calls_by_owner[i]];
        return std::tie(row.source_symbol, row.path, row.source_start_line);
    };
    const auto callee = [&](std::size_t i) {
        const auto& row = graph.links[graph.named_callers[i]];
        return std::tie(row.target, row.resolved_path, row.target_start_line);
    };
    static_assert(2 * kMaxRelationInputs < GraphLink::absent);
    const auto out = graph.calls_by_owner.size(), in = graph.named_callers.size();
    std::size_t i = 0, j = 0;
    while (i < out || j < in) {
        const auto key = j == in || (i < out && caller(i) < callee(j)) ? caller(i) : callee(j);
        const auto vertex = static_cast<std::uint32_t>(graph.call_offsets.size());
        graph.call_offsets.push_back(static_cast<std::uint32_t>(i));
        while (i < out && caller(i) == key)
            graph.links[graph.calls_by_owner[i++]].owner = vertex;
        while (j < in && callee(j) == key) {
            auto& row = graph.links[graph.named_callers[j++]];
            // Only direct calls to observed declarations establish a hop.
            if (row.kind == "source-call" && row.status == "resolved" && row.source_start_line > 0 &&
                row.target_start_line > 0 && row.resolution.range_origin == "syntax-declaration")
                row.destination = vertex;
        }
    }
    graph.call_offsets.push_back(static_cast<std::uint32_t>(out));
    graph.call_offsets.shrink_to_fit();
}

SourceGraph read_graph(const RuntimeOptions& options, LinkText text) {
    const fs::path path = options.out_root / kGeneratedDir / "links.jsonl";
    SourceGraph graph;
    FileEdgeBuilder files;
    // Rows normally arrive in source order, with runs of same-file calls.
    // Only reuse an exact, already validated map key. Unsorted input and
    // disconnected rows still go through the ordinary validation path.
    auto last_out = graph.outgoing.end();
    auto last_in = graph.incoming.end();
    const auto lookup = [](auto& paths, auto last, const std::string& key) {
        if (last != paths.end() && last->first == key) return std::pair{last, true};
        const auto pos = paths.lower_bound(key);
        return std::pair{pos, pos != paths.end() && pos->first == key};
    };
    const auto& empty = *graph.relation_labels.emplace().first;
    // Bounded construction scratch. Collisions only lose sharing, never
    // identity. No hash table survives on the resident reader.
    std::array<const std::string*, 2048> spellings{};
    const auto spelling = [&](std::string& value) -> const std::string& {
        if (value.empty()) return empty;
        auto& slot = spellings[std::hash<std::string_view>{}(value) % spellings.size()];
        if (!slot || *slot != value) slot = &graph.relation_strings.emplace_back(std::move(value));
        return *slot;
    };
    const auto label = [&](std::string& value) -> const std::string& {
        // Kind and status also occur on document links. Preserve unknown
        // spellings without growing a dictionary with every distinct value.
        constexpr std::size_t shared_limit = 64;
        if (graph.relation_labels.size() < shared_limit)
            return *graph.relation_labels.insert(std::move(value)).first;
        const auto it = graph.relation_labels.find(value);
        if (it != graph.relation_labels.end()) return *it;
        return graph.relation_strings.emplace_back(std::move(value));
    };
    const auto resolution = [&](LinkRow& row) -> const GraphResolution& {
        // Runs of calls usually share all four fields. Reuse the record
        // only on an exact match, including receiver and dispatch kind.
        if (!graph.links.empty()) {
            const auto& prior = graph.links.back().resolution;
            if (prior.key() == std::tie(row.call_resolution, row.target_range_origin,
                                        row.resolution_reason, row.target_class)) return prior;
        }
        return *graph.resolutions.insert({label(row.target_range_origin), label(row.resolution_reason),
                                          std::move(row.target_class), row.call_resolution}).first;
    };
    auto append = [&](std::string_view line) {
        require_relation_budget(graph.links.size() + 1);
        LinkRow link = decode_generated_link_row(line);
        if (source_relation_kind(link.kind) &&
            (link.line < 1 || project_path_too_long(link.path) || link.target.size() > 4096 ||
             link.text.size() > 4096 || project_path_too_long(link.resolved_path))) {
            throw_index_error("index-corrupt", "Generated relation has an invalid path or line bound.");
        }
        static_assert(kMaxRelationInputs <= UINT32_MAX);
        const auto index = static_cast<std::uint32_t>(graph.links.size());
        // Keys already in either adjacency map were validated byte for byte
        // in this publication. Avoid normalizing a popular target per caller.
        const std::string* source = nullptr;
        const std::string* destination = nullptr;
        if (link.line >= 1 && (link.status == "resolved" || link.status == "ok")) {
            const auto [out, known_source] = lookup(graph.outgoing, last_out, link.path);
            const auto [in, known_target] = lookup(graph.incoming, last_in, link.resolved_path);
            if ((known_source || relative_source_path(link.path)) &&
                (known_target || relative_source_path(link.resolved_path))) {
                last_out = known_source ? out : graph.outgoing.try_emplace(out, link.path);
                last_in = known_target ? in : graph.incoming.try_emplace(in, link.resolved_path);
                source = &last_out->first;
                destination = &last_in->first;
            }
        }
        const bool connected = source != nullptr;
        if (!connected) {
            if (source_relation_kind(link.kind)) ++graph.unresolved;
            source = &*graph.disconnected_paths.insert(std::move(link.path)).first;
            destination = &*graph.disconnected_paths.insert(std::move(link.resolved_path)).first;
        }
        if (!link.resolution_reason.empty()) ++graph.resolution_issues[*source][link.resolution_reason];
        // The verified artifact retains the display text. Resident queries
        // use only locators and typed targets, so discard it one row at a time.
        const auto& display = text == LinkText::retain && !link.text.empty()
            ? graph.relation_strings.emplace_back(std::move(link.text)) : empty;
        const auto& kind = !graph.links.empty() && graph.links.back().kind == link.kind
            ? graph.links.back().kind : label(link.kind);
        const auto& status = !graph.links.empty() && graph.links.back().status == link.status
            ? graph.links.back().status : label(link.status);
        graph.links.push_back({*source, kind, display, spelling(link.target),
            status, *destination, spelling(link.source_symbol), resolution(link),
            link.line, link.target_start_line, link.target_end_line, link.source_start_line});
        auto& edge = graph.links.back();
        if (connected) files.append(edge, index, last_out->second, last_in->second);
        if (!edge.source_symbol.empty() && (edge.kind == "source-call" || edge.kind == "source-construct"))
            graph.calls_by_owner.push_back(index);
        if (connected && !edge.source_symbol.empty() &&
            (edge.kind == "source-call" || jsx_usage_site(edge) || edge.kind == "source-construct")) {
            graph.named_callers.push_back(index);
        }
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
            else graph.skipped_blank_row = true;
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
    files.finish(graph);
    // Keep consumer order stable within a declaration, independent of
    // the order used by file inspection and its pagination cursors.
    std::sort(graph.named_callers.begin(), graph.named_callers.end(), [&](auto a, auto b) {
        const auto& left = graph.links[a];
        const auto& right = graph.links[b];
        return std::tie(left.target, left.resolved_path, left.target_start_line, a) <
               std::tie(right.target, right.resolved_path, right.target_start_line, b);
    });
    std::sort(graph.calls_by_owner.begin(), graph.calls_by_owner.end(), [&](auto a, auto b) {
        const auto& left = graph.links[a];
        const auto& right = graph.links[b];
        return std::tie(left.source_symbol, left.path, left.source_start_line, a) <
               std::tie(right.source_symbol, right.path, right.source_start_line, b);
    });
    index_call_vertices(graph);
    return graph;
}

} // namespace

bool SourceGraph::unique_call_owner(std::string_view name, std::string_view path, int line) const {
    auto it = std::lower_bound(calls_by_owner.begin(), calls_by_owner.end(), name,
        [&](auto id, auto key) { return links[id].source_symbol < key; });
    std::size_t count = 0;
    for (; it != calls_by_owner.end(); ++it) {
        const auto& edge = links[*it];
        if (edge.source_symbol != name) break;
        if (++count > 512 || edge.path != path || edge.source_start_line != line || edge.status != "resolved")
            return false;
    }
    return count != 0;
}

SourceGraph load_source_graph(const RuntimeOptions& options) {
    return read_graph(options, LinkText::retain);
}

std::shared_ptr<const SourceGraph> reader_source_graph(const RuntimeOptions& options) {
    const auto& snapshot = options.generated_snapshot;
    if (!snapshot || snapshot->options().out_root != options.out_root)
        return std::make_shared<const SourceGraph>(load_source_graph(options));
    std::call_once(snapshot->graph_once_, [&] {
        snapshot->graph_ = std::make_shared<const SourceGraph>(read_graph(options, LinkText::discard));
    });
    return snapshot->graph_;
}

}  // namespace shin::context
