#include "structure_syntax_detail.h"

namespace shin::context::structure {
namespace {
// No preprocessing. A tag-like spelling only narrows the acceptable
// parser error. It says nothing about what the token expands to.
bool tag(std::string_view word) {
    return word.size() >= 2 && word.size() <= 80 &&
        word.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != word.npos &&
        word.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == word.npos;
}

bool permitted_error(TSNode error, TSNode function, TSNode declarator, TSNode parameters,
                     std::string_view source) {
    const auto token = child(error, 0);
    if (ts_node_child_count(error) != 1 || node_type(token) != "identifier" ||
        ts_node_start_byte(token) != ts_node_start_byte(error) ||
        ts_node_end_byte(token) != ts_node_end_byte(error) || node_text(token, source).empty()) return false;
    const auto container = parent(error);
    if (ts_node_eq(container, function)) {
        const auto type = field(function, "type");
        return !ts_node_is_null(type) && ts_node_end_byte(type) <= ts_node_start_byte(error) &&
            ts_node_end_byte(error) <= ts_node_start_byte(declarator) &&
            (tag(node_text(type, source)) || tag(node_text(token, source)));
    }
    // T *annotation argument can be parsed as T *annotation and one
    // unexpected identifier. Neither spelling becomes a parameter binding.
    if (node_type(container) == "pointer_declarator") {
        const auto parameter = parent(container), name = field(container, "declarator");
        return node_type(parameter) == "parameter_declaration" && ts_node_eq(parent(parameter), parameters) &&
            node_type(name) == "identifier" && ts_node_end_byte(error) <= ts_node_start_byte(name) &&
            tag(node_text(token, source));
    }
    if (!ts_node_eq(container, parameters)) return false;
    const auto parameter = ts_node_prev_sibling(error);
    const auto pointer = field(parameter, "declarator");
    if (node_type(parameter) != "parameter_declaration" || node_type(pointer) != "pointer_declarator")
        return false;
    const auto marker = field(pointer, "declarator");
    const auto word = node_text(marker, source);
    return node_type(marker) == "identifier" && ts_node_end_byte(marker) == ts_node_end_byte(parameter) &&
        (tag(word) || word.find('_') != word.npos);
}

bool clean_scope(TSNode node) {
    for (int depth = 0; depth < 64; ++depth) {
        node = parent(node);
        const auto type = node_type(node);
        if (type == "translation_unit") return true;
        if (type != "namespace_definition" && type != "declaration_list" &&
            type != "class_specifier" && type != "struct_specifier" && type != "field_declaration_list" &&
            type != "template_declaration" && type != "linkage_specification" &&
            type != "preproc_if" && type != "preproc_ifdef" && type != "preproc_else" &&
            type != "preproc_elif") return false;
    }
    return false;
}
} // namespace

NativeBody native_body(TSNode node, std::string_view source) {
    if (node_type(node) != "function_definition" || !ts_node_has_error(node) ||
        end_line_of(node) - line_of(node) >= 160) return {};
    const auto body = field(node, "body");
    if (node_type(body) != "compound_statement" || ts_node_has_error(body) ||
        ts_node_end_byte(body) != ts_node_end_byte(node) || ts_node_child_count(body) < 2 ||
        node_text(ts_node_child(body, 0), source) != "{" ||
        node_text(ts_node_child(body, ts_node_child_count(body) - 1), source) != "}") return {};
    const auto declarator = field(node, "declarator");
    auto function = declarator;
    for (int i = 0; i < 8 && (node_type(function) == "pointer_declarator" ||
                              node_type(function) == "reference_declarator"); ++i)
        function = field(function, "declarator");
    const auto name = field(function, "declarator"), parameters = field(function, "parameters");
    if (node_type(function) != "function_declarator" || node_type(parameters) != "parameter_list" ||
        (node_type(name) != "identifier" && node_type(name) != "qualified_identifier" &&
         node_type(name) != "field_identifier") || ts_node_has_error(name) ||
        node_text(name, source).find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:") != source.npos) return {};
    const NativeBody range{int(ts_node_start_byte(node)), int(ts_node_start_byte(name)),
        int(ts_node_end_byte(name)), int(ts_node_start_byte(body)), int(ts_node_end_byte(body))};
    if (!range.valid() || !clean_scope(node)) return {};

    // Inspect every damaged branch of the header. Missing punctuation,
    // error recovery inside an expression and ambiguous declarators fail closed.
    TreeCursor cursor(node);
    unsigned errors = 0;
    for (unsigned visited = 0; visited < 256; ++visited) {
        const auto part = ts_tree_cursor_current_node(cursor.get());
        if (ts_node_is_missing(part)) return {};
        if (ts_node_is_error(part)) {
            if (!permitted_error(part, node, declarator, parameters, source)) return {};
            ++errors;
        } else if (ts_node_has_error(part) && ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
            if (!ts_tree_cursor_goto_parent(cursor.get())) return errors ? range : NativeBody{};
    }
    return {};
}
} // namespace shin::context::structure
