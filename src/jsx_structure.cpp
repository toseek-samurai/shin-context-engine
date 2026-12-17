#include "structure_syntax_detail.h"

#include <map>
#include <set>

namespace shin::context::structure {
namespace {
using Word = std::string_view;
struct Import { Word module, symbol; };
struct Site { TSNode tag; Word local, member, kind; };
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
    std::map<Word, Import> imports;
    std::map<Word, TSNode> definitions;
    std::vector<std::pair<Word, Word>> exports;
    std::set<Word> shadowed;
    std::set<Word> rebound;
    // Sorted disjoint intervals for each shadowed spelling.
    std::map<Word, std::vector<std::pair<uint32_t, uint32_t>>> scopes;
    std::vector<Site> sites;
    std::vector<Forward> forwards;
    bool collect_sites = true;

    explicit Module(Word text) : source(text) {}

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
        if (ts_node_is_null(statement) || has_token(statement, "type") || has_token(node, "type")) return;
        const auto module = module_name(statement, source);
        if (module.empty()) return;
        if (!imports.emplace(local, Import{module, symbol}).second) shadowed.insert(local);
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

    // Only a named top-level function or the direct initializer of a
    // module variable can own another hop. Do not skip nested callbacks
    // and attribute their calls to the enclosing exported function.
    Owner owner_of(TSNode node) const {
        for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, node = parent(node)) {
            const auto kind = node_type(node);
            if (kind == "method_definition" || kind == "generator_function" ||
                kind == "generator_function_declaration" || kind == "class_declaration") break;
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

    void site(TSNode name, Word kind) {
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
        sites.push_back({name, local, member, kind});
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

    void visit(TSNode node) {
        const auto type = node_type(node);
        if (type == "import_specifier") {
            const auto name = identifier(field(node, "name"), source);
            const auto alias = identifier(field(node, "alias"), source);
            import_name(node, alias.empty() ? name : alias, name);
        } else if (type == "import_clause" && node_type(child(node, 0)) == "identifier") {
            import_name(node, identifier(child(node, 0), source), "default");
        } else if (type == "namespace_import") {
            import_name(node, identifier(child(node, 0), source), "*");
        } else if (type == "function_declaration" || type == "class_declaration") {
            definition(node, node, field(node, "name"));
        } else if (type == "variable_declarator") {
            definition(node, parent(node), field(node, "name"));
        } else if (type == "export_statement" && has_token(node, "default")) {
            const auto name = identifier(field(node, "value"), source);
            if (!name.empty()) exports.emplace_back(name, "default");
        } else if (type == "export_statement" && has_token(node, "*") && !has_token(node, "type")) {
            const auto from = module_name(node, source);
            if (!from.empty()) forwards.push_back({from, "*", "*", line_of(node)});
        } else if (type == "export_specifier") {
            const auto statement = parent(parent(node));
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
            site(name, call ? "source-call" : "source-jsx");
        } else if (type == "new_expression") {
            site(field(node, "constructor"), "source-construct");
        } else if (type == "arguments" && node_type(parent(node)) == "call_expression") {
            for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i)
                site(child(node, i), "source-callback");
        } else if (type == "jsx_expression" && node_type(parent(node)) == "jsx_attribute") {
            site(child(node, 0), "source-jsx-prop");
        } else if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
            // Conservatively suppress an imported spelling if this file can
            // rebind it. Do not count property names or type annotations.
            const auto owner = parent(node);
            const auto kind = node_type(owner);
            if ((kind == "variable_declarator" || kind == "function_declaration" ||
                 kind == "class_declaration") && ts_node_eq(node, field(owner, "name"))) return;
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

    void http(const Observations& out, const Site& site) const {
        if (site.kind != "source-call" || !site.member.empty() || (site.local != "fetch" && site.local != "request")) return;
        const auto args = field(parent(site.tag), "arguments");
        auto url = child(args, 0);
        auto text = node_text(url, source);
        if (text.size() < 3 || text.size() > 256) return;
        const auto verb = site.local == "fetch" && ts_node_named_child_count(args) == 1 ? "GET" : "?";
        if (node_type(url) == "string") {
            route(out, url, verb, text.substr(1, text.size()-2), "http-client");
        } else if (node_type(url) == "template_string" && text.starts_with("`${")) {
            const auto end = text.find('}');
            if (end == Word::npos) return;
            const auto key = text.substr(3, end-3);
            auto at = definitions.find(key);
            if (at == definitions.end() || rebound.contains(key) || ts_node_is_null(at->second) ||
                !has_token(parent(at->second), "const")) return;
            auto prefix = field(at->second, "value");
            auto literal = node_text(prefix, source);
            if (node_type(prefix) != "string" || literal.size() < 3) return;
            route(out, url, verb, std::string(literal.substr(1, literal.size()-2)) +
                  std::string(text.substr(end+1, text.size()-end-2)), "http-client");
        }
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
        unsigned depth = 0;
        for (;;) {
            const auto node = ts_tree_cursor_current_node(cursor.get());
            // A missing token can invalidate nested calls and their owners.
            // Still visit bindings in that statement to detect shadowing.
            if (depth == 1) collect_sites = !ts_node_has_error(node);
            visit(node);
            if (ts_tree_cursor_goto_first_child(cursor.get())) {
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

void inspect_script_links(const Observations& out, TSNode root) {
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
            if (!partial && pass == 0 && primary) module.http(out, site);
            const unsigned priority = !primary ? 2 : it == module.imports.end() ? 1 : 0;
            if (pass != priority || module.hidden(site)) continue;
            if (out.facts.script.size() >= kObservationLimit) { out.facts.complete = false; return; }
            const auto local = module.definitions.find(site.local);
            if (it != module.imports.end()) {
                if (local != module.definitions.end()) continue;
                const auto& [module_path, symbol] = it->second;
                if ((symbol == "*") != !site.member.empty()) continue;
                use(module_path, site.member.empty() ? symbol : site.member, {}, site.kind,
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
                use({}, site.local, {}, site.kind, line_of(site.tag), module.owner_of(site.tag));
            }
        }
    }
}
} // namespace shin::context::structure
