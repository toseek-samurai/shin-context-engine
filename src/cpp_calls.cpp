#include "source_relations.h"
#include "structure_syntax_detail.h"

#include <map>
#include <set>
#include <tuple>

namespace shin::context {
namespace {
constexpr char kReturnTypeSeparator = '\0';
bool c_translation_unit(std::string_view path) {
    return path.ends_with(".c") || path.ends_with(".C");
}
bool c_header(std::string_view path) {
    return path.ends_with(".h") || path.ends_with(".H");
}
}
namespace structure {
namespace {

// A C++ call is not a lookup by global spelling. Collect only direct calls
// in free function bodies. A named local lambda gets its own owner so that
// passing a callback does not establish a call from its enclosing function.
struct Body {
    std::string name;
    int line;
    std::set<std::string_view> locals;
    std::vector<CppSite> calls;
    std::set<std::string_view> shadowed{};
};

TSNode declarator_name(TSNode node) {
    for (unsigned depth = 0; depth < 12 && !ts_node_is_null(node); ++depth) {
        if (node_type(node) == "identifier") return node;
        auto nested = field(node, "declarator");
        if (ts_node_is_null(nested) && (node_type(node) == "parenthesized_declarator" ||
            node_type(node) == "reference_declarator")) nested = child(node, 0);
        node = nested;
    }
    return {};
}

// A shared header is not enough when it declares a different overload.
// Match the parameter spelling except for names and default expressions.
// Decline unfamiliar declarators rather than guessing type equivalence.
std::string parameter_types(TSNode declarator, std::string_view source) {
    const auto params = field(declarator, "parameters");
    if (ts_node_is_null(params) || ts_node_has_error(params) ||
        ts_node_end_byte(params) - ts_node_start_byte(params) > 512) return {};
    std::string result = "(";
    // An ellipsis may be anonymous in the grammar. It cannot be discarded
    // while comparing a fixed-arity declaration with a variadic one.
    if (node_text(params, source).find("...") != std::string_view::npos) return {};
    for (uint32_t i = 0; i < ts_node_named_child_count(params); ++i) {
        const auto param = child(params, i);
        if (node_type(param) != "parameter_declaration" && node_type(param) != "optional_parameter_declaration")
            return {};
        auto text = node_text(param, source);
        if (text.empty()) return {};
        const auto binding = field(param, "declarator");
        if (!ts_node_is_null(binding)) {
            const auto name = declarator_name(binding);
            if (ts_node_is_null(name) || ts_node_end_byte(name) != ts_node_end_byte(binding)) return {};
            text = text.substr(0, ts_node_start_byte(name) - ts_node_start_byte(param));
        }
        if (text.find_first_of("={}\"'") != text.npos) return {};
        const auto last = text.find_last_not_of(" \t\r\n");
        if (last == text.npos) return {};
        result.append(text.substr(0, last + 1));
        result.push_back(',');
    }
    return result + ")";
}

bool static_specifier(TSNode node, std::string_view content) {
    for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
        const auto item = child(node, i);
        if (node_type(item) == "storage_class_specifier" && node_text(item, content) == "static") return true;
    }
    return false;
}

bool header_guard(TSNode node, std::string_view content) {
    if (node_type(node) != "preproc_ifdef" || node_type(parent(node)) != "translation_unit" ||
        !node_text(node, content).starts_with("#ifndef") || !ts_node_is_null(field(node, "alternative"))) return false;
    const auto name = field(node, "name");
    auto sibling = ts_node_next_named_sibling(name);
    while (node_type(sibling) == "comment") sibling = ts_node_next_named_sibling(sibling);
    return node_type(sibling) == "preproc_def" && ts_node_is_null(field(sibling, "value")) &&
        node_text(field(sibling, "name"), content) == node_text(name, content);
}

class Calls {
public:
    Calls(const Observations& observation, bool c_file, bool header) : out(observation), c_file(c_file), header(header) {}

