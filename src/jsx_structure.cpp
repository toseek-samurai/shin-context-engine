#include "structure_syntax_detail.h"
#include "script_surface.h"
#include "script_receivers.h"

#include <array>
#include <map>
#include <set>

namespace shin::context::structure {
namespace {
using Word = std::string_view;
struct Import { Word module, symbol; };
struct Site { TSNode tag; Word local, member, kind, chained{}; };
struct Owner { Word name{}; int line = 0; };
struct Forward { Word module, name, exported; int line; };

bool has_token(TSNode node, Word token) {
    for (uint32_t i = 0; i < ts_node_child_count(node); ++i)
        if (node_type(ts_node_child(node, i)) == token) return true;
    return false;
}

Word identifier(TSNode node, Word source) {
    const auto type = node_type(node);
    if (type != "identifier" && type != "type_identifier" && type != "property_identifier") return {};
    const auto text = node_text(node, source);
    return text.size() <= 128 && text.find('\\') == Word::npos ? text : Word{};
}

Word module_name(TSNode statement, Word source) {
    const auto path = node_text(field(statement, "source"), source);
    if (path.size() < 3 || path.size() > 514 || path.find_first_of("\\\r\n:") != Word::npos ||
        (path.front() != '"' && path.front() != '\'') || path.back() != path.front()) return {};
    return path.substr(1, path.size() - 2);
}

TSNode base_expression(TSNode declaration) {
    for (uint32_t i = 0; i < ts_node_named_child_count(declaration); ++i) {
        const auto heritage = child(declaration, i);
        if (node_type(heritage) != "class_heritage") continue;
        for (uint32_t j = 0; j < ts_node_named_child_count(heritage); ++j) {
            const auto clause = child(heritage, j);
            if (node_type(clause) == "extends_clause") return field(clause, "value");
        }
    }
    return {};
}

// A constructor can substitute a different object for the instance.
// Ignore returns inside nested functions. Bound recursion on bad input.
bool returns_object(TSNode node, unsigned depth = 0) {
    if (depth >= kPathDepthLimit) return true;
    const auto kind = node_type(node);
    if (kind == "return_statement") return ts_node_named_child_count(node) != 0;
    if (kind == "arrow_function" || kind == "function_expression" || kind == "function_declaration" ||
        kind == "method_definition" || kind == "generator_function" || kind == "generator_function_declaration")
        return false;
    for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i)
        if (returns_object(child(node, i), depth + 1)) return true;
    return false;
}

// A return annotation alone does not prove which class was instantiated.
// Accept a single constructor expression, never branches or nested returns.
TSNode factory_constructor(TSNode declaration) {
    auto fn = declaration;
    if (node_type(fn) == "variable_declarator") {
        if (!has_token(parent(fn), "const")) return {};
        fn = field(fn, "value");
    }
    const auto body = field(fn, "body");
    if (ts_node_is_null(body)) return {};
    auto value = body;
    if (node_type(body) == "statement_block") {
        TSNode statement{};
        for (uint32_t i = 0; i < ts_node_named_child_count(body); ++i) {
            const auto item = child(body, i);
            if (node_type(item) == "comment") continue;
            if (node_type(item) != "return_statement" || !ts_node_is_null(statement)) return {};
            statement = item;
        }
        if (ts_node_is_null(statement) || ts_node_named_child_count(statement) != 1) return {};
        value = child(statement, 0);
    }
    if (node_type(value) != "new_expression" || has_token(fn, "async") || has_token(fn, "*")) return {};
    return field(value, "constructor");
}

// Attach an immediate chained call to its existing call record. Allocating
// a second structural slot for every fluent API would evict real receivers
// long before the module resolver knows if the first call is a factory.
Word chained_method(TSNode function, TSNode member, TSNode call, Word source) {
    if (node_type(member) != "member_expression" || node_type(call) != "call_expression" ||
        !ts_node_eq(field(call, "function"), member)) return {};
    const auto property = field(member, "property");
    if (ts_node_is_null(property) || ts_node_is_null(function) || line_of(property) != line_of(function)) return {};
    return identifier(property, source);
}

bool function_value(TSNode node) {
    if (node_type(node) == "function_declaration") return true;
    if (node_type(node) != "variable_declarator") return false;
    const auto kind = node_type(field(node, "value"));
    return kind == "arrow_function" || kind == "function_expression";
}

// Bind after visiting the complete tree. A later declaration can shadow
// an earlier reference even if its initializer has not executed yet.
struct Module {
    Word source;
    ScriptReceivers receivers;
    std::map<Word, Import> imports, type_imports;
    std::map<Word, TSNode> definitions;
    std::vector<std::pair<Word, Word>> exports;
    std::set<Word> shadowed;
    std::set<Word> rebound;
    // Sorted disjoint intervals for each shadowed spelling.
    std::map<Word, std::vector<std::pair<uint32_t, uint32_t>>> scopes;
    std::vector<Site> sites;
    std::vector<Forward> forwards;
    bool collect_sites = true;

    explicit Module(Word text) : source(text), receivers(text) {}

