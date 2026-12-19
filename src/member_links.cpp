#include "structure_syntax_detail.h"
#include <map>
#include <set>

namespace shin::context::structure {
namespace {
using Names = std::map<std::string, std::string, std::less<>>;
using Domain = SyntaxRelationDomain;
using Text = std::string_view;

void register_type(Names& names, Text name, Text type) {
    if (name.empty()) return;
    auto [entry, fresh] = names.emplace(std::string(name), std::string(type));
    if (!fresh && entry->second != type) entry->second.clear();
}

Text identifier(TSNode node, Text content) {
    auto value = node_text(node, content);
    if (value.empty() || value.size() > 128 || value.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_$") != value.npos) return {};
    return value;
}

Text simple(Text name) { return name.substr(name.find_last_of('.') + 1); }

template<class Visit> void walk(TSNode root, const Visit& visit) {
    TreeCursor cursor(root);
    for (;;) {
        auto node = ts_tree_cursor_current_node(cursor.get());
        if (visit(node) && ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
            if (!ts_tree_cursor_goto_parent(cursor.get())) return;
    }
}

struct TypedMembers {
    const Observations& out;
    bool java;
    std::string ns;
    Names imports;

    std::string qualified(Text type) const {
        if (type.empty()) return {};
        if (const auto named = imports.find(type); named != imports.end()) return named->second;
        return ns.empty() ? std::string(type) : ns + "." + std::string(type);
    }

    void method(TSNode fn, const std::string& owner, const Names& fields, bool partial) const {
        auto name = identifier(field(fn, "name"), out.content);
        if (name.empty()) return;
        const auto scope = "member:" + owner;
        out.relation(Domain::typed_member, fn, name, true, scope);
        auto body = field(fn, "body");
        if (ts_node_is_null(body)) return;
        Names receivers;
        const auto args = field(fn, "parameters");
        for (auto param = child(args, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param))
            register_type(receivers, identifier(field(param, "name"), out.content), identifier(field(param, "type"), out.content));
        // A local, lambda or pattern may shadow a receiver. Suppress that
        // spelling throughout the method instead of guessing a flow scope.
        std::set<Text> shadowed;
        std::vector<TSNode> calls;
        walk(body, [&](TSNode n) {
            const auto kind = node_type(n);
            if (kind == "class_declaration" || kind == "class_body" || kind == "local_function_statement") {
                shadowed.insert(identifier(field(n, "name"), out.content));
                return false;
            }
            if (kind == "variable_declarator" || kind == "parameter" || kind == "formal_parameter" ||
                kind == "enhanced_for_statement" || kind == "catch_formal_parameter" || kind == "type_pattern")
                shadowed.insert(identifier(field(n, "name"), out.content));
            if (kind == "lambda_expression" || kind == "anonymous_method_expression") {
                auto params = field(n, "parameters");
                if (node_type(params) == "identifier") shadowed.insert(identifier(params, out.content));
                for (auto p = child(params, 0); !ts_node_is_null(p); p = ts_node_next_named_sibling(p))
                    shadowed.insert(identifier(node_type(p) == "identifier" ? p : field(p, "name"), out.content));
            }
            if ((java && kind == "method_invocation") ||
                (!java && (kind == "invocation_expression" || kind == "member_access_expression")))
                calls.push_back(n);
            return true;
        });
        for (const auto n : calls) {
            if (out.exhausted()) return;
            const auto type = node_type(n);
            if (!java && type == "invocation_expression") {
                auto callee = field(n, "function");
                if (node_type(callee) == "identifier" && partial) {
                    auto local = identifier(callee, out.content);
                    if (!shadowed.contains(local) && !receivers.contains(local))
                        out.relation(Domain::typed_member, callee, local, false, scope, "source-call");
                }
                const auto verb = identifier(field(callee, "name"), out.content);
                if (verb != "MapGet" && verb != "MapPost" && verb != "MapPut" && verb != "MapDelete" &&
                    verb != "MapPatch") continue;
                const auto arguments = field(n, "arguments");
                const auto handler = child(child(arguments, 1), 0);
                const auto target = identifier(handler, out.content);
                if (node_type(handler) == "identifier" && !shadowed.contains(target) && !receivers.contains(target))
                    out.relation(Domain::typed_member, handler, target, false, scope, "source-handler");
                continue;
            }
            const auto variable = field(n, java ? "object" : "expression");
            if (node_type(variable) != "identifier") continue;
            auto receiver = identifier(variable, out.content);
            auto member = identifier(field(n, "name"), out.content);
            if (receiver.empty() || member.empty() || shadowed.contains(receiver)) continue;
            const auto& types = receivers.contains(receiver) ? receivers : fields;
            if (!types.contains(receiver)) continue;
            const auto& declared = types.find(receiver)->second;
            if (java) {
                if (!imports.contains(declared)) continue;
                const auto target = qualified(declared);
                if (!target.empty())
                    out.relation(Domain::typed_member, n, member, false, "member:java:" + target, "source-call");
            } else if (!declared.empty() && !ts_node_eq(n, field(parent(n), "function"))) {
                out.relation(Domain::typed_member, n, member, false, "member:property:" + declared, "source-member");
            }
        }
    }

    // Accept only a single literal path. Arrays, expressions and composed
    // annotations need a framework-aware reader.
    Text mapping(TSNode owner, Text annotation) const {
        const auto modifiers = child(owner, 0);
        if (node_type(modifiers) != "modifiers") return {};
        for (auto a = child(modifiers, 0); !ts_node_is_null(a); a = ts_node_next_named_sibling(a)) {
            if (node_text(field(a, "name"), out.content) != annotation) continue;
            // Marker annotations have no argument list. Tree-sitter's count
            // API requires a real node, even for a syntactically valid marker.
            const auto args = field(a, "arguments");
            if (ts_node_is_null(args) || ts_node_named_child_count(args) != 1) return "!";
            const auto arg = child(args, 0);
            if (node_type(arg) != "string_literal") return "!";
            const auto literal = node_text(arg, out.content);
            return literal.size() > 2 ? literal.substr(1, literal.size() - 2) : "!";
        }
        return {};
    }

    void type(TSNode node) const {
        const auto name = identifier(field(node, "name"), out.content);
        if (name.empty()) return;
        const auto owner = std::string(java ? "java:" : "cs:") + qualified(name);
        const auto body = field(node, "body");
        Names fields;
        bool partial = false;
        for (auto item = child(node, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
            if (node_type(item) == "modifier" && node_text(item, out.content) == "partial") partial = true;
            if (java && node_type(item) == "super_interfaces") {
                auto list = child(item, 0);
                for (auto t = child(list, 0); !ts_node_is_null(t); t = ts_node_next_named_sibling(t)) {
                    auto contract = qualified(identifier(t, out.content));
                    if (!contract.empty())
                        out.relation(Domain::typed_member, t, contract, false, "java-qualified-type", "source-implements");
                }
            }
        }
        for (auto d = child(body, 0); !ts_node_is_null(d); d = ts_node_next_named_sibling(d)) {
            if (java && node_type(d) == "field_declaration") {
                auto type_name = identifier(field(d, "type"), out.content);
                for (auto v = child(d, 0); !ts_node_is_null(v); v = ts_node_next_named_sibling(v))
                    if (node_type(v) == "variable_declarator")
                        register_type(fields, identifier(field(v, "name"), out.content), type_name);
            }
            if (!java && node_type(d) == "property_declaration")
                out.relation(Domain::typed_member, d, identifier(field(d, "name"), out.content), true,
                             "member:property:" + std::string(name));
        }
        const auto base = java ? mapping(node, "RequestMapping") : Text{};
        for (auto d = child(body, 0); !ts_node_is_null(d) && !out.exhausted(); d = ts_node_next_named_sibling(d)) {
            if (node_type(d) != "method_declaration") continue;
            method(d, owner, fields, partial);
            if (!java || base == "!" || node_type(child(d, 0)) != "modifiers") continue;
            for (const auto& [tag, verb] : {std::pair{"GetMapping", "GET"}, {"PostMapping", "POST"},
                    {"PutMapping", "PUT"}, {"PatchMapping", "PATCH"}, {"DeleteMapping", "DELETE"}}) {
                const auto part = mapping(d, tag);
                if (part.starts_with('/')) route(out, field(d, "name"), verb, std::string(base) + std::string(part), "http-handler");
            }
        }
    }
};
} // namespace

void inspect_member_links(const Observations& out, TSNode root) {
    const bool java = out.facts.language == "java";
    TypedMembers members{out, java, out.facts.package_name, {}};
    if (java) for (const auto& imp : out.facts.imports)
        register_type(members.imports, simple(imp.target), imp.target);
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        auto kind = node_type(n);
        if (!java && kind == "file_scoped_namespace_declaration")
            members.ns = node_text(field(n, "name"), out.content);
        if (!java && kind == "using_directive" && ts_node_named_child_count(n) == 1 &&
            out.facts.imports.size() < 128) {
            const auto name = node_text(child(n, 0), out.content);
            if (name.size() <= 256 && node_text(n, out.content).starts_with("using ") &&
                !node_text(n, out.content).starts_with("using static "))
                out.facts.imports.push_back({std::string(name), false, line_of(n)});
        }
        if (kind == "class_declaration" || kind == "interface_declaration" || kind == "record_declaration")
            members.type(n);
    }
    if (!java) out.facts.package_name = members.ns;
}
} // namespace shin::context::structure
