#include "structure_syntax_detail.h"
#include <map>
#include <set>
#include <tuple>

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

// Keep same-type calls local. An overload, varargs, or a different arity
// could select another implementation (including an inherited one).
struct Method {
    int parameters, slot;
    Text parameter_type;
};
using Methods = std::map<Text, Method>;
int arity(TSNode list) {
    if (ts_node_is_null(list) || ts_node_has_error(list)) return -1;
    int count = 0;
    for (auto item = child(list, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
        const auto kind = node_type(item);
        if (kind == "spread_parameter") return -1;
        if (kind != "line_comment" && kind != "block_comment" && kind != "comment" && kind != "receiver_parameter") ++count;
    }
    return count;
}

// Even a class without an extends clause inherits Object overloads.
// For equals(T), require the plain argument to have the declared type.
// Object.wait(long[,int]) is final, so an overload is not unambiguous.
bool local_call(Text name, const Method& method, TSNode args, Text content,
                const Names& receivers, const std::set<Text>& shadowed) {
    if (method.parameters < 0 || method.parameters != arity(args)) return false;
    if (name == "wait" && (method.parameters == 1 || method.parameters == 2)) return false;
    if (name != "equals" || method.parameters != 1) return true;
    const auto arg = child(args, 0);
    if (node_type(arg) != "identifier" || method.parameter_type.empty()) return false;
    const auto value = identifier(arg, content);
    const auto it = receivers.find(value);
    return !shadowed.contains(value) && it != receivers.end() && it->second == method.parameter_type;
}

struct CallOwner {
    int slot = 0;
    bool deferred = false;
};

CallOwner named_caller(TSNode node, TSNode body, int slot) {
    bool deferred = false;
    for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, node = parent(node)) {
        if (ts_node_eq(node, body)) return {slot, deferred};
        const auto kind = node_type(node);
        deferred |= kind == "lambda_expression" || kind == "anonymous_method_expression";
    }
    return {0, deferred};
}

int csharp_arity(TSNode declaration) {
    const auto parameters = field(declaration, "parameters");
    for (auto node = child(declaration, 0); !ts_node_is_null(node); node = ts_node_next_named_sibling(node))
        if (node_type(node) == "type_parameter_list" || node_type(node) == "explicit_interface_specifier") return 0;
    for (auto param = child(parameters, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param))
        if (node_type(param) != "parameter" && node_type(param) != "comment") return 0;
    return arity(parameters) + 1;
}