    void walk(TSNode node, std::string_view scope, Body* owner, unsigned depth) {
        if (exhausted || ts_node_is_null(node)) return;
        if (depth > kPathDepthLimit || ++visited > 200000) { exhausted = true; return; }
        const auto type = node_type(node);
        if (type == "ERROR" || ts_node_is_missing(node)) {
            // The grammar inserts a zero-width type at an empty default
            // initializer in a lambda. Never forgive a missing name or body.
            const auto literal = parent(node);
            const auto offset = out.content.find_first_not_of(" \t", ts_node_start_byte(node));
            if (!ts_node_is_missing(node) || type != "type_identifier" || node_type(literal) != "compound_literal_expression" ||
                node_type(parent(literal)) != "optional_parameter_declaration" ||
                offset == out.content.npos || out.content.substr(offset, 2) != "{}" ||
                offset + 2 != ts_node_end_byte(literal)) exhausted = true;
            else ++default_gaps;
            return;
        }
        if (type == "class_specifier" || type == "struct_specifier" || type == "union_specifier" ||
            type == "enum_specifier" || type == "linkage_specification") return;
        if (type == "preproc_def" || type == "preproc_function_def") {
            macros.insert(node_text(field(node, "name"), out.content));
            return;
        }
        if ((c_file || header) && (type == "preproc_if" || type == "preproc_ifdef") &&
            !(header && header_guard(node, out.content))) conditional = true;
        if (type == "namespace_definition") {
            const auto name = node_text(field(node, "name"), out.content);
            if (scope.size() + name.size() > 256) { exhausted = true; return; }
            std::string nested(scope);
            if (!name.empty()) nested += std::string(name) + "::";
            if (name.empty()) ++anonymous;
            walk(field(node, "body"), nested, nullptr, depth + 1);
            if (name.empty()) --anonymous;
            return;
        }
        if (!owner && (type == "function_definition" || type == "declaration")) {
            auto decl = field(node, "declarator");
            while (node_type(decl) == "pointer_declarator" || node_type(decl) == "reference_declarator")
                decl = cpp_inner(decl);
            const auto id = field(decl, "declarator");
            if (node_type(decl) != "function_declarator" || node_type(id) != "identifier") {
                if (c_file && type == "declaration") {
                    for (uint32_t i = 0; i < ts_node_child_count(node); ++i) {
                        const char* key = ts_node_field_name_for_child(node, i);
                        if (!key || std::string_view(key) != "declarator") continue;
                        const auto name = declarator_name(ts_node_child(node, i));
                        if (!ts_node_is_null(name)) macros.insert(node_text(name, out.content));
                    }
                }
                return;
            }
            const auto name = node_text(id, out.content);
            if (!valid(name)) return;
            if (type == "declaration") {
                emit(scope, name, (c_file || header) && static_specifier(node, out.content)
                     ? "static-prototype" : "prototype", node, nullptr, decl);
                return;
            }
            const auto body = field(node, "body");
            if (node_type(body) != "compound_statement") return;
            const auto range = node_type(parent(node)) == "template_declaration" ? parent(node) : node;
            const bool internal = anonymous != 0 || static_specifier(node, out.content);
            emit(scope, name, internal ? "static" : "definition",
                 range, nullptr, decl);
            Body function{std::string(name), line_of(range), {}, {}};
            walk(field(decl, "parameters"), scope, &function, depth + 1);
            walk(body, scope, &function, depth + 1);
            finish(function);
            return;
        }
        if (owner && type == "lambda_expression") {
            const auto init = parent(node);
            const auto var = field(init, "declarator");
            if (node_type(init) != "init_declarator" || node_type(var) != "identifier" ||
                node_type(parent(parent(init))) != "compound_statement" ||
                node_type(parent(parent(parent(init)))) != "function_definition") return;
            const auto name = node_text(var, out.content);
            if (!valid(name)) return;
            const auto capture = node_text(child(node, 0), out.content);
            if (capture != "[&]" && capture != "[=]" && capture != "[]") return;
            const auto declaration = parent(init);
            const auto header = out.content.substr(ts_node_start_byte(declaration),
                                                   ts_node_start_byte(var) - ts_node_start_byte(declaration));
            if (!header.starts_with("const auto ")) return;
            emit(scope, name, "lambda", declaration, owner);
            Body lambda{std::string(name), line_of(declaration), owner->locals, {}};
            children(node, scope, &lambda, depth);
            finish(lambda);
            return;
        }
        if (owner && type == "call_expression") {
            auto fn = field(node, "function");
            std::string_view prefix = scope;
            bool qualified = node_type(fn) == "qualified_identifier";
            if (qualified) {
                const auto full = node_text(fn, out.content);
                const auto sep = full.rfind("::");
                if (sep == full.npos || sep > 254) return;
                prefix = full.substr(0, sep + 2);
                if (prefix.starts_with("::")) prefix.remove_prefix(2);
                else if (!scope.empty() && !full.starts_with(scope)) {
                    // A relative namespace can be ambiguous. Its arguments
                    // can still contain unambiguous, unqualified calls.
                    walk(field(node, "arguments"), scope, owner, depth + 1);
                    return;
                }
                while (node_type(fn) == "qualified_identifier") fn = field(fn, "name");
            }
            if (node_type(fn) == "template_function") fn = field(fn, "name");
            const auto name = node_text(fn, out.content);
            if (node_type(fn) == "identifier" && valid(name)) {
                if (++count > kObservationLimit * 4) { exhausted = true; return; }
                owner->calls.push_back({std::string(prefix), std::string(name), qualified ? "qualified" : "call",
                                        owner->name, line_of(fn), end_line_of(fn), owner->line});
            }
        }
        if (owner && (type == "declaration" || type == "parameter_declaration" ||
                      type == "optional_parameter_declaration" || type == "for_range_loop" ||
                      type == "condition_clause")) {
            for (uint32_t i = 0; i < ts_node_child_count(node); ++i) {
                const char* key = ts_node_field_name_for_child(node, i);
                if (key && std::string_view(key) == "declarator") {
                    const auto binding = ts_node_child(node, i);
                    const auto name = declarator_name(binding);
                    if (!ts_node_is_null(name)) {
                        const auto local = node_text(name, out.content);
                        if (!owner->locals.insert(local).second) owner->shadowed.insert(local);
                    }
                }
            }
        }
        children(node, scope, owner, depth);
    }