    void hide(Word name, TSNode scope) {
        rebound.insert(name);
        auto& ranges = scopes[name];
        const auto first = ts_node_start_byte(scope), last = ts_node_end_byte(scope);
        // An outer declaration may occur after a nested block with the
        // same name. Replace those nested intervals with the outer one.
        while (!ranges.empty() && first <= ranges.back().first) ranges.pop_back();
        if (ranges.empty() || ranges.back().second < last) ranges.emplace_back(first, last);
    }

    bool hidden(const Site& site) const {
        if (shadowed.contains(site.local)) return true;
        auto it = scopes.find(site.local);
        if (it == scopes.end()) return false;
        const auto& ranges = it->second;
        const auto pos = ts_node_start_byte(site.tag);
        auto end = std::upper_bound(ranges.begin(), ranges.end(), pos,
            [](auto offset, auto range) { return offset < range.first; });
        return end != ranges.begin() && pos < std::prev(end)->second;
    }

    void import_name(TSNode node, Word local, Word symbol) {
        if (local.empty() || symbol.empty()) return;
        auto statement = parent(node);
        while (!ts_node_is_null(statement) && node_type(statement) != "import_statement")
            statement = parent(statement);
        if (ts_node_is_null(statement)) return;
        const auto module = module_name(statement, source);
        if (module.empty()) {
            shadowed.insert(local);
            return;
        }
        if (has_token(statement, "type") || has_token(node, "type")) {
            if (!type_imports.emplace(local, Import{module, symbol}).second) shadowed.insert(local);
        } else if (!imports.emplace(local, Import{module, symbol}).second) shadowed.insert(local);
    }

    void definition(TSNode node, TSNode range, TSNode name) {
        const auto local = identifier(name, source);
        if (local.empty()) return;
        const auto owner = parent(range);
        if (node_type(range) == "lexical_declaration" &&
            (node_type(owner) == "statement_block" || node_type(owner) == "for_statement")) {
            hide(local, owner);
            return;
        }
        const bool exported = node_type(owner) == "export_statement";
        if (node_type(exported ? parent(owner) : owner) != "program") {
            rebound.insert(local);
            shadowed.insert(local);
            return;
        }
        if (!definitions.emplace(local, node).second) definitions[local] = {};
        if (exported) exports.emplace_back(local, has_token(owner, "default") ? "default" : local);
    }

    // Match an exact named owner. Never skip a nested callback to attribute
    // its calls to the enclosing function or method.
    Owner owner_of(TSNode node) const {
        for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, node = parent(node)) {
            const auto kind = node_type(node);
            if (kind == "method_definition" ||
                (kind == "arrow_function" && node_type(parent(node)) == "public_field_definition" &&
                 ts_node_eq(node, field(parent(node), "value")))) {
                if (kind == "arrow_function") node = parent(node);
                const auto cls = parent(parent(node));
                const auto owner = identifier(field(cls, "name"), source);
                if (!known_class(owner) || !ts_node_eq(definitions.at(owner), cls)) break;
                const auto name = identifier(field(node, "name"), source);
                if (name.empty() || name == "constructor" || has_token(node, "get") || has_token(node, "set")) break;
                return {name, line_of(node)};
            }
            if (kind == "generator_function" ||
                kind == "generator_function_declaration" || script_class(kind)) break;
            if (kind != "function_declaration" && kind != "function_expression" && kind != "arrow_function") continue;
            const auto declaration = kind == "function_declaration" ? node : parent(node);
            if (!function_value(declaration)) break;
            const auto name = identifier(field(declaration, "name"), source);
            const auto found = definitions.find(name);
            if (found != definitions.end() && ts_node_eq(declaration, found->second) &&
                !shadowed.contains(name) && !imports.contains(name))
                return {name, line_of(declaration)};
            break;
        }
        return {};
    }

    bool known_class(Word name) const {
        const auto it = definitions.find(name);
        return it != definitions.end() && script_class(node_type(it->second)) &&
               !imports.contains(name) && !type_imports.contains(name) && !shadowed.contains(name);
    }

    // Resolve only a syntactically known receiver. A spelling alone never
    // selects a class from the rest of the repository.
    Import constructor(ScriptReceiver receiver) const {
        const auto value = receiver.name;
        const auto kind = node_type(value);
        Word local, member;
        if (kind == "member_expression" || kind == "nested_type_identifier") {
            const auto owner = field(value, kind == "member_expression" ? "object" : "module");
            if (node_type(owner) != "identifier") return {};
            local = identifier(owner, source);
            member = identifier(field(value, kind == "member_expression" ? "property" : "name"), source);
            if (member.empty()) return {};
        } else local = identifier(value, source);
        if (local.empty() || hidden({value, local, {}, {}})) return {};
        if (known_class(local) && member.empty()) return {{}, local};
        if (definitions.contains(local)) return {};
        const auto& lookup = receiver.type_only && type_imports.contains(local) ? type_imports : imports;
        const auto it = lookup.find(local);
        if (it == lookup.end() || (it->second.symbol == "*") != !member.empty()) return {};
        return {it->second.module, member.empty() ? it->second.symbol : member};
    }

