#include "structure_syntax_detail.h"
#include <map>

namespace shin::context::structure {
namespace {

struct PythonName {
    const SyntaxDeclaration* declaration = nullptr;
    TSNode alias{};
    std::string_view imported{};
    std::string_view module{};
    bool unique = true;
};

bool python_identifier(std::string_view name) {
    return name.size() <= 160 && !name.empty() && !(name.front() >= '0' && name.front() <= '9') &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
           });
}

void add_python_imports(const Observations& out, TSNode statement, std::map<std::string_view, PythonName>& names) {
    const auto module = field(statement, "module_name");
    if (node_type(module) != "relative_import") return;
    // The prefix and module are separate syntax nodes, so comments and
    // whitespace around the dot cannot be mistaken for a module component.
    const auto prefix = node_text(child(module, 0), out.content);
    const auto tail = node_text(child(module, 1), out.content);
    const std::string relative = std::string(prefix) + std::string(tail);
    const auto relative_name = node_text(module, out.content);
    if (relative != relative_name || !relative_name.starts_with('.') || literal(relative_name, true).empty()) return;
    for (uint32_t i = 0; i < ts_node_child_count(statement); ++i) {
        const auto label = ts_node_field_name_for_child(statement, i);
        if (!label || std::string_view(label) != "name") continue;
        const auto name_node = ts_node_child(statement, i);
        const bool renamed = node_type(name_node) == "aliased_import";
        const auto imported = renamed ? field(name_node, "name") : name_node;
        const auto alias = renamed ? field(name_node, "alias") : child(imported, 0);
        const auto name = node_text(imported, out.content);
        const auto local = node_text(alias, out.content);
        if (!python_identifier(name) || !python_identifier(local)) continue;
        out.relation(SyntaxRelationDomain::python_symbol, name_node, name, false, relative_name, "source-import");
        const auto [at, inserted] = names.try_emplace(local, PythonName{nullptr, alias, name, relative_name});
        if (!inserted) at->second.unique = false;
        if (out.exhausted()) return;
    }
}

std::string_view kotlin_name(TSNode name, std::string_view content) {
    auto text = node_text(name, content);
    if (text.size() >= 2 && text.front() == '`' && text.back() == '`') return text.substr(1, text.size() - 2);
    return text;
}

bool kotlin_test_annotation(TSNode declaration, std::string_view content) {
    const auto modifiers = child(declaration, 0);
    if (node_type(modifiers) != "modifiers") return false;
    for (auto annotation = child(modifiers, 0); !ts_node_is_null(annotation); annotation = ts_node_next_named_sibling(annotation)) {
        if (node_type(annotation) != "annotation") continue;
        auto name = node_text(annotation, content);
        name = name.substr(0, name.find('('));
        const auto separator = name.find_last_of("@.");
        name.remove_prefix(separator == std::string_view::npos ? 0 : separator + 1);
        if (name == "Test" || name == "ParameterizedTest" || name == "RepeatedTest" || name == "TestFactory") return true;
    }
    return false;
}

std::string_view kotlin_class_kind(TSNode declaration) {
    for (uint32_t i = 0; i < ts_node_child_count(declaration); ++i) {
        const auto type = node_type(ts_node_child(declaration, i));
        if (type == "interface") return "interface";
        if (type == "enum_class_body") return "enum";
    }
    return "class";
}

}  // namespace

void inspect_python(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    if (type == "import_from_statement" || type == "import_statement") {
        const auto name = field(node, type == "import_from_statement" ? "module_name" : "name");
        out.declaration(node, name, node_text(name, out.content), "import");
    } else if (type == "function_definition" || type == "class_definition") {
        const auto name = field(node, "name");
        const auto envelope = parent(node);
        const auto range = node_type(envelope) == "decorated_definition" ? envelope : node;
        out.declaration(range, name, node_text(name, out.content), type == "class_definition" ? "class" : "function",
                        node_type(parent(range)) == "module");
    }
}