Text type_spelling(TSNode node, Text content, bool java) {
    if (java || node_type(node) == "identifier") return identifier(node, content);
    auto spelling = node_text(node, content);
    if (node_type(node) != "qualified_name" || spelling.size() > 128 ||
        spelling.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.") != spelling.npos)
        return {};
    return spelling;
}

// A graph hop only carries file, method name and declaration line. Two
// classes on a single line can otherwise supply opposite halves of a path.
std::set<std::size_t> colliding_methods(const SyntaxFacts& facts) {
    std::map<std::pair<int, Text>, std::size_t> first;
    std::set<std::size_t> collisions;
    for (const auto& decl : facts.declarations) {
        if (decl.kind != "method") continue;
        const auto [it, unique] = first.try_emplace({decl.start_line, decl.name}, decl.byte_offset);
        if (!unique) {
            collisions.insert(it->second);
            collisions.insert(decl.byte_offset);
        }
    }
    return collisions;
}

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
    const std::set<std::size_t>& collisions;
    bool java;
    std::string ns;
    Names imports;
    bool scoped_imports = false;

    std::string qualified(Text type) const {
        if (type.empty()) return {};
        if (const auto named = imports.find(type); named != imports.end()) return named->second;
        return ns.empty() ? std::string(type) : ns + "." + std::string(type);
    }

    void method(TSNode fn, const std::string& owner, const Names& fields, const Methods& local_methods, bool partial, int slot) const {
        auto name = identifier(field(fn, "name"), out.content);
        if (name.empty()) return;
        const auto scope = "member:" + owner;
        auto body = field(fn, "body");
        if (ts_node_is_null(body)) return;
        Names receivers;
        const auto args = field(fn, "parameters");
        for (auto param = child(args, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param))
            register_type(receivers, identifier(field(param, "name"), out.content),
                          type_spelling(field(param, "type"), out.content, java));
        // A local, lambda or pattern may shadow a receiver. Suppress that
        // spelling throughout the method instead of guessing a flow scope.
        std::set<Text> shadowed;
        std::vector<TSNode> calls;
        walk(body, [&](TSNode n) {
            const auto kind = node_type(n);
            if (kind == "class_declaration" || kind == "class_body" || kind == "local_function_statement" ||
                (java && (kind == "record_declaration" || kind == "enum_declaration" || kind == "interface_declaration"))) {
                shadowed.insert(identifier(field(n, "name"), out.content));
                return false;
            }
            if (kind == "variable_declarator" || kind == "parameter" || kind == "formal_parameter" ||
                kind == "enhanced_for_statement" || kind == "catch_formal_parameter" || kind == "type_pattern" ||
                kind == "catch_declaration" || kind == "declaration_expression" || kind == "declaration_pattern" ||
                kind == "var_pattern" || kind == "from_clause")
                shadowed.insert(identifier(field(n, "name"), out.content));
            if (kind == "foreach_statement") shadowed.insert(identifier(field(n, "left"), out.content));
            if (kind == "implicit_parameter") shadowed.insert(identifier(n, out.content));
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
        std::set<std::tuple<int, int, int, bool>> local_sites;
        for (const auto n : calls) {
            if (out.exhausted()) return;
            const auto type = node_type(n);
            if (!java && type == "invocation_expression") {
                auto callee = field(n, "function");
                const auto arguments = field(n, "arguments");
                const auto verb = identifier(field(callee, "name"), out.content);
                if (verb == "MapGet" || verb == "MapPost" || verb == "MapPut" || verb == "MapDelete" || verb == "MapPatch") {
                    const auto handler = child(child(arguments, 1), 0);
                    const auto target = identifier(handler, out.content);
                    if (node_type(handler) == "identifier" && !shadowed.contains(target) && !receivers.contains(target))
                        out.relation(Domain::typed_member, handler, target, false, scope, "source-handler");
                }
                const auto object = field(callee, "expression");
                const bool local = node_type(callee) == "identifier";
                const bool self = node_text(object, out.content) == "this";
                const auto target = local ? identifier(callee, out.content) : verb;
                const auto argument_count = arity(arguments) + 1;
                if (target.empty() || !argument_count) continue;
                std::string target_scope;
                if (local || self) {
                    if ((!partial && !local_methods.contains(target)) ||
                        (local && (shadowed.contains(target) || receivers.contains(target) || fields.contains(target)))) continue;
                    target_scope = scope;
                } else {
                    if (scoped_imports) continue;
                    auto receiver = identifier(object, out.content);
                    const bool explicit_field = node_type(object) == "member_access_expression" &&
                        node_text(field(object, "expression"), out.content) == "this";
                    if (explicit_field) receiver = identifier(field(object, "name"), out.content);
                    if (receiver.empty() || (!explicit_field && shadowed.contains(receiver))) continue;
                    const auto& types = !explicit_field && receivers.contains(receiver) ? receivers : fields;
                    const auto declared = types.find(receiver);
                    if (declared == types.end() || declared->second.empty() || imports.contains(declared->second)) continue;
                    target_scope = "member:cs-receiver:" + ns + ":" + declared->second;
                }
                const auto owner_slot = named_caller(n, body, slot);
                if (!owner_slot.slot) continue;
                const auto before = out.facts.relations.size();
                out.relation(Domain::typed_member, callee, target, false, target_scope,
                             owner_slot.deferred ? "source-deferred-call" : "source-call");
                if (out.facts.relations.size() > before) {
                    out.facts.relations.back().caller = owner_slot.slot;
                    out.facts.relations.back().member_arity = argument_count;
                }
                continue;
            }
            const auto variable = field(n, java ? "object" : "expression");
            if (java && (ts_node_is_null(variable) || node_type(variable) == "this")) {
                const auto id = field(n, "name");
                const auto member = identifier(id, out.content);
                const auto found = local_methods.find(member);
                if (found == local_methods.end() ||
                    !local_call(member, found->second, field(n, "arguments"), out.content, receivers, shadowed))
                    continue;
                const auto caller = named_caller(n, body, slot);
                const int target = found->second.slot, line = line_of(id);
                if (out.facts.java_calls.size() >= kObservationLimit) {
                    out.facts.java_calls_limited = true;
                } else if (local_sites.emplace(target, caller.slot, line, caller.deferred).second) {
                    out.facts.java_calls.push_back({target, caller.slot, line, caller.deferred});
                }
                continue;
            }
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
                const auto count = arity(field(n, "arguments"));
                if (!target.empty() && count >= 0) {
                    const auto before = out.facts.relations.size();
                    const auto caller = named_caller(n, body, slot);
                    out.relation(Domain::typed_member, n, member, false, "member:java:" + target,
                                 caller.deferred ? "source-deferred-call" : "source-call");
                    if (out.facts.relations.size() > before) {
                        out.facts.relations.back().caller = caller.slot;
                        out.facts.relations.back().member_arity = count + 1;
                    }
                }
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
        const auto qualified_name = java ? qualified(name) : ns.empty() ? std::string(name) : ns + "." + std::string(name);
        const auto owner = std::string(java ? "java:" : "cs:") + qualified_name;
        const auto body = field(node, "body");
        Names fields;
        Methods local_methods;
        std::map<uint32_t, int> declarations;
        bool partial = false;
        bool inherited = false;
        bool generic = false;
        for (auto item = child(node, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
            if (node_type(item) == "modifier" && node_text(item, out.content) == "partial") partial = true;
            if (!java && node_type(item) == "type_parameter_list") generic = true;
            if (!java && node_type(item) == "base_list") {
                inherited = true;
                for (auto base = child(item, 0); !ts_node_is_null(base); base = ts_node_next_named_sibling(base)) {
                    if (scoped_imports || node_type(node) == "interface_declaration") break;
                    const auto target = type_spelling(base, out.content, false);
                    if (!target.empty() && !imports.contains(target))
                        out.relation(Domain::typed_member, base, target, false,
                                     "member:cs-receiver:" + ns + ":" + std::string(target), "source-implements");
                }
            }
            // A base type could contribute a more specific overload of the
            // same arity. Resolving it requires a Java type hierarchy.
            if (java && (node_type(item) == "superclass" || node_type(item) == "super_interfaces" ||
                         node_type(item) == "extends_interfaces")) inherited = true;
            if (java && node_type(item) == "super_interfaces") {
                auto list = child(item, 0);
                for (auto t = child(list, 0); !ts_node_is_null(t); t = ts_node_next_named_sibling(t)) {
                    auto contract = qualified(identifier(t, out.content));
                    if (!contract.empty())
                        out.relation(Domain::typed_member, t, contract, false, "java-qualified-type", "source-implements");
                }
            }
        }
        if (!java) {
            const auto before = out.facts.relations.size();
            out.relation(Domain::typed_member, node, qualified_name, true, "csharp-type");
            if (out.facts.relations.size() > before) {
                bool conditional = false;
                for (auto item = child(body, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item))
                    if (node_type(item).starts_with("preproc_if")) { conditional = true; break; }
                out.facts.relations.back().csharp_type_flags = (partial ? csharp_partial : 0) |
                    (inherited ? csharp_has_bases : 0) | (generic ? csharp_generic : 0) |
                    (node_type(node) == "interface_declaration" ? csharp_interface : 0) |
                    (conditional ? csharp_conditional_members : 0);
            }
        }
        for (auto d = child(body, 0); !ts_node_is_null(d); d = ts_node_next_named_sibling(d)) {
            if (node_type(d) == "method_declaration") {
                const auto method_name = identifier(field(d, "name"), out.content);
                const auto before = out.facts.relations.size();
                out.relation(Domain::typed_member, d, method_name, true, "member:" + owner);
                if (before == out.facts.relations.size()) continue;
                const int slot = static_cast<int>(before + 1);
                if (collisions.contains(ts_node_start_byte(field(d, "name")))) {
                    // Keep the declaration as an overload competitor, but
                    // give it neither a usable arity nor a caller slot.
                    local_methods[method_name].parameters = -1;
                    continue;
                }
                declarations.emplace(ts_node_start_byte(d), slot);
                if (!java) {
                    // Object can supply a competing Equals overload.
                    const auto count = method_name == "Equals" || method_name == "ReferenceEquals" ? 0 : csharp_arity(d);
                    out.facts.relations.back().member_arity = count;
                    local_methods.try_emplace(method_name, Method{count, slot, {}});
                    continue;
                }
                const auto params = field(d, "parameters");
                const auto count = arity(params);
                if (method_name != "equals" && method_name != "wait")
                    out.facts.relations.back().member_arity = count + 1;
                if (inherited) continue;
                const auto param = identifier(field(child(params, 0), "type"), out.content);
                const auto [it, unique] = local_methods.emplace(method_name, Method{count, slot, param});
                if (!unique) it->second.parameters = -1;
            }
            if (node_type(d) == "field_declaration") {
                auto declaration = java ? d : child(d, 0);
                if (!java) while (!ts_node_is_null(declaration) && node_type(declaration) != "variable_declaration")
                    declaration = ts_node_next_named_sibling(declaration);
                auto type_name = type_spelling(field(declaration, "type"), out.content, java);
                for (auto v = child(declaration, 0); !ts_node_is_null(v); v = ts_node_next_named_sibling(v))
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
            const auto decl = declarations.find(ts_node_start_byte(d));
            if (decl == declarations.end()) continue;
            method(d, owner, fields, local_methods, partial, decl->second);
            if (!java || base == "!" || node_type(child(d, 0)) != "modifiers") continue;
            for (const auto& [tag, verb] : {std::pair{"GetMapping", "GET"}, {"PostMapping", "POST"},
                    {"PutMapping", "PUT"}, {"PatchMapping", "PATCH"}, {"DeleteMapping", "DELETE"}}) {
                const auto part = mapping(d, tag);
                if (part.starts_with('/')) route(out, field(d, "name"), verb, std::string(base) + std::string(part), "http-handler");
            }
        }
    }

    void declarations(TSNode list, unsigned depth) const {
        if (depth == kPathDepthLimit) return;
        for (auto n = child(list, 0); !ts_node_is_null(n) && !out.exhausted(); n = ts_node_next_named_sibling(n)) {
            const auto kind = node_type(n);
            if (kind == "class_declaration" || kind == "interface_declaration" || kind == "record_declaration" ||
                (!java && kind == "struct_declaration")) {
                type(n);
            } else if (!java && kind == "namespace_declaration") {
                const auto name = type_spelling(field(n, "name"), out.content, false);
                if (name.empty()) continue;
                TypedMembers nested = *this;
                nested.ns = ns.empty() ? std::string(name) : ns + "." + std::string(name);
                const auto body = field(n, "body");
                for (auto item = child(body, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item))
                    if (node_type(item) == "using_directive" || node_type(item) == "extern_alias_directive")
                        nested.scoped_imports = true;
                nested.declarations(body, depth + 1);
            }
        }
    }
};
} // namespace

void inspect_member_links(const Observations& out, TSNode root) {
    const bool java = out.facts.language == "java";
    const auto collisions = colliding_methods(out.facts);
    TypedMembers members{out, collisions, java, out.facts.package_name, {}};
    if (java) for (const auto& imp : out.facts.imports)
        register_type(members.imports, simple(imp.target), imp.target);
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        auto kind = node_type(n);
        if (!java && kind == "file_scoped_namespace_declaration")
            members.ns = node_text(field(n, "name"), out.content);
        if (!java && kind == "using_directive" && ts_node_named_child_count(n) > 1) {
            const auto alias = identifier(field(n, "name"), out.content);
            if (!alias.empty()) register_type(members.imports, alias, "");
        }
        if (!java && kind == "using_directive" && ts_node_named_child_count(n) == 1 && out.facts.imports.size() < 128) {
            const auto name = node_text(child(n, 0), out.content);
            if (name.size() <= 256 && node_text(n, out.content).starts_with("using ") &&
                !node_text(n, out.content).starts_with("using static "))
                out.facts.imports.push_back({std::string(name), false, line_of(n)});
        }
    }
    members.declarations(root, 0);
    if (!java) out.facts.package_name = members.ns;
    // Declarations, external references and routes take precedence. Losing
    // optional same-class edges does not invalidate their syntax ranges.
    const auto used = out.facts.declarations.size() + out.facts.relations.size() + out.facts.method_calls.size();
    const auto available = kObservationLimit - std::min(kObservationLimit, used);
    if (out.facts.java_calls.size() > available) {
        out.facts.java_calls.resize(available);
        out.facts.java_calls_limited = true;
    }
}
} // namespace shin::context::structure