    // These records describe the current file only. Import targets and
    // prototype chains are joined again after every incremental extraction.
    void method_links(const Observations& out, std::set<Word>& locals) {
        receivers.bind_writes();
        auto record = [&](Word kind, Import target, Word selector, int line, Owner owner = {}) {
            if (target.symbol.empty() || out.exhausted()) return;
            out.facts.method_calls.push_back({std::string(target.module), std::string(target.symbol),
                std::string(selector), std::string(kind), line, std::string(owner.name), owner.line});
        };
        for (const auto& change : receivers.class_writes()) {
            record(change.own ? "block-own" : change.is_static ? "block-static" : "block-instance",
                   constructor({change.owner}),
                   change.member, line_of(change.owner));
        }
        for (const auto& [name, declaration] : definitions) {
            if (ts_node_is_null(declaration)) continue;
            if (function_value(declaration) && !shadowed.contains(name) && !imports.contains(name)) {
                const auto result = factory_constructor(declaration);
                if (!ts_node_is_null(result))
                    record("factory", constructor({result}), name, line_of(declaration));
            }
            if (!known_class(name)) continue;
            const auto body = field(declaration, "body");
            if (ts_node_is_null(body)) continue;
            const auto base = base_expression(declaration);
            for (uint32_t i = 0; i < ts_node_named_child_count(body); ++i) {
                const auto method = child(body, i);
                const auto kind = node_type(method);
                if (kind != "method_definition" && kind != "public_field_definition" &&
                    kind != "abstract_method_signature") continue;
                const auto id = field(method, "name");
                auto member = identifier(id, source);
                // A literal computed field hides exactly that key. Dynamic or
                // escaped keys still veto every possibly shadowed method.
                if (kind == "public_field_definition" && node_type(id) == "computed_property_name" &&
                    ts_node_named_child_count(id) == 1 && node_type(child(id, 0)) == "string")
                    member = literal(node_text(child(id, 0), source));
                const auto is_static = has_token(method, "static");
                if (node_type(id) == "private_property_identifier") continue;
                if (member == "constructor" && !is_static) {
                    const auto implementation = field(method, "body");
                    if (!ts_node_is_null(implementation) && returns_object(implementation))
                        record("block-own", {{}, name}, "*", line_of(method));
                    continue;
                }
                // A field or accessor hides the inherited method even when it
                // cannot itself be treated as a callable declaration.
                if (kind != "method_definition" || member.empty() || has_token(method, "get") || has_token(method, "set")) {
                    const bool own = !is_static && kind == "public_field_definition";
                    if (own || !ts_node_is_null(base) || member.empty())
                        record(own ? "block-own" : is_static ? "block-static" : "block-instance",
                               {{}, name}, member.empty() ? Word("*") : member, line_of(method));
                    continue;
                }
                if (receivers.replaced(name, member, is_static)) continue;
                if (out.exhausted()) return;
                out.relation(SyntaxRelationDomain::script_method, method, member, true, name,
                             is_static ? "static-method" : "instance-method");
                if (is_static) {
                    const auto result = factory_constructor(method);
                    if (!ts_node_is_null(result))
                        record("factory", constructor({result}), std::string(name) + "." + std::string(member), line_of(method));
                }
            }
            if (!ts_node_is_null(base)) record("extends", constructor({base}), name, line_of(base));
        }
        // Resolve direct receivers first. An unproved factory can consume
        // only the remaining structural slots, even in large fluent suites.
        std::vector<std::pair<TSNode, TSNode>> pending;
        for (const auto callee : receivers.calls()) {
            const auto property = field(callee, "property");
            const auto member = identifier(property, source);
            if (member.empty()) continue;
            const auto receiver = receivers.resolve(callee);
            if (ts_node_is_null(receiver.name)) continue;
            using Origin = ScriptReceiver::Origin;
            if (receiver.origin == Origin::replacement) {
                const auto type = constructor(receiver);
                if (type.symbol.empty()) continue;
                const auto name = identifier(receiver.replacement, source);
                const auto local = definitions.find(name);
                if (local == definitions.end() || ts_node_is_null(local->second) || !function_value(local->second) ||
                    hidden({receiver.replacement, name, {}, {}}) || imports.contains(name)) continue;
                if (node_type(local->second) == "variable_declarator" &&
                    (!has_token(parent(local->second), "const") ||
                     ts_node_end_byte(local->second) > ts_node_start_byte(receiver.replacement))) continue;
                if (locals.insert(name).second)
                    out.relation(SyntaxRelationDomain::script_export, local->second, name, true, {}, "function-value");
                record("assigned-call", type, std::string(member) + "." + std::string(name),
                       line_of(property), owner_of(callee));
                continue;
            }
            if (receiver.origin == Origin::factory) {
                if (node_type(receiver.name) == "identifier" && node_type(field(callee, "object")) == "call_expression" &&
                    line_of(property) == line_of(receiver.name)) continue;
                if (pending.size() < kObservationLimit) pending.emplace_back(callee, receiver.name);
                else out.facts.complete = false;
                continue;
            }
            const auto type = constructor(receiver);
            const bool base = receiver.origin == Origin::base;
            if (type.symbol.empty() || (!base &&
                receivers.replaced(identifier(receiver.name, source), member, receiver.is_static))) continue;
            const auto kind = base ? (receiver.is_static ? "super-static" : "super-call") :
                                     (receiver.is_static ? "static-call" : "instance-call");
            record(kind, type, member, line_of(property), owner_of(callee));
        }
        for (const auto& [callee, fn] : pending) {
            const auto property = field(callee, "property");
            const auto member = identifier(property, source);
            if (node_type(fn) == "member_expression") {
                const auto receiver_name = field(fn, "object");
                const auto method = identifier(field(fn, "property"), source);
                if (method.empty() || node_type(receiver_name) != "identifier") continue;
                if (const auto cls = constructor({receiver_name}); !cls.symbol.empty()) {
                    const auto key = std::string(cls.symbol) + "." + std::string(method);
                    record("factory-call", {cls.module, key}, member, line_of(property), owner_of(callee));
                    continue;
                }
            }
            const auto name = identifier(fn, source);
            if (const auto it = definitions.find(name); it != definitions.end()) {
                if (ts_node_is_null(it->second) || !function_value(it->second) || hidden({fn, name, {}, {}}) ||
                    imports.contains(name)) continue;
                record("factory-call", {{}, name}, member, line_of(property), owner_of(callee));
            } else if (const auto type = constructor({fn}); !type.symbol.empty()) {
                record("factory-call", type, member, line_of(property), owner_of(callee));
            }
        }
    }

