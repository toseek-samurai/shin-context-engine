#include "structure_syntax_detail.h"

#include <map>
#include <set>

namespace shin::context::structure {
namespace {
using Word = std::string_view;
struct Import { Word module, symbol; };
struct Site { TSNode tag; Word local, member; };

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

// Only module-local, statically named JSX. Bind after visiting the complete
// tree so a later import or local declaration cannot change an earlier guess.
struct Module {
    Word source;
    std::map<Word, Import> imports;
    std::map<Word, TSNode> definitions;
    std::vector<std::pair<Word, Word>> exports;
    std::set<Word> shadowed;
    std::vector<Site> sites;

    explicit Module(Word text) : source(text) {}

    void import_name(TSNode node, Word local, Word symbol) {
        if (local.empty() || symbol.empty()) return;
        auto statement = parent(node);
        while (!ts_node_is_null(statement) && node_type(statement) != "import_statement")
            statement = parent(statement);
        if (ts_node_is_null(statement) || has_token(statement, "type") || has_token(node, "type")) return;
        const auto path = node_text(field(statement, "source"), source);
        if (path.size() < 3 || path.size() > 514 || path.find_first_of("\\\r\n") != Word::npos) return;
        const auto module = path.substr(1, path.size() - 2);
        if (!module.starts_with("./") && !module.starts_with("../")) return;
        if (!imports.emplace(local, Import{module, symbol}).second) shadowed.insert(local);
    }

    void definition(TSNode node, TSNode range, TSNode name) {
        const auto local = identifier(name, source);
        if (local.empty()) return;
        shadowed.insert(local);
        const auto owner = parent(range);
        const bool exported = node_type(owner) == "export_statement";
        if (node_type(exported ? parent(owner) : owner) != "program") return;
        if (!definitions.emplace(local, node).second) definitions[local] = {};
        if (exported) exports.emplace_back(local, has_token(owner, "default") ? "default" : local);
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
        } else if (type == "export_specifier") {
            const auto statement = parent(parent(node));
            if (!ts_node_is_null(field(statement, "source")) || has_token(node, "type") || has_token(statement, "type")) return;
            const auto name = identifier(field(node, "name"), source);
            const auto alias = identifier(field(node, "alias"), source);
            if (!name.empty()) exports.emplace_back(name, alias.empty() ? name : alias);
        } else if (type == "jsx_opening_element" || type == "jsx_self_closing_element") {
            auto name = field(node, "name");
            Word member;
            if (node_type(name) == "member_expression") {
                member = identifier(field(name, "property"), source);
                if (member.empty()) return;
                name = field(name, "object");
            }
            const auto local = identifier(name, source);
            if (!local.empty() && (!member.empty() || (local.front() >= 'A' && local.front() <= 'Z')))
                sites.push_back({name, local, member});
        } else if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
            // Conservatively suppress an imported spelling if this file can
            // rebind it. Do not count property names or type annotations.
            const auto owner = parent(node);
            const auto kind = node_type(owner);
            if (type == "shorthand_property_identifier_pattern" ||
                ts_node_eq(node, field(owner, "pattern")) || ts_node_eq(node, field(owner, "parameter")) ||
                ts_node_eq(node, field(owner, "name")) || kind == "array_pattern" || kind == "rest_pattern" ||
                (kind == "pair_pattern" && ts_node_eq(field(owner, "value"), node)) ||
                ((kind == "assignment_pattern" || kind == "for_in_statement") && ts_node_eq(field(owner, "left"), node))) {
                if (kind != "import_specifier" && kind != "export_specifier" &&
                    kind != "jsx_opening_element" && kind != "jsx_closing_element" && kind != "jsx_self_closing_element")
                    shadowed.insert(node_text(node, source));
            }
        }
    }

    void walk(TSNode root) {
        TreeCursor cursor(root);
        for (;;) {
            visit(ts_tree_cursor_current_node(cursor.get()));
            if (ts_tree_cursor_goto_first_child(cursor.get())) continue;
            while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
                if (!ts_tree_cursor_goto_parent(cursor.get())) return;
        }
    }
};
}

void inspect_jsx_links(const Observations& out, TSNode root) {
    // The normal syntax walk already bounded and validated this tree.
    Module module(out.content);
    module.walk(root);
    for (const auto& [local, exported] : module.exports) {
        const auto it = module.definitions.find(local);
        if (it != module.definitions.end() && !ts_node_is_null(it->second))
            out.relation(SyntaxRelationDomain::jsx_symbol, it->second, local, true, exported);
    }
    for (const auto& site : module.sites) {
        const auto it = module.imports.find(site.local);
        if (it == module.imports.end() || module.shadowed.contains(site.local)) continue;
        const auto& [module_path, symbol] = it->second;
        if ((symbol == "*") != !site.member.empty()) continue;
        out.relation(SyntaxRelationDomain::jsx_symbol, site.tag,
                     site.member.empty() ? symbol : site.member, false, module_path, "source-jsx");
    }
}
} // namespace shin::context::structure