void inspect_python_links(const Observations& out, TSNode root) {
    std::map<std::string_view, PythonName> names;
    for (const auto& declaration : out.facts.declarations) {
        if (!declaration.top_level || !python_identifier(declaration.name)) continue;
        const auto [at, inserted] = names.try_emplace(declaration.name, PythonName{&declaration});
        if (!inserted) at->second.unique = false;
    }
    for (auto statement = child(root, 0); !ts_node_is_null(statement); statement = ts_node_next_named_sibling(statement)) {
        if (node_type(statement) == "import_from_statement") add_python_imports(out, statement, names);
        if (out.exhausted()) return;
    }
    if (names.empty()) return;

    // Use a single bounded visit of the already accepted tree. Another
    // occurrence outside a direct call or declaration may bind the name in
    // a lexical scope, so it cannot support a provably unique call edge.
    struct Call { TSNode node; const PythonName* target; };
    std::vector<Call> calls;
    TreeCursor cursor(root);
    bool wildcard = false;
    bool complete = true;
    for (;;) {
        const auto node = ts_tree_cursor_current_node(cursor.get());
        const auto type = node_type(node);
        if (type == "wildcard_import") wildcard = true;
        if (type == "identifier") {
            const auto at = names.find(node_text(node, out.content));
            if (at != names.end() && at->second.unique) {
                auto& name = at->second;
                const auto owner = parent(node);
                const bool own_name = name.declaration ? ts_node_start_byte(node) == name.declaration->byte_offset
                                                       : ts_node_eq(name.alias, node);
                const bool call = node_type(owner) == "call" && ts_node_eq(field(owner, "function"), node);
                const bool member = node_type(owner) == "attribute" && ts_node_eq(field(owner, "attribute"), node);
                if (!own_name && !call && !member) name.unique = false;
                if (call && !name.declaration && ts_node_start_byte(node) >= ts_node_end_byte(name.alias)) {
                    if (calls.size() < kObservationLimit) calls.push_back({owner, &name});
                    else complete = false;
                }
            }
        }
        if (ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
            if (!ts_tree_cursor_goto_parent(cursor.get())) break;
        }
        if (ts_node_eq(ts_tree_cursor_current_node(cursor.get()), root)) break;
    }
    out.facts.complete = out.facts.complete && complete;
    if (wildcard) return;
    for (const auto& [name, entry] : names) {
        if (out.exhausted()) return;
        if (!entry.unique || !entry.declaration) continue;
        const auto& declaration = *entry.declaration;
        out.facts.relations.push_back({SyntaxRelationDomain::python_symbol, std::string(name),
                                      declaration.start_line, declaration.end_line, true});
    }
    for (const auto& call : calls) {
        if (call.target->unique) out.relation(SyntaxRelationDomain::python_symbol, call.node,
            call.target->imported, false, call.target->module, "source-call");
    }
}

void inspect_kotlin(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    if (type == "class_declaration" || type == "object_declaration" || type == "type_alias" ||
        type == "function_declaration") {
        const auto name = field(node, type == "type_alias" ? "type" : "name");
        const auto kind = type == "class_declaration" ? kotlin_class_kind(node) :
            type == "type_alias" ? "typealias" : type.substr(0, type.find('_'));
        const auto symbol = kotlin_name(name, out.content);
        out.declaration(node, name, symbol, kind);
        if (type == "function_declaration" && kotlin_test_annotation(node, out.content))
            out.declaration(node, name, symbol, "test-case");
    } else if (type == "property_declaration") {
        for (auto variable = child(node, 0); !ts_node_is_null(variable); variable = ts_node_next_named_sibling(variable)) {
            if (node_type(variable) != "variable_declaration") continue;
            const auto name = child(variable, 0);
            if (node_type(name) == "identifier") out.declaration(node, name, kotlin_name(name, out.content), "property");
            break;
        }
    }
}

}  // namespace shin::context::structure