    void commit() {
        if (exhausted || default_gaps != out.facts.error_nodes) return;
        std::erase_if(sites, [&](const auto& site) { return macros.contains(site.name) || macros.contains(site.owner); });
        if (c_file || header) {
            std::vector<CppSite> guards;
            if (conditional) guards.push_back({{}, {}, "conditional", {}, 0, 0, 0});
            if (header) guards.push_back({{}, {}, "c-header-observed", {}, 0, 0, 0});
            for (const auto name : macros)
                if (valid(name)) guards.push_back({{}, std::string(name), "macro-or-object", {}, 0, 0, 0});
            // The C linker only needs the prefix when it inspects a header.
            sites.insert(sites.begin(), std::make_move_iterator(guards.begin()), std::make_move_iterator(guards.end()));
        }
        out.facts.cpp = std::move(sites);
    }
private:
    static TSNode cpp_inner(TSNode node) {
        auto inner = field(node, "declarator");
        return ts_node_is_null(inner) ? child(node, 0) : inner;
    }
    static bool valid(std::string_view name) { return !name.empty() && name.size() <= 128; }
    void emit(std::string_view scope, std::string_view name, const char* kind, TSNode node,
              Body* owner = nullptr, TSNode declarator = {}) {
        if (++count > kObservationLimit * 4) { exhausted = true; return; }
        auto parameters = parameter_types(declarator, out.content);
        if (!parameters.empty() && (c_file || header)) {
            const auto type = field(node, "type");
            const auto id = field(declarator, "declarator");
            if (!ts_node_is_null(type) && !ts_node_is_null(id)) {
                auto begin = ts_node_start_byte(type);
                const auto end = ts_node_start_byte(id);
                for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
                    const auto part = child(node, i);
                    if (ts_node_start_byte(part) >= begin) break;
                    if (node_type(part) == "type_qualifier") begin = ts_node_start_byte(part);
                }
                if (end > begin && end - begin <= 128) {
                    // Keep the original C++ parameter comparison. C also
                    // compares the observed return type and pointer prefix.
                    const auto spelling = out.content.substr(begin, end - begin);
                    parameters += kReturnTypeSeparator;
                    parameters += spelling.substr(0, spelling.find_last_not_of(" \t\r\n") + 1);
                }
            }
        }
        sites.push_back({std::string(scope), std::string(name), kind, owner ? owner->name : "",
                         line_of(node), end_line_of(node), owner ? owner->line : 0,
                         std::move(parameters)});
    }
    void children(TSNode node, std::string_view scope, Body* owner, unsigned depth) {
        TreeCursor cursor(node);
        if (ts_tree_cursor_goto_first_child(cursor.get())) do {
            const auto item = ts_tree_cursor_current_node(cursor.get());
            if (ts_node_is_named(item) || ts_node_is_missing(item)) walk(item, scope, owner, depth + 1);
        } while (!exhausted && ts_tree_cursor_goto_next_sibling(cursor.get()));
    }
    void finish(Body& body) {
        for (auto& call : body.calls) {
            if (call.kind == "call" && body.locals.contains(call.name)) {
                if (body.shadowed.contains(call.name)) continue;
                call.kind = "local";
            }
            sites.push_back(std::move(call));
        }
    }
    const Observations& out;
    bool c_file, header;
    std::vector<CppSite> sites;
    std::set<std::string_view> macros;
    unsigned visited = 0, count = 0, anonymous = 0, default_gaps = 0;
    bool exhausted = false, conditional = false;
};
} // namespace