    void site(TSNode name, Word kind, Word chained = {}) {
        if (!collect_sites) return;
        Word member;
        if (node_type(name) == "member_expression") {
            member = identifier(field(name, "property"), source);
            if (member.empty()) return;
            name = field(name, "object");
        }
        if (node_type(name) != "identifier") return;
        const auto local = identifier(name, source);
        if (local.empty() || (kind == "source-jsx" && member.empty() &&
            !(local.front() >= 'A' && local.front() <= 'Z'))) return;
        sites.push_back({name, local, member, kind, chained});
    }

    TSNode lexical_scope(TSNode node) const {
        // Destructured parameters and loop variables can mask an import
        // without affecting uses in other functions. Unknown patterns stay
        // conservative, especially assignments and function-scoped var.
        for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, node = parent(node)) {
            const auto type = node_type(node);
            if (type == "formal_parameters") return parent(node);
            if (type == "arrow_function" || type == "catch_clause") return node;
            if (type == "for_in_statement" && (has_token(node, "const") || has_token(node, "let"))) return node;
            if (type == "lexical_declaration" && node_type(parent(node)) == "statement_block") return parent(node);
            if (type != "array_pattern" && type != "object_pattern" && type != "pair_pattern" &&
                type != "assignment_pattern" && type != "object_assignment_pattern" && type != "rest_pattern" &&
                type != "required_parameter" && type != "optional_parameter" && type != "variable_declarator")
                break;
        }
        return {};
    }

    void visit(TSNode node, const TSNode& enclosing, const TSNode& outer) {
        const auto type = node_type(node);
        receivers.observe(node, type, collect_sites, enclosing, outer);
        if (type == "import_specifier") {
            const auto name = identifier(field(node, "name"), source);
            const auto alias = identifier(field(node, "alias"), source);
            import_name(node, alias.empty() ? name : alias, name);
        } else if (type == "import_clause" && node_type(child(node, 0)) == "identifier") {
            import_name(node, identifier(child(node, 0), source), "default");
        } else if (type == "namespace_import") {
            import_name(node, identifier(child(node, 0), source), "*");
        } else if (type == "function_declaration" || script_class(type)) {
            definition(node, node, field(node, "name"));
        } else if (type == "variable_declarator") {
            definition(node, enclosing, field(node, "name"));
        } else if (type == "export_statement" && has_token(node, "default")) {
            const auto name = identifier(field(node, "value"), source);
            if (!name.empty()) exports.emplace_back(name, "default");
        } else if (type == "export_statement" && has_token(node, "*") && !has_token(node, "type")) {
            const auto from = module_name(node, source);
            if (!from.empty()) forwards.push_back({from, "*", "*", line_of(node)});
        } else if (type == "export_specifier") {
            const auto statement = outer;
            if (has_token(node, "type") || has_token(statement, "type")) return;
            const auto name = identifier(field(node, "name"), source);
            const auto alias = identifier(field(node, "alias"), source);
            if (name.empty()) return;
            if (ts_node_is_null(field(statement, "source"))) exports.emplace_back(name, alias.empty() ? name : alias);
            else if (const auto from = module_name(statement, source); !from.empty())
                forwards.push_back({from, name, alias.empty() ? name : alias, line_of(node)});
        } else if (type == "jsx_opening_element" || type == "jsx_self_closing_element" || type == "call_expression") {
            const bool call = type == "call_expression";
            auto name = field(node, call ? "function" : "name");
            // Some grammar versions parse await f<T>() as a call with
            // an await_expression callee. Never unwrap arbitrary expressions.
            if (call && node_type(name) == "await_expression" && !ts_node_is_null(field(node, "type_arguments")) &&
                ts_node_named_child_count(name) == 1 && node_type(child(name, 0)) == "identifier")
                name = child(name, 0);
            site(name, call ? "source-call" : "source-jsx",
                 call ? chained_method(name, enclosing, outer, source) : Word{});
        } else if (type == "new_expression") {
            site(field(node, "constructor"), "source-construct");
        } else if (type == "arguments" && node_type(enclosing) == "call_expression") {
            for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i)
                site(child(node, i), "source-callback");
        } else if (type == "jsx_expression" && node_type(enclosing) == "jsx_attribute") {
            site(child(node, 0), "source-jsx-prop");
        } else if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
            // Conservatively suppress an imported spelling if this file can
            // rebind it. Do not count property names or type annotations.
            const auto owner = enclosing;
            const auto kind = node_type(owner);
            if ((kind == "variable_declarator" || kind == "function_declaration" ||
                 script_class(kind)) && ts_node_eq(node, field(owner, "name"))) return;
            if (type == "shorthand_property_identifier_pattern" ||
                ts_node_eq(node, field(owner, "pattern")) || ts_node_eq(node, field(owner, "parameter")) ||
                ts_node_eq(node, field(owner, "name")) || kind == "array_pattern" || kind == "rest_pattern" ||
                kind == "formal_parameters" || kind == "catch_clause" ||
                (kind == "assignment_expression" && ts_node_eq(node, field(owner, "left"))) ||
                (kind == "pair_pattern" && ts_node_eq(field(owner, "value"), node)) ||
                ((kind == "assignment_pattern" || kind == "for_in_statement") && ts_node_eq(field(owner, "left"), node))) {
                if (kind != "import_specifier" && kind != "export_specifier" &&
                    kind != "jsx_opening_element" && kind != "jsx_closing_element" && kind != "jsx_self_closing_element")
                    if (const auto key = node_text(node, source); !key.empty()) {
                        if (const auto scope = lexical_scope(owner); !ts_node_is_null(scope)) {
                            hide(key, scope);
                        } else {
                            shadowed.insert(key);
                            rebound.insert(key);
                        }
                    }
            }
        }
    }

    // Only resolve a module constant at this use site. Parameter shadowing,
    // dynamic expressions, escapes and additional template slots stay unknown.
    Word literal_path(TSNode node) const {
        const auto text = node_text(node, source);
        if (node_type(node) != "string" || text.size() < 3 || text.size() > 242 ||
            text.find('\\') != Word::npos) return {};
        return text.substr(1, text.size() - 2);
    }

    Word prefix(TSNode node) const {
        if (node_type(node) != "identifier") return {};
        const auto key = identifier(node, source);
        const auto at = definitions.find(key);
        if (at == definitions.end() || imports.contains(key) || hidden({node, key, {}, {}}) ||
            node_type(at->second) != "variable_declarator" ||
            ts_node_end_byte(at->second) > ts_node_start_byte(node) ||
            !has_token(parent(at->second), "const")) return {};
        return literal_path(field(at->second, "value"));
    }

    std::string route_path(TSNode url) const {
        const auto text = node_text(url, source);
        if (text.size() < 3 || text.size() > 256) return {};
        if (node_type(url) == "string") return std::string(literal_path(url));
        Word base, suffix;
        if (node_type(url) == "binary_expression" && node_type(field(url, "operator")) == "+") {
            base = prefix(field(url, "left"));
            suffix = literal_path(field(url, "right"));
        } else if (node_type(url) == "template_string" && text.starts_with("`${")) {
            const auto slot = child(url, 0);
            if (node_type(slot) != "template_substitution" || ts_node_named_child_count(slot) != 1) return {};
            base = prefix(child(slot, 0));
            const auto end = ts_node_end_byte(slot) - ts_node_start_byte(url);
            if (end >= text.size()) return {};
            suffix = text.substr(end, text.size() - end - 1);
            if (suffix.empty()) return std::string(base);
        }
        if (base.empty() || suffix.empty()) return {};
        return std::string(base) + std::string(suffix);
    }

    // An imported HTTP helper is a convention, not proof of forwarding.
    // Keep it distinguishable from a fetch site on both sides of comparison.
    Word wrapper_verb(const Import& wrapper, TSNode args) const {
        const auto leaf = filename(wrapper.module);
        const auto module = leaf.substr(0, leaf.find_last_of('.'));
        if (module != "http" && module != "api" && module != "client" && module != "request") return {};
        const auto name = wrapper.symbol;
        const auto split = name.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        if (split == Word::npos) return {};
        const auto format = name.substr(split);
        if (format != "Json" && format != "JSON" && format != "Text" && format != "Empty") return {};
        const auto verb = name.substr(0, split);
        if (verb == "get") return "GET";
        if (verb == "post") return "POST";
        if (verb == "put") return "PUT";
        if (verb == "patch") return "PATCH";
        if (verb == "delete") return "DELETE";
        if (verb != "send" && verb != "request") return {};
        const auto method = literal_path(child(args, 1));
        if (method == "GET" || method == "POST" || method == "PUT" ||
            method == "PATCH" || method == "DELETE") return method;
        return {};
    }

    Word fetch_method(TSNode args) const {
        const auto count = list_arity(args);
        if (count == 1) return "GET";
        const auto options = list_item(args, 1);
        if (node_type(options) != "object" || count != 2) return "?";
        Word method;
        for (auto prop = child(options, 0); !ts_node_is_null(prop); prop = ts_node_next_named_sibling(prop)) {
            if (ts_node_is_extra(prop)) continue;
            // A spread, computed key or duplicate may override a literal.
            if (node_type(prop) != "pair") return "?";
            const auto key = field(prop, "key");
            const auto name = node_type(key) == "string" ? literal_path(key) : identifier(key, source);
            if (name.empty() || name == "__proto__") return "?";
            if (name != "method") continue;
            if (!method.empty()) return "?";
            method = literal_path(field(prop, "value"));
            if (method != "GET" && method != "POST" && method != "PUT" && method != "HEAD" &&
                method != "OPTIONS" && method != "PATCH" && method != "DELETE") return "?";
        }
        return method.empty() ? Word("?") : method;
    }

    // A function parameter hides a global request helper. Only a direct
    // return through a typed, imported request interface can be a path
    // hint. Its forwarding behavior and default verb remain unknown.
    bool request_parameter(const Site& site) const {
        if (site.local != "request" || shadowed.contains(site.local) || imports.contains(site.local)) return false;
        const auto call = parent(site.tag);
        auto statement = parent(call);
        if (node_type(statement) == "await_expression") statement = parent(statement);
        if (node_type(statement) != "return_statement" || node_type(parent(statement)) != "statement_block")
            return false;
        const auto fn = parent(parent(statement));
        if (node_type(fn) != "function_declaration" && node_type(fn) != "arrow_function" &&
            node_type(fn) != "function_expression") return false;
        const auto params = field(fn, "parameters");
        bool found = false;
        for (auto param = child(params, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param)) {
            if (ts_node_is_extra(param)) continue;
            const auto pattern = field(param, "pattern");
            if (node_type(pattern) != "identifier") return false;
            if (node_text(pattern, source) != site.local) continue;
            if (found || node_type(param) != "required_parameter") return false;
            const auto type = child(field(param, "type"), 0);
            if (node_type(type) != "type_identifier") return false;
            const auto imported = type_imports.find(node_text(type, source));
            if (imported == type_imports.end() || !imported->second.symbol.ends_with("Request")) return false;
            const auto leaf = filename(imported->second.module);
            const auto module = leaf.substr(0, leaf.find_last_of('.'));
            if (module != "api" && module != "client" && module != "http" && module != "request") return false;
            found = true;
        }
        return found;
    }

    void http(const Observations& out, const Site& site, bool contracts) const {
        if (site.kind != "source-call" || !site.member.empty() ||
            definitions.contains(site.local) || type_imports.contains(site.local)) return;
        const bool scoped = hidden(site);
        if (scoped && (!contracts || !request_parameter(site))) return;
        const auto it = imports.find(site.local);
        // A local module may export a function named fetch that performs
        // no I/O. Resolve imported calls by public binding, never by alias.
        const bool global = it == imports.end();
        const bool fetch = global ? site.local == "fetch" :
            (it->second.module == "node-fetch" && it->second.symbol == "default") ||
            (it->second.module == "undici" && it->second.symbol == "fetch");
        const bool direct = fetch || (global && site.local == "request");
        if (!direct && it == imports.end()) return;
        auto call = parent(site.tag);
        if (node_type(call) == "await_expression") call = parent(call);
        const auto args = field(call, "arguments");
        if (ts_node_is_null(args)) return;
        const Word verb = direct ? (fetch ? fetch_method(args) : Word("?"))
                                 : wrapper_verb(it->second, args);
        if (verb.empty()) return;
        const auto url = list_item(args, 0);
        const auto path = contracts && node_type(url) == "identifier" ? std::string(prefix(url)) : route_path(url);
        route(out, url, verb, path, direct && !scoped ? "http-client" : "http-client-hint");
    }

    void triggers(const Observations& out) const {
        std::set<Word> wrappers;
        for (const auto& site : sites) {
            if (site.kind != "source-call" || site.member != "trigger") continue;
            auto fn = parent(site.tag);
            for (unsigned n = 0; n < 32 && !ts_node_is_null(fn); ++n, fn = parent(fn)) {
                if (node_type(fn) != "arrow_function") continue;
                const auto arg = child(field(fn, "parameters"), 0);
                auto param = field(arg, "pattern");
                if (ts_node_is_null(param)) param = field(fn, "parameter");
                if (identifier(param, source) != site.local) continue;
                const auto owner = parent(fn);
                const auto wrapper = identifier(field(owner, "name"), source);
                if (definitions.contains(wrapper) && ts_node_eq(definitions.at(wrapper), owner) &&
                    has_token(parent(owner), "const") && !rebound.contains(wrapper)) wrappers.insert(wrapper);
                break;
            }
        }
        for (const auto& site : sites) {
            if (site.kind != "source-call" || !site.member.empty() || !wrappers.contains(site.local)) continue;
            auto value = child(field(parent(site.tag), "arguments"), 0);
            const auto target = identifier(value, source);
            if (target.empty() || shadowed.contains(target) || definitions.contains(target) || scopes.contains(target) || imports.contains(target)) continue;
            out.relation(SyntaxRelationDomain::trigger_argument, value, target, false);
        }
    }

    void walk(TSNode root) {
        TreeCursor cursor(root);
        // The C API's ts_node_parent starts at the root. Borrow the current
        // cursor path for the common case instead of repeating that traversal.
        std::array<TSNode, kPathDepthLimit> ancestors{};
        unsigned depth = 0;
        for (;;) {
            const auto node = ts_tree_cursor_current_node(cursor.get());
            // A missing token can invalidate nested calls and their owners.
            // Still visit bindings in that statement to detect shadowing.
            if (depth == 1) collect_sites = !ts_node_has_error(node);
            if (ts_node_is_named(node)) {
                const auto enclosing = !depth ? TSNode{} :
                    depth <= ancestors.size() ? ancestors[depth - 1] : parent(node);
                const auto outer = depth < 2 ? TSNode{} :
                    depth <= ancestors.size() + 1 ? ancestors[depth - 2] : parent(enclosing);
                visit(node, enclosing, outer);
            }
            if (ts_tree_cursor_goto_first_child(cursor.get())) {
                if (depth < ancestors.size()) ancestors[depth] = node;
                ++depth;
                continue;
            }
            while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
                if (!ts_tree_cursor_goto_parent(cursor.get())) return;
                --depth;
            }
        }
    }
};
}

// Walk only module statements and their immediate clauses. In particular an
// export inside a namespace is not an export of this module.
ScriptInterface collect_script_exports(TSNode root, Word source) {
    ScriptInterface result;
    auto left = kObservationLimit;
    auto each = [&](TSNode node, auto visit) {
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            if (!left) { result.complete = false; return; }
            --left;
            const auto item = child(node, i);
            if (node_type(item) != "comment") visit(item);
        }
    };
    const auto add = [&](auto& list, Word name, Word original, Word module, Word kind, TSNode node, bool type) {
        if (name.empty() || original.empty()) { result.complete = false; return; }
        list.push_back({std::string(name), std::string(original), std::string(module),
                        std::string(kind), line_of(node), end_line_of(node), type});
    };
    each(root, [&](TSNode node) {
        const auto tag = node_type(node);
        const bool exported = tag == "export_statement";
        const auto from = module_name(node, source);
        if (!ts_node_is_null(field(node, "source")) && from.empty()) { result.complete = false; return; }
        if (tag == "import_statement") {
            const auto clause = child(node, 0);
            if (node_type(clause) != "import_clause") return;
            const bool type = has_token(node, "type");
            each(clause, [&](TSNode item) {
                if (node_type(item) == "identifier")
                    add(result.locals, identifier(item, source), "default", from, "import", item, type);
                if (node_type(item) != "named_imports") return;
                each(item, [&](TSNode spec) {
                    const auto original = identifier(field(spec, "name"), source);
                    const auto alias = field(spec, "alias");
                    add(result.locals, ts_node_is_null(alias) ? original : identifier(alias, source), original,
                        from, "import", spec, type || has_token(spec, "type"));
                });
            });
            return;
        }
        const auto decl = exported ? field(node, "declaration") : node;
        const bool primary = exported && has_token(node, "default");
        if (exported && ts_node_is_null(decl)) {
            const bool type = has_token(node, "type");
            if (primary) {
                const auto value = field(node, "value");
                if (node_type(value) == "identifier")
                    add(result.exports, "default", identifier(value, source), {}, "local", node, false);
                else if (!ts_node_is_null(value))
                    add(result.exports, "default", "default", {}, "expression", node, false);
                else result.complete = false;
                return;
            }
            bool clause = false;
            each(node, [&](TSNode item) {
                if (node_type(item) != "export_clause") return;
                clause = true;
                each(item, [&](TSNode spec) {
                    const auto original = identifier(field(spec, "name"), source);
                    const auto alias = field(spec, "alias");
                    add(result.exports, ts_node_is_null(alias) ? original : identifier(alias, source), original,
                        from, from.empty() ? "local" : "forward", spec, type || has_token(spec, "type"));
                });
            });
            if (!clause) {
                if (has_token(node, "*") && !from.empty())
                    add(result.exports, "*", "*", from, "star", node, type);
                else result.complete = false;
            }
            return;
        }
        const auto kind = node_type(decl);
        // An overload signature is not another implementation. Retain it
        // only if no body with that name is present in this module.
        if (kind == "function_signature") {
            const auto name = identifier(field(decl, "name"), source);
            add(result.locals, name, name, {}, kind, decl, false);
            if (exported) add(result.exports, primary ? "default" : name, name, {}, "signature", node, false);
            return;
        }
        const bool type = kind == "interface_declaration" || kind == "type_alias_declaration";
        auto define = [&](TSNode item) {
            const auto name = identifier(field(item, "name"), source);
            if (name.empty()) {
                if (exported) result.complete = false;
                return;
            }
            add(result.locals, name, name, {}, node_type(item), item, type);
            if (exported) add(result.exports, primary ? "default" : name, name, {}, "local", node, type);
        };
        if (kind == "lexical_declaration" || kind == "variable_declaration") {
            each(decl, [&](TSNode item) { if (node_type(item) == "variable_declarator") define(item); });
        } else if (type || kind == "function_declaration" || script_class(kind) || kind == "enum_declaration" ||
                   kind == "generator_function_declaration") define(decl);
        else if (exported) result.complete = false;
    });
    std::set<std::string> implementations;
    for (const auto& item : result.locals)
        if (item.kind == "function_declaration") implementations.insert(item.name);
    std::erase_if(result.exports, [&](const auto& item) {
        return item.kind == "signature" && implementations.contains(item.original);
    });
    std::erase_if(result.locals, [&](const auto& item) {
        return item.kind == "function_signature" && implementations.contains(item.name);
    });
    return result;
}