void inspect_cpp_calls(const Observations& out, TSNode root, bool c_file, bool header) {
    Calls calls(out, c_file, header);
    calls.walk(root, {}, nullptr, 0);
    calls.commit();
}
} // namespace structure

// Join over the current generation, including reused files. An external
// definition requires a common, explicitly resolved prototype header.
void bind_cpp_calls(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                    std::vector<SourceRelationInputs>& inputs) {
    using Key = std::pair<std::string_view, std::string_view>;
    using Site = std::pair<std::size_t, const CppSite*>;
    using NameLine = std::pair<std::string_view, int>;
    std::map<Key, std::vector<Site>> declarations;
    std::set<std::pair<std::size_t, NameLine>> collisions;
    // Own header names: adding resolved calls can reallocate direct.
    std::map<std::size_t, std::set<std::string>> headers;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (inputs[i].cpp.empty()) continue;
        for (const auto& edge : inputs[i].direct)
            if (edge.kind == "source-include") headers[i].insert(edge.resolved_path);
        std::set<NameLine> owners;
        for (const auto& site : inputs[i].cpp) {
            if (site.kind == "definition" || site.kind == "static" || site.kind == "prototype" ||
                site.kind == "static-prototype")
                declarations[{site.scope, site.name}].emplace_back(i, &site);
            if ((site.kind == "lambda" || site.kind == "definition" || site.kind == "static") &&
                !owners.emplace(site.name, site.line).second) collisions.emplace(i, NameLine{site.name, site.line});
        }
    }
    const auto includes = [&](std::size_t i, std::size_t header) {
        const auto it = headers.find(i);
        return it != headers.end() && it->second.contains(paths[header]);
    };
    const auto c_hidden_names = [&](std::size_t file, std::set<std::string_view>& names) {
        // Only project-observed includes participate. Decline C call claims
        // when a known include is unparsed or conditional. Build flags and
        // unresolved/system headers still require a compiler.
        std::vector<std::size_t> pending{file};
        std::set<std::size_t> visited{file};
        std::size_t remaining = 8192;
        for (std::size_t pos = 0; pos < pending.size(); ++pos) {
            const auto id = pending[pos];
            bool observed = id == file;
            for (const auto& site : inputs[id].cpp) {
                if (site.line != 0) break;
                if (remaining == 0 || site.kind == "conditional") return false;
                --remaining;
                if (site.kind == "c-header-observed") observed = true;
                if (site.kind == "macro-or-object") names.insert(site.name);
            }
            if (!observed) return false;
            const auto local_headers = headers.find(id);
            if (local_headers == headers.end()) continue;
            for (const auto& path : local_headers->second) {
                if (remaining == 0) return false;
                --remaining;
                const auto item = std::lower_bound(paths.begin(), paths.end(), path);
                if (item == paths.end() || *item != path) return false;
                const auto included = static_cast<std::size_t>(item - paths.begin());
                if (visited.insert(included).second) pending.push_back(included);
                if (pending.size() > 128) return false;
            }
        }
        return true;
    };
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto& in = inputs[i];
        if (in.cpp.empty() || !indexed.contains(paths[i])) continue;
        const bool c_file = c_translation_unit(paths[i]);
        std::set<std::string_view> hidden;
        if (c_file && !c_hidden_names(i, hidden)) continue;
        using LambdaKey = std::tuple<int, std::string_view, std::string_view>;
        std::map<LambdaKey, const CppSite*> lambdas;
        for (const auto& site : in.cpp)
            if (site.kind == "lambda") lambdas.emplace(LambdaKey{site.owner_line, site.owner, site.name}, &site);
        for (const auto& call : in.cpp) {
            if (collisions.contains({i, {call.owner, call.owner_line}})) continue;
            if (c_file && (hidden.contains(call.name) || hidden.contains(call.owner))) continue;
            Site target{};
            if (call.kind == "local") {
                const auto lambda = lambdas.find({call.owner_line, call.owner, call.name});
                if (lambda != lambdas.end() && lambda->second->line < call.line)
                    target = {i, lambda->second};
            } else if (call.kind == "call" || call.kind == "qualified") {
                const auto it = declarations.find({call.scope, call.name});
                if (it == declarations.end() || it->second.size() > 32) continue;
                Site prototype{};
                unsigned definitions = 0, prototypes = 0;
                const bool local_static = c_file && std::any_of(it->second.begin(), it->second.end(),
                    [&](const Site& item) { return item.first == i && item.second->kind == "static"; });
                for (auto [file, def] : it->second) {
                    if (def->kind == "prototype" || def->kind == "static-prototype") {
                        if (c_file && file != i && !c_header(paths[file])) continue;
                        if (file == i || includes(i, file)) { ++prototypes; prototype = {file, def}; }
                    } else if (file == i || def->kind != "static") {
                        if ((c_file && file != i && (local_static || !c_translation_unit(paths[file]))) ||
                            (!c_file && c_translation_unit(paths[file]))) continue;
                        target = {file, def};
                        ++definitions;
                    }
                }
                if (definitions != 1 || prototypes > 1) continue;
                if (prototype.second) {
                    const auto prototype_signature = std::string_view(prototype.second->parameters);
                    const auto target_signature = std::string_view(target.second->parameters);
                    if (prototype_signature.empty()) continue;
                    if (c_file) {
                        if (prototype_signature.find(kReturnTypeSeparator) == prototype_signature.npos ||
                            prototype_signature != target_signature) continue;
                    } else if (prototype_signature.substr(0, prototype_signature.find(kReturnTypeSeparator)) !=
                               target_signature.substr(0, target_signature.find(kReturnTypeSeparator))) continue;
                }
                if (target.first == i && target.second->line > call.line && !prototype.second) continue;
                if (c_file && target.first != i) {
                    if (!prototype.second || prototype.first == i || prototype.second->kind == "static-prototype" ||
                        prototype.second->parameters.starts_with("()") || !includes(target.first, prototype.first)) continue;
                    std::set<std::string_view> target_hidden;
                    if (!c_hidden_names(target.first, target_hidden) || target_hidden.contains(call.name)) continue;
                }
                if (target.first != i && !includes(i, target.first) &&
                    (!prototype.second || !includes(target.first, prototype.first))) continue;
            }
            if (!target.second || !indexed.contains(paths[target.first])) continue;
            if (collisions.contains({target.first, {target.second->name, target.second->line}})) continue;
            const auto& def = *target.second;
            in.direct.push_back({paths[i], "source-call", call.name, call.name, "", paths[target.first],
                call.line, def.line, def.end, "syntax-declaration", call.owner, call.owner_line});
        }
    }
    // Drop extraction storage before the global graph is sorted and serialized.
    declarations.clear();
    for (auto& input : inputs) std::vector<CppSite>().swap(input.cpp);
}
} // namespace shin::context