void inspect_script_links(const Observations& out, TSNode root, bool contracts) {
    // The normal syntax walk already bounded and validated this tree.
    Module module(out.content);
    module.walk(root);
    const bool partial = !out.facts.complete;
    if (!partial && out.content.find(".trigger") != Word::npos) module.triggers(out);
    auto use = [&](Word spec, Word name, Word exported, Word kind, int line, Owner owner = {}) {
        if (out.facts.script.size() >= kObservationLimit) { out.facts.complete = false; return; }
        out.facts.script.push_back({std::string(spec), std::string(name), std::string(exported), std::string(kind), line,
                                    std::string(owner.name), owner.line});
    };
    if (!partial)
        for (const auto& item : module.forwards) use(item.module, item.name, item.exported, "forward", item.line);
    for (const auto& [local, exported] : module.exports) {
        const auto it = module.definitions.find(local);
        if (it != module.definitions.end() && !ts_node_is_null(it->second) && !module.imports.contains(local)) {
            auto range = it->second;
            if (partial && ts_node_has_error(range) && node_type(range) == "variable_declarator" &&
                node_type(field(range, "value")) == "call_expression" && line_of(range) == end_line_of(range))
                range = field(range, "name");
            out.relation(SyntaxRelationDomain::script_export, range, local, true, exported,
                         function_value(it->second) ? "function-value" : "script-binding");
        } else if (const auto imported = module.imports.find(local); !partial && imported != module.imports.end() &&
                 !module.shadowed.contains(local) && imported->second.symbol != "*")
            use(imported->second.module, imported->second.symbol, exported, "forward", 1);
    }
    std::set<Word> locals;
    // Preserve the existing call/JSX budget before considering additional
    // sites. Only referenced local names need a declaration binding.
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (const auto& site : module.sites) {
            const auto it = module.imports.find(site.local);
            const bool primary = site.kind == "source-call" || site.kind == "source-jsx";
            if (!partial && pass == 0 && primary) module.http(out, site, contracts);
            const unsigned priority = !primary ? 2 : it == module.imports.end() ? 1 : 0;
            if (pass != priority || module.hidden(site)) continue;
            if (out.facts.script.size() >= kObservationLimit) { out.facts.complete = false; break; }
            const auto local = module.definitions.find(site.local);
            const auto chained = !partial && site.kind == "source-call" && site.member.empty()
                ? site.chained : Word{};
            if (it != module.imports.end()) {
                if (local != module.definitions.end()) continue;
                const auto& [module_path, symbol] = it->second;
                if ((symbol == "*") != !site.member.empty()) continue;
                use(module_path, site.member.empty() ? symbol : site.member, chained, site.kind,
                    line_of(site.tag), module.owner_of(site.tag));
            } else if (local != module.definitions.end() && !ts_node_is_null(local->second) && site.member.empty()) {
                if (partial && ts_node_has_error(local->second)) continue;
                // A CommonJS import is an alias, not a local implementation.
                const auto value = field(local->second, "value");
                if (node_type(value) == "call_expression" &&
                    identifier(field(value, "function"), module.source) == "require") continue;
                const bool callable = function_value(local->second);
                if (!primary && site.kind != "source-construct" && !callable) continue;
                if (locals.insert(site.local).second)
                    out.relation(SyntaxRelationDomain::script_export, local->second, site.local, true, {},
                                 callable ? "function-value" : "script-binding");
                use({}, site.local, chained, site.kind, line_of(site.tag), module.owner_of(site.tag));
            }
        }
        if (out.facts.script.size() >= kObservationLimit && !out.facts.complete) break;
    }
    // Reuse only remaining structural slots. Even when an import-heavy file
    // filled its script site list, a complete tree can still prove methods.
    if (!partial) module.method_links(out, locals);
}
} // namespace shin::context::structure
