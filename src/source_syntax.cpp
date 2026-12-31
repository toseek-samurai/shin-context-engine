#include "source_syntax.h"
#include "script_surface.h"
#include <set>
#include "structure_syntax_detail.h"
#include "objc_syntax.h"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>

extern "C" const TSLanguage *tree_sitter_java(void);
extern "C" const TSLanguage *tree_sitter_typescript(void);
extern "C" const TSLanguage *tree_sitter_tsx(void);
extern "C" const TSLanguage *tree_sitter_c(void);
extern "C" const TSLanguage *tree_sitter_cpp(void);
extern "C" const TSLanguage *tree_sitter_objcpp(void);

namespace shin::context {
namespace {

constexpr std::size_t kMaxSourceBytes = 1024U * 1024U;
constexpr std::size_t kMaxChunkSourceBytes = 2U * 1024U * 1024U;
static_assert(kMaxSourceBytes <= UINT32_MAX && kMaxSourceBytes <= kMaxChunkSourceBytes);
constexpr std::size_t kMaxSyntaxNodes = 200000;
constexpr std::size_t kMaxProgressCallbacks = 100000;
constexpr uint32_t kInputChunkBytes = 4096;

enum class SyntaxLanguage {
    Unsupported,
    Java,
    TypeScript,
    Tsx,
    C,
    Cpp,
    ObjC,
    ObjCpp,
    Structure,
};

struct ParseInput {
    std::string_view content;
    std::size_t progress_callbacks = 0;
    bool cancelled = false;
    bool parser_failed = false;
    std::size_t syntax_nodes = 0;
};

using ParserPtr = std::unique_ptr<TSParser, decltype(&ts_parser_delete)>;
using TreePtr = std::unique_ptr<TSTree, decltype(&ts_tree_delete)>;

using structure::TreeCursor;

SyntaxLanguage syntax_language(std::string_view extension) noexcept {
    if (extension == ".m") return SyntaxLanguage::ObjC;
    if (extension == ".mm") return SyntaxLanguage::ObjCpp;
    if (extension == ".c") return SyntaxLanguage::C;
    if (extension == ".java") return SyntaxLanguage::Java;
    if (extension == ".ts" || extension == ".cts" || extension == ".mts" ||
        extension == ".js" || extension == ".cjs" || extension == ".mjs") {
        return SyntaxLanguage::TypeScript;
    }
    if (extension == ".tsx" || extension == ".jsx") return SyntaxLanguage::Tsx;
    if (extension == ".cpp" || extension == ".cc" || extension == ".cxx" ||
        extension == ".h" || extension == ".hh" || extension == ".hpp" ||
        extension == ".hxx" || extension == ".ipp" || extension == ".inl") return SyntaxLanguage::Cpp;
    return SyntaxLanguage::Unsupported;
}

const TSLanguage *tree_sitter_language(SyntaxLanguage language) noexcept {
    switch (language) {
        case SyntaxLanguage::Java: return tree_sitter_java();
        case SyntaxLanguage::TypeScript: return tree_sitter_typescript();
        case SyntaxLanguage::Tsx: return tree_sitter_tsx();
        case SyntaxLanguage::C: return tree_sitter_c();
        case SyntaxLanguage::Cpp: return tree_sitter_cpp();
        case SyntaxLanguage::ObjC:
        case SyntaxLanguage::ObjCpp: return tree_sitter_objcpp();
        case SyntaxLanguage::Structure:
        case SyntaxLanguage::Unsupported: return nullptr;
    }
    return nullptr;
}

const char *read_parse_input(void *payload,
                             uint32_t byte_index,
                             TSPoint,
                             uint32_t *bytes_read) noexcept {
    auto *input = static_cast<ParseInput *>(payload);
    if (byte_index >= input->content.size()) {
        *bytes_read = 0;
        return nullptr;
    }
    const std::size_t available = input->content.size() - byte_index;
    *bytes_read = static_cast<uint32_t>(std::min<std::size_t>(available, kInputChunkBytes));
    return input->content.data() + byte_index;
}

bool stop_at_progress_budget(TSParseState *state) noexcept {
    auto *input = static_cast<ParseInput *>(state->payload);
    ++input->progress_callbacks;
    if (input->progress_callbacks > kMaxProgressCallbacks) {
        input->cancelled = true;
        return true;
    }
    return false;
}

TreePtr parse_syntax_tree(ParseInput& input, const TSLanguage* grammar) {
    ParserPtr parser(ts_parser_new(), ts_parser_delete);
    if (!parser || grammar == nullptr || !ts_parser_set_language(parser.get(), grammar)) {
        input.parser_failed = true;
        return TreePtr(nullptr, ts_tree_delete);
    }
    TSInput source{&input, read_parse_input, TSInputEncodingUTF8, nullptr};
    TSParseOptions options{&input, stop_at_progress_budget};
    TreePtr tree(ts_parser_parse_with_options(parser.get(), nullptr, source, options), ts_tree_delete);
    if (!tree) input.parser_failed = true;
    return tree;
}

TreePtr parse_syntax_tree(ParseInput& input, SyntaxLanguage language) {
    return parse_syntax_tree(input, tree_sitter_language(language));
}

bool has_objective_c_nodes(ParseInput& input, TSTree* tree, bool fragment) {
    TreeCursor cursor(ts_tree_root_node(tree));
    for (;;) {
        if (++input.syntax_nodes > kMaxSyntaxNodes) { input.cancelled = true; return false; }
        const auto node = ts_tree_cursor_current_node(cursor.get());
        const std::string_view type = ts_node_type(node);
        if (fragment ? (type == "objc_method_definition" || type == "objc_method_declaration" ||
                        type == "objc_property_declaration") : is_objective_c_node(node)) return true;
        if (ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
            if (!ts_tree_cursor_goto_parent(cursor.get())) return false;
        }
    }
}

TreePtr parse_implementation_fragment(ParseInput& input) {
    // Some headers are included inside @implementation. Parse in that context,
    // then delete the artificial envelope from tree coordinates. Its empty name
    // cannot produce a declaration or an invented owner in source facts.
    constexpr std::string_view prefix = "@implementation ShinFragment\n", suffix = "\n@end\n";
    const auto source = input.content;
    const std::string wrapped = std::string(prefix) + std::string(source) + std::string(suffix);
    input.content = wrapped;
    auto tree = parse_syntax_tree(input, SyntaxLanguage::ObjCpp);
    input.content = source;
    if (!tree || input.cancelled || ts_node_has_error(ts_tree_root_node(tree.get())))
        return TreePtr(nullptr, ts_tree_delete);
    TSInputEdit head{0, static_cast<uint32_t>(prefix.size()), 0, {0, 0}, {1, 0}, {0, 0}};
    ts_tree_edit(tree.get(), &head);
    TSPoint end{0, 0};
    for (const char c : source) { if (c == '\n') { ++end.row; end.column = 0; } else ++end.column; }
    const auto size = static_cast<uint32_t>(source.size());
    TSInputEdit tail{size, size + static_cast<uint32_t>(suffix.size()), size,
                     end, {end.row + 2, 0}, end};
    ts_tree_edit(tree.get(), &tail);
    return tree;
}

TreePtr select_syntax_tree(ParseInput& input, SyntaxLanguage& language, std::string_view extension) {
    TreePtr tree = parse_syntax_tree(input, language);
    const bool header = extension == ".h" || extension == ".hh" || extension == ".hpp" || extension == ".hxx";
    // Preserve the established C++ route for valid C++ headers. A suffix alone
    // cannot identify Cocoa; require real Objective-C syntax in the tree.
    if (language != SyntaxLanguage::Cpp || !header || !tree || input.cancelled ||
        !ts_node_has_error(ts_tree_root_node(tree.get()))) return tree;
    auto candidate = parse_syntax_tree(input, SyntaxLanguage::ObjCpp);
    if (!candidate || input.cancelled) return tree;
    if (ts_node_has_error(ts_tree_root_node(candidate.get()))) {
        auto fragment = parse_implementation_fragment(input);
        if (fragment && has_objective_c_nodes(input, fragment.get(), true)) {
            language = SyntaxLanguage::ObjCpp;
            return fragment;
        }
    }
    if (!input.cancelled && has_objective_c_nodes(input, candidate.get(), false)) {
        language = SyntaxLanguage::ObjCpp;
        return candidate;
    }
    return tree;
}

std::string syntax_tag(SyntaxLanguage language) {
    switch (language) {
        case SyntaxLanguage::Java: return "java";
        case SyntaxLanguage::TypeScript:
        case SyntaxLanguage::Tsx: return "ts";
        case SyntaxLanguage::C: return "c";
        case SyntaxLanguage::Cpp: return "cpp";
        case SyntaxLanguage::ObjC: return "objc";
        case SyntaxLanguage::ObjCpp: return "objcpp";
        case SyntaxLanguage::Structure:
        case SyntaxLanguage::Unsupported: return {};
    }
    return {};
}

int source_line(TSPoint point) noexcept {
    return static_cast<int>(point.row) + 1;
}

int source_end_line(TSPoint point) noexcept {
    return std::max(1, static_cast<int>(point.row) + (point.column == 0 ? 0 : 1));
}

bool byte_range_valid(TSNode node, std::string_view content) noexcept {
    const uint32_t start = ts_node_start_byte(node);
    const uint32_t end = ts_node_end_byte(node);
    return start <= end && end <= content.size();
}

std::string node_text(TSNode node, std::string_view content) {
    const uint32_t start = ts_node_start_byte(node);
    const uint32_t end = ts_node_end_byte(node);
    return std::string(content.substr(start, end - start));
}

bool is_safe_declaration_name(TSNode node) noexcept {
    const std::string_view type(ts_node_type(node));
    return type == "identifier" || type == "type_identifier" ||
           type == "property_identifier" || type == "private_property_identifier";
}

TSNode declaration_name(TSNode node) noexcept {
    return ts_node_child_by_field_name(node, "name", 4);
}

std::string_view java_declaration_kind(std::string_view type) noexcept {
    if (type == "class_declaration") return "class";
    if (type == "interface_declaration") return "interface";
    if (type == "enum_declaration") return "enum";
    if (type == "record_declaration") return "record";
    if (type == "method_declaration") return "method";
    if (type == "constructor_declaration" || type == "compact_constructor_declaration") {
        return "constructor";
    }
    return {};
}

std::string_view typescript_declaration_kind(TSNode node) noexcept {
    const std::string_view type(ts_node_type(node));
    if (structure::script_class(type)) return "class";
    if (type == "interface_declaration") return "interface";
    if (type == "enum_declaration") return "enum";
    if (type == "type_alias_declaration") return "type";
    if (type == "function_declaration") return "function";
    if (type == "method_definition" || type == "method_signature" ||
        type == "abstract_method_signature") {
        return "method";
    }
    if (type != "variable_declarator" && type != "public_field_definition") return {};
    const TSNode value = ts_node_child_by_field_name(node, "value", 5);
    return !ts_node_is_null(value) && std::string_view(ts_node_type(value)) == "arrow_function"
               ? "arrow-function"
               : std::string_view{};
}

void append_declaration(SyntaxFacts &facts,
                        TSNode node,
                        std::string_view kind,
                        std::string_view content,
                        SyntaxLanguage language) {
    if (kind.empty() || ts_node_has_error(node) || !byte_range_valid(node, content)) return;
    const TSNode name = declaration_name(node);
    if (ts_node_is_null(name) || !is_safe_declaration_name(name) || !byte_range_valid(name, content)) return;
    TSNode range_start = node;
    if (language != SyntaxLanguage::Java) {
        for (TSNode previous = ts_node_prev_named_sibling(range_start);
             !ts_node_is_null(previous) && std::string_view(ts_node_type(previous)) == "decorator";
             previous = ts_node_prev_named_sibling(range_start)) {
            range_start = previous;
        }
    }
    const TSPoint start = ts_node_start_point(range_start);
    const TSPoint end = ts_node_end_point(node);
    const TSNode parent = ts_node_parent(node);
    const bool top_level = language == SyntaxLanguage::Java && !ts_node_is_null(parent) &&
                           std::string_view(ts_node_type(parent)) == "program";
    facts.declarations.push_back({node_text(name, content), std::string(kind), top_level,
                                  source_line(ts_node_start_point(name)), source_line(start),
                                  source_end_line(end), ts_node_start_byte(name)});
    if ((kind == "method" || (kind == "arrow-function" && structure::node_type(node) == "public_field_definition")) &&
        (language == SyntaxLanguage::TypeScript || language == SyntaxLanguage::Tsx ||
                              language == SyntaxLanguage::Java)) {
        const auto owner = structure::parent(parent);
        const auto type = structure::node_type(owner);
        if (language == SyntaxLanguage::Java) {
            if (type != "class_declaration" && type != "interface_declaration" && type != "record_declaration") return;
        } else if (structure::node_type(parent) != "class_body" || !structure::script_class(type)) return;
        const auto id = declaration_name(owner);
        if (!ts_node_is_null(id) && is_safe_declaration_name(id) && byte_range_valid(id, content)) {
            auto& decl = facts.declarations.back();
            decl.qualified_name = node_text(id, content) + "." + decl.name;
        }
    }
}

TSNode java_qualified_child(TSNode node) noexcept {
    const uint32_t child_count = ts_node_named_child_count(node);
    for (uint32_t index = 0; index < child_count; ++index) {
        const TSNode child = ts_node_named_child(node, index);
        const std::string_view type(ts_node_type(child));
        if (type == "identifier" || type == "scoped_identifier") return child;
    }
    return {};
}

void inspect_java_package(SyntaxFacts &facts, TSNode node, std::string_view content) {
    if (!facts.package_name.empty() || ts_node_has_error(node)) return;
    const TSNode name = java_qualified_child(node);
    if (!ts_node_is_null(name) && byte_range_valid(name, content)) {
        facts.package_name = node_text(name, content);
        facts.package_line = source_line(ts_node_start_point(name));
    }
}

bool java_import_is_explicit(TSNode node) noexcept {
    const uint32_t child_count = ts_node_child_count(node);
    for (uint32_t index = 0; index < child_count; ++index) {
        const std::string_view type(ts_node_type(ts_node_child(node, index)));
        if (type == "static" || type == "asterisk") return false;
    }
    return true;
}

void inspect_java_import(SyntaxFacts &facts, TSNode node, std::string_view content) {
    if (ts_node_has_error(node) || !java_import_is_explicit(node)) return;
    const TSNode target = java_qualified_child(node);
    if (ts_node_is_null(target) || !byte_range_valid(target, content)) return;
    facts.imports.push_back({node_text(target, content), false, source_line(ts_node_start_point(target))});
}

bool plain_module_literal(TSNode node, std::string_view content, std::string &target) {
    if (!byte_range_valid(node, content)) return false;
    const std::string_view literal = content.substr(ts_node_start_byte(node), ts_node_end_byte(node) - ts_node_start_byte(node));
    if (literal.size() < 3 || (literal.front() != '\'' && literal.front() != '"') ||
        literal.back() != literal.front()) {
        return false;
    }
    const std::string_view value = literal.substr(1, literal.size() - 2);
    // Keep even oversized relative targets until the graph producer applies
    // the mandatory field limit. The bounded resolver may decline to bind.
    if (value.find_first_of("\\\r\n:") != std::string_view::npos || value.starts_with('/')) {
        return false;
    }
    target.assign(value);
    return true;
}

void inspect_typescript_import(SyntaxFacts &facts, TSNode node, std::string_view content) {
    if (ts_node_has_error(node)) return;
    const TSNode source = ts_node_child_by_field_name(node, "source", 6);
    if (ts_node_is_null(source) || std::string_view(ts_node_type(source)) != "string") return;
    std::string target;
    if (plain_module_literal(source, content, target)) {
        const bool relative = target.starts_with("./") || target.starts_with("../");
        facts.imports.push_back({std::move(target), relative, source_line(ts_node_start_point(source))});
    }
}

TSNode cpp_declarator_child(TSNode node) noexcept {
    const TSNode child = ts_node_child_by_field_name(node, "declarator", 10);
    if (!ts_node_is_null(child)) return child;
    const std::string_view type(ts_node_type(node));
    if (type == "parenthesized_declarator" || type == "reference_declarator") {
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            const TSNode nested = ts_node_named_child(node, i);
            if (!ts_node_is_extra(nested)) return nested;
        }
    }
    return {};
}

TSNode cpp_function_name(SyntaxFacts& facts, TSNode node) noexcept {
    bool nearest_function = false;
    for (int depth = 0; depth < 64 && !ts_node_is_null(node); ++depth) {
        const std::string_view type(ts_node_type(node));
        if (type == "qualified_identifier" && !nearest_function) {
            TSNode leaf = node;
            for (int nested = 0; nested < 64 && !ts_node_is_null(leaf); ++nested) {
                const std::string_view leaf_type(ts_node_type(leaf));
                if (leaf_type == "operator_cast") return node;
                if (leaf_type != "qualified_identifier") return {};
                leaf = declaration_name(leaf);
            }
            if (!ts_node_is_null(leaf)) facts.complete = false;
            return {};
        }
        if (type == "identifier" || type == "field_identifier" || type == "qualified_identifier" ||
            type == "operator_name" || type == "destructor_name" || type == "template_function" ||
            type == "template_method") return nearest_function ? node : TSNode{};
        if (type == "operator_cast") return node;
        if (type == "function_declarator") nearest_function = true;
        else if (type == "pointer_declarator" || type == "reference_declarator" ||
                 type == "array_declarator") nearest_function = false;
        else if (type != "parenthesized_declarator") return {};
        node = cpp_declarator_child(node);
    }
    if (!ts_node_is_null(node)) facts.complete = false;
    return {};
}

void append_cpp_declaration(SyntaxFacts& facts, TSNode node, TSNode name,
                            TSNode header_end, std::string_view kind, std::string_view content) {
    if (ts_node_is_null(name) || ts_node_has_error(node) || ts_node_is_missing(name) ||
        !byte_range_valid(node, content) || !byte_range_valid(name, content)) return;
    const TSNode original_name = name;
    for (int depth = 0;; ++depth) {
        const std::string_view type(ts_node_type(name));
        if (type != "qualified_identifier" && type != "template_function" &&
            type != "template_method" && type != "template_type") break;
        if (depth == 64) { facts.complete = false; return; }
        name = declaration_name(name);
        if (ts_node_is_null(name)) return;
    }
    std::string symbol = node_text(name, content);
    if (std::string_view(ts_node_type(name)) == "operator_cast") {
        TSNode part = cpp_declarator_child(name);
        TSNode parameters{};
        for (int depth = 0; depth < 64 && !ts_node_is_null(part); ++depth) {
            parameters = ts_node_child_by_field_name(part, "parameters", 10);
            if (!ts_node_is_null(parameters)) break;
            part = cpp_declarator_child(part);
        }
        if (ts_node_is_null(parameters)) return;
        symbol = std::string(content.substr(ts_node_start_byte(name),
            ts_node_start_byte(parameters) - ts_node_start_byte(name)));
    }
    if (symbol.empty() || symbol.size() > 1024) { facts.complete = false; return; }
    if (symbol.find_first_of("\"'\\\r\n") != std::string::npos) return;
    TSNode range = node;
    for (int depth = 0; depth < 64; ++depth) {
        const TSNode parent = ts_node_parent(range);
        if (ts_node_is_null(parent)) break;
        const std::string_view type(ts_node_type(parent));
        if (type != "template_declaration" && type != "friend_declaration") break;
        if (ts_node_has_error(parent)) return;
        range = parent;
        if (depth == 63) { facts.complete = false; return; }
    }
    // Names and owners are syntactic observations, not resolved C++ symbols.
    std::string qualified = node_text(original_name, content);
    TSNode parent = ts_node_parent(node);
    for (int depth = 0; !ts_node_is_null(parent); ++depth) {
        if (depth == 64) { facts.complete = false; return; }
        const std::string_view type(ts_node_type(parent));
        if (type == "namespace_definition" || type == "class_specifier" || type == "struct_specifier") {
            const TSNode owner = declaration_name(parent);
            if (!ts_node_is_null(owner) && byte_range_valid(owner, content))
                qualified = node_text(owner, content) + "::" + qualified;
        }
        if (qualified.size() > 4096) { facts.complete = false; return; }
        parent = ts_node_parent(parent);
    }
    const uint32_t end = ts_node_end_byte(header_end);
    facts.declarations.push_back({symbol, std::string(kind), false,
        source_line(ts_node_start_point(name)), source_line(ts_node_start_point(range)),
        source_end_line(ts_node_end_point(node)), ts_node_start_byte(original_name),
        std::string(content.substr(ts_node_start_byte(range), end - ts_node_start_byte(range))), qualified});
}

void inspect_cpp_declaration(SyntaxFacts& facts, TSNode node, std::string_view content) {
    const std::string_view type(ts_node_type(node));
    std::string_view kind;
    if (type == "class_specifier") kind = "class";
    else if (type == "struct_specifier") kind = "struct";
    else if (type == "enum_specifier") kind = "enum";
    else if (type == "namespace_definition") kind = "namespace";
    if (!kind.empty()) {
        const TSNode name = declaration_name(node);
        // A type reference such as a `struct stat` parameter is not a definition.
        if (!ts_node_is_null(name) && !ts_node_is_null(ts_node_child_by_field_name(node, "body", 4)))
            append_cpp_declaration(facts, node, name, name, kind, content);
        return;
    }
    if (type != "function_definition" && type != "declaration" && type != "field_declaration") return;
    for (uint32_t i = 0; i < ts_node_child_count(node); ++i) {
        const char* field = ts_node_field_name_for_child(node, i);
        if (field == nullptr || std::string_view(field) != "declarator") continue;
        const TSNode declarator = ts_node_child(node, i);
        const TSNode name = cpp_function_name(facts, declarator);
        if (!ts_node_is_null(name)) append_cpp_declaration(facts, node, name, declarator, "function", content);
    }
}

// The TS grammar can insert a missing property name in f<T>?.().
// Recover independent statements only when every error has this exact
// shape within a variable initializer. The module remains incomplete.
bool optional_type_gap(TSNode node, std::string_view content) {
    using namespace structure;
    if (!ts_node_is_missing(node) || node_type(node) != "property_identifier") return false;
    const auto member = parent(node), call = parent(member), lhs = field(member, "object");
    const auto pos = ts_node_start_byte(node);
    return node_type(member) == "member_expression" && node_type(call) == "call_expression" &&
           node_type(lhs) == "instantiation_expression" && ts_node_end_byte(lhs) + 2 == pos &&
           pos >= 2 && content.substr(pos - 2, 3) == "?.(" &&
           node_type(parent(call)) == "variable_declarator";
}

// tree-sitter-cpp may insert a zero-width type into a valid "= {}".
// Classify it on the full tree, including class bodies and prototypes
// deliberately skipped by the free-function call collector.
bool cpp_default_gap(TSNode node, std::string_view content) {
    using namespace structure;
    if (!ts_node_is_missing(node) || node_type(node) != "type_identifier" ||
        ts_node_start_byte(node) != ts_node_end_byte(node)) return false;
    const auto literal = parent(node);
    if (node_type(literal) != "compound_literal_expression" ||
        node_type(parent(literal)) != "optional_parameter_declaration") return false;
    const auto brace = content.find_first_not_of(" \t\r\n", ts_node_start_byte(node));
    if (brace == content.npos || content.substr(brace, 2) != "{}" ||
        brace + 2 != ts_node_end_byte(literal)) return false;
    const auto equal = content.substr(0, brace).find_last_not_of(" \t\r\n");
    return equal != content.npos && content[equal] == '=' && equal >= ts_node_start_byte(parent(literal));
}

void visit_tree(SyntaxFacts &facts, TSTree *tree, SyntaxLanguage language, std::string_view content,
                std::string_view path, std::size_t& visited, std::size_t& optional_gaps, bool contracts) {
    TreeCursor cursor(ts_tree_root_node(tree));
    for (;;) {
        if (++visited > kMaxSyntaxNodes) {
            facts.complete = false;
            break;
        }
        const TSNode node = ts_tree_cursor_current_node(cursor.get());
        const std::string_view type(ts_node_type(node));
        if (type == "ERROR" || ts_node_is_missing(node)) {
            ++facts.error_nodes;
            if ((language == SyntaxLanguage::Tsx || language == SyntaxLanguage::TypeScript) &&
                optional_type_gap(node, content)) ++optional_gaps;
            if (language == SyntaxLanguage::Cpp && cpp_default_gap(node, content)) ++optional_gaps;
        }

        if (language == SyntaxLanguage::Java) {
            append_declaration(facts, node, java_declaration_kind(type), content, language);
            if (type == "package_declaration") inspect_java_package(facts, node, content);
            if (type == "import_declaration") inspect_java_import(facts, node, content);
        } else if (language == SyntaxLanguage::C || language == SyntaxLanguage::Cpp || language == SyntaxLanguage::ObjC ||
                   language == SyntaxLanguage::ObjCpp) {
            inspect_cpp_declaration(facts, node, content);
            if (language == SyntaxLanguage::C || language == SyntaxLanguage::Cpp) {
                if (type == "function_definition" && ts_node_has_error(node) &&
                    facts.native_bodies.size() <= NativeBody::per_file) {
                    auto body = structure::native_body(node, content);
                    if (body.valid()) facts.native_bodies.push_back(std::move(body));
                }
                const structure::Observations out{facts, content};
                if (type == "preproc_include") {
                    const auto file = structure::field(node, "path");
                    auto literal = structure::node_text(file, content);
                    if (literal.size() > 2 && ((literal.front() == '<' && literal.back() == '>') ||
                        (literal.front() == '"' && literal.back() == '"')))
                        out.relation(SyntaxRelationDomain::native_header, file, literal.substr(1, literal.size()-2), false);
                } else if (type == "function_definition" && language == SyntaxLanguage::Cpp) {
                    auto owner = structure::parent(node);
                    if (structure::node_type(owner) == "declaration_list") owner = structure::parent(owner);
                    if (structure::node_type(owner) == "linkage_specification" &&
                        structure::node_text(structure::field(owner, "value"), content) == "\"C\"") {
                        const auto name = cpp_function_name(facts, structure::field(node, "declarator"));
                        if (structure::node_type(name) == "identifier")
                            out.relation(SyntaxRelationDomain::native_function, node, structure::node_text(name, content), true);
                    }
                } else if (type == "call_expression" && language == SyntaxLanguage::C) {
                    const auto name = structure::field(node, "function");
                    if (structure::node_type(name) == "identifier")
                        out.relation(SyntaxRelationDomain::native_function, name, structure::node_text(name, content), false);
                }
            }
            if (language == SyntaxLanguage::ObjC || language == SyntaxLanguage::ObjCpp)
                inspect_objective_c_declaration(facts, node, content);
        } else if (language == SyntaxLanguage::Structure) {
            inspect_structure_node(facts, node, content, path, contracts);
        } else {
            append_declaration(facts, node, typescript_declaration_kind(node), content, language);
            if (type == "import_statement" || type == "export_statement") {
                inspect_typescript_import(facts, node, content);
            }
        }

        if (ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
            if (!ts_tree_cursor_goto_parent(cursor.get())) return;
        }
    }
}

}  // namespace

// Record the complete order of declarations and statements, including those
// with no matches in the filling query. End indices delimit identifier slices.
struct PythonStepCache::Layout {
    struct Name { std::uint16_t begin, length; bool call; };
    enum class Kind : std::uint16_t { declaration, body, module };
    struct Row { Kind kind; std::uint16_t first, last, header_end, names_end; };
    const std::string* canonical;
    std::size_t bytes, rows = 0, names = 0;
    std::array<Row, 160> groups;
    std::array<Name, 1024> tokens;
};

PythonStepCache::PythonStepCache() {
    static_assert(sizeof(*this) + sizeof(Layout) * std::tuple_size_v<decltype(entries)> <= budget);
}
PythonStepCache::~PythonStepCache() = default;

std::vector<PythonScope> PythonStepCache::match(Binding file, std::string_view text, std::size_t& records,
        const Identify& identify) {
    using namespace structure;
    using Kind = Layout::Kind;
    if (text.empty() || text.size() > 64 * 1024 || !records) return {};
    std::vector<PythonScope> scopes(1);
    std::string identifiers;
    // Budget and matching state belong to this question, including on hits.
    const auto finish = [&](PythonScope& scope, PythonStep& step) {
        if (identifiers.empty()) return true;
        step.terms = identify(identifiers);
        if (!step.terms) return true;
        if (!records) return false;
        --records;
        scope.steps.push_back(std::move(step));
        return true;
    };
    auto* cache = file.cache;
    if (cache && file.canonical) {
        for (const auto& entry : cache->entries) {
            if (!entry || entry->canonical != file.canonical || entry->bytes != text.size()) continue;
            ++cache->reused;
            std::size_t index = 0;
            for (std::size_t i = 0; i < entry->rows; ++i) {
                const auto& row = entry->groups[i];
                if (row.kind == Kind::declaration) {
                    if (!records) return {};
                    --records;
                    const auto& token = entry->tokens[index++];
                    scopes.push_back({text.substr(token.begin, token.length), row.first, row.header_end, row.last, {}});
                    continue;
                }
                PythonStep step{row.first, row.last, 0, {}};
                identifiers.clear();
                for (; index < row.names_end; ++index) {
                    const auto& token = entry->tokens[index];
                    const auto name = text.substr(token.begin, token.length);
                    if (token.call) step.direct_calls.push_back(name);
                    else { identifiers.append(name); identifiers.push_back(' '); }
                }
                if (!finish(row.kind == Kind::module ? scopes.front() : scopes.back(), step)) return {};
            }
            return scopes;
        }
    }
    ParseInput input{text};
    const auto tree = parse_syntax_tree(input, structure_grammar("python"));
    if (!tree || input.cancelled) return {};
    const auto root = ts_tree_root_node(tree.get());
    if (ts_node_has_error(root)) return {};
    // A full-size file or a dense tree can exceed the compact representation.
    // Stop recording only. The normal traversal and its checks still finish.
    std::unique_ptr<Layout> layout;
    if (cache && file.canonical && text.size() <= UINT16_MAX) {
        layout = std::make_unique<Layout>();
        layout->canonical = file.canonical;
        layout->bytes = text.size();
    }
    const auto record_name = [&](TSNode node, bool call) {
        if (!layout) return;
        if (layout->names == layout->tokens.size()) { layout.reset(); return; }
        const auto begin = ts_node_start_byte(node);
        layout->tokens[layout->names++] = {static_cast<std::uint16_t>(begin),
            static_cast<std::uint16_t>(ts_node_end_byte(node) - begin), call};
    };
    const auto record_group = [&](Kind kind, std::size_t first, std::size_t last, std::size_t header) {
        if (!layout) return;
        if (layout->rows == layout->groups.size()) { layout.reset(); return; }
        layout->groups[layout->rows++] = {kind, static_cast<std::uint16_t>(first),
            static_cast<std::uint16_t>(last), static_cast<std::uint16_t>(header),
            static_cast<std::uint16_t>(layout->names)};
    };
    // Preserve short control structures, including both arms of a decision.
    // Longer loops are containers, never a justification to include a file.
    const auto visit = [&](auto&& self, TSNode node, PythonScope& scope, PythonStep* group, int depth) -> bool {
        if (depth > 96 || ++input.syntax_nodes > kMaxSyntaxNodes) return false;
        const auto kind = node_type(node);
        if (kind == "comment" || kind == "string" || kind == "lambda") return true;
        if (kind == "function_definition" || kind == "class_definition") return false;
        PythonStep current;
        if (!group) {
            const auto first = ts_node_start_point(node).row + 1;
            const auto last = ts_node_end_point(node).row + 1;
            const bool control = kind == "if_statement" || kind == "for_statement" || kind == "while_statement";
            if (kind == "expression_statement" || kind == "return_statement" || kind == "assert_statement" ||
                (control && last - first < 8 && ts_node_end_byte(node) - ts_node_start_byte(node) <= 640)) {
                identifiers.clear();
                group = &current;
                group->first = first;
                group->last = last;
            }
        }
        if (group && kind == "identifier") {
            record_name(node, false);
            identifiers.append(structure::node_text(node, text));
            identifiers.push_back(' ');
        } else if (group && kind == "call" && scope.name.empty()) {
            const auto callee = field(node, "function");
            if (!ts_node_is_null(callee) && node_type(callee) == "identifier") {
                record_name(callee, true);
                group->direct_calls.push_back(structure::node_text(callee, text));
            }
        }
        for (auto n = child(node, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n))
            if (!self(self, n, scope, group, depth + 1)) return false;
        // Only relevant candidates enter the record inventory. Still visit
        // the entire tree within its node, depth, byte and parser limits.
        if (group == &current) {
            record_group(scope.name.empty() ? Kind::module : Kind::body, current.first, current.last, 0);
            return finish(scope, current);
        }
        return true;
    };
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        const auto def = node_type(n) == "decorated_definition" ? field(n, "definition") : n;
        if (ts_node_is_null(def)) return {};
        if (node_type(def) == "function_definition") {
            if (!records) return {};
            --records;
            const auto body = field(def, "body");
            const auto name = field(def, "name");
            if (ts_node_is_null(body) || ts_node_is_null(name)) return {};
            auto& scope = scopes.emplace_back();
            scope.name = structure::node_text(name, text);
            scope.first = ts_node_start_point(def).row + 1;
            scope.header_end = std::max(scope.first, static_cast<std::size_t>(ts_node_start_point(body).row));
            scope.last = ts_node_end_point(def).row + 1;
            record_name(name, false);
            record_group(Kind::declaration, scope.first, scope.last, scope.header_end);
            if (!visit(visit, body, scope, nullptr, 0)) return {};
        } else if (!visit(visit, n, scopes.front(), nullptr, 0)) return {};
    }
    if (layout && layout->names) {
        cache->entries[cache->next] = std::move(layout);
        cache->next = (cache->next + 1) % cache->entries.size();
    }
    return scopes;
}

PythonLead python_lead(std::string_view prefix, std::string_view name, std::size_t following_bytes) {
    if (name.empty() || prefix.empty() || prefix.size() > 4096) return {};
    ParseInput input{prefix};
    const auto tree = parse_syntax_tree(input, structure_grammar("python"));
    if (!tree || input.cancelled) return {};
    const auto is = [](TSNode n, std::string_view type) {
        return !ts_node_is_null(n) && ts_node_type(n) == type;
    };
    const auto field = [](TSNode n, std::string_view key) {
        return ts_node_child_by_field_name(n, key.data(), static_cast<uint32_t>(key.size()));
    };
    auto fn = ts_node_named_child(ts_tree_root_node(tree.get()), 0);
    if (ts_node_is_null(fn) || ts_node_start_point(fn).row != 0) return {};
    if (is(fn, "decorated_definition")) fn = field(fn, "definition");
    if (!is(fn, "function_definition")) return {};
    const auto id = field(fn, "name");
    const auto parameters = field(fn, "parameters");
    const auto body = field(fn, "body");
    if (!is(id, "identifier") || node_text(id, prefix) != name || !is(body, "block") ||
        !is(parameters, "parameters") || ts_node_has_error(parameters)) return {};
    // A bounded prefix may end in the middle of a later statement. Never
    // accept parser recovery within the signature itself.
    bool colon = false;
    for (uint32_t i = 0; i < ts_node_child_count(fn); ++i) {
        const auto child = ts_node_child(fn, i);
        if (ts_node_eq(child, body)) break;
        if (ts_node_is_missing(child) || ts_node_has_error(child)) return {};
        if (is(child, ":")) colon = true;
    }
    if (!colon) return {};
    PythonLead lead{ts_node_start_byte(fn), ts_node_end_byte(id)};
    auto statement = ts_node_named_child(body, 0);
    while (is(statement, "comment")) statement = ts_node_next_named_sibling(statement);
    if (is(statement, "expression_statement") && ts_node_named_child_count(statement) == 1) {
        const auto value = ts_node_named_child(statement, 0);
        if (is(value, "string") && !ts_node_has_error(value)) {
            // Only a literal text expression is documentation. In particular,
            // a byte string or an interpolated expression is not a docstring.
            auto literal = prefix.substr(ts_node_start_byte(value));
            if (literal.find_first_of("uUrR") == 0) literal.remove_prefix(1);
            if (literal.starts_with('"') || literal.starts_with('\'')) {
                lead.doc_begin = ts_node_start_byte(value);
                lead.doc_end = ts_node_end_byte(value);
                statement = ts_node_next_named_sibling(statement);
                while (is(statement, "comment")) statement = ts_node_next_named_sibling(statement);
            }
        }
    }
    if (!ts_node_is_null(statement) && !ts_node_is_missing(statement) && !ts_node_has_error(statement) &&
        !is(statement, "pass_statement") && ts_node_end_byte(statement) > ts_node_start_byte(statement)) {
        lead.statement = ts_node_start_byte(statement);
        lead.statement_end = ts_node_end_byte(statement);
        // A conditional question may refer to another early branch. Stay in
        // this block and never let a recovered or nested declaration extend it.
        if (following_bytes) {
            const auto row = ts_node_start_point(statement).row;
            for (auto next = ts_node_next_named_sibling(statement); !ts_node_is_null(next);
                 next = ts_node_next_named_sibling(next)) {
                if (ts_node_end_byte(next) - lead.statement > following_bytes ||
                    ts_node_end_point(next).row - row >= 24 || ts_node_is_missing(next) ||
                    ts_node_has_error(next) || is(next, "function_definition") ||
                    is(next, "decorated_definition") || is(next, "class_definition")) break;
                if (!is(next, "comment")) lead.statement_end = ts_node_end_byte(next);
            }
        }
    }
    return lead;
}

structure::ShellScript structure::parse_shell_script(std::string_view content) {
    if (content.empty() || content.size() > 4096) return {};
    ParseInput input{content};
    const auto tree = parse_syntax_tree(input, structure_grammar("shell"));
    if (!tree || input.cancelled || ts_node_has_error(ts_tree_root_node(tree.get()))) return {};
    return observe_shell_script(ts_tree_root_node(tree.get()), content);
}

static std::string syntax_extension(std::string_view path) {
    const auto slash = path.rfind('/');
    const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const auto dot = name.rfind('.');
    std::string extension(dot == std::string_view::npos ? std::string_view{} : name.substr(dot));
    for (char& c : extension) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return extension;
}

bool source_native_path(std::string_view path) {
    const auto language = syntax_language(syntax_extension(path));
    return language == SyntaxLanguage::Cpp || language == SyntaxLanguage::C ||
           language == SyntaxLanguage::ObjCpp || language == SyntaxLanguage::ObjC;
}

// The glossary identifies the start of a syntactic declaration, which
// can also be a prototype. Require a complete function, its own declarator
// and a real body in the bound source. Never search ahead for a brace.
std::optional<NativeLead> native_definition_lead(std::string_view prefix, std::string_view path,
                                                 std::string_view name) {
    const auto language = syntax_language(syntax_extension(path));
    if ((language != SyntaxLanguage::Cpp && language != SyntaxLanguage::C) ||
        prefix.empty() || prefix.size() > NativeLead::max_bytes || name.empty()) return {};
    ParseInput input{prefix};
    const auto tree = parse_syntax_tree(input, tree_sitter_language(language));
    if (!tree || input.cancelled) return {};
    auto node = ts_node_named_child(ts_tree_root_node(tree.get()), 0);
    if (ts_node_is_null(node) || ts_node_start_point(node).row || ts_node_has_error(node)) return {};
    for (int depth = 0; depth < 8 && structure::node_type(node) == "template_declaration"; ++depth) {
        const auto children = ts_node_named_child_count(node);
        if (!children) return {};
        node = ts_node_named_child(node, children - 1);
    }
    if (structure::node_type(node) != "function_definition") return {};
    const auto body = structure::field(node, "body");
    if (structure::node_type(body) != "compound_statement" || ts_node_child_count(body) < 2 ||
        ts_node_is_missing(body) || !byte_range_valid(body, prefix)) return {};
    SyntaxFacts facts;
    inspect_cpp_declaration(facts, node, prefix);
    if (facts.declarations.size() != 1) return {};
    const auto& declaration = facts.declarations.front();
    const auto separator = name.rfind("::");
    if (separator == name.npos) {
        if (declaration.name != name) return {};
    } else {
        // Only explicitly written scope components can be confirmed by
        // this prefix. An argument, return type or containing file cannot
        // establish ownership, even if the same spelling appears there.
        const std::string_view spelling = declaration.qualified_name;
        if (language != SyntaxLanguage::Cpp || declaration.name != name.substr(separator + 2) ||
            !spelling.ends_with(name) || (spelling.size() != name.size() &&
                !spelling.substr(0, spelling.size() - name.size()).ends_with("::"))) return {};
    }
    return NativeLead{ts_node_start_byte(body), source_end_line(ts_node_end_point(node))};
}

bool source_script_path(std::string_view path) {
    const auto language = syntax_language(syntax_extension(path));
    return language == SyntaxLanguage::TypeScript || language == SyntaxLanguage::Tsx;
}

bool source_program_path(std::string_view path) {
    if (syntax_language(syntax_extension(path)) != SyntaxLanguage::Unsupported) return true;
    const auto language = structure_language(path, {});
    return language == "python" || language == "kotlin" || language == "groovy" || language == "csharp";
}

namespace {
struct ParsedSource {
    ParseInput input;
    std::string_view structure;
    SyntaxLanguage language;
    TreePtr tree{nullptr, ts_tree_delete};

    ParsedSource(std::string_view content, std::string_view path)
        : input{content}, structure(structure_language(path, content)) {
        const auto extension = syntax_extension(path);
        language = structure.empty() ? syntax_language(extension) : SyntaxLanguage::Structure;
        if (language == SyntaxLanguage::Unsupported || content.size() > kMaxSourceBytes) return;
        tree = structure.empty() ? select_syntax_tree(input, language, extension) :
                                   parse_syntax_tree(input, structure_grammar(structure));
    }

    SyntaxFacts facts(std::string_view path, bool contracts = false) const;
    SyntaxChunking partition(std::size_t max_bytes, std::size_t max_chunks) const;
};

SyntaxFacts ParsedSource::facts(std::string_view path, bool contracts) const {
    SyntaxFacts facts;
    if (language == SyntaxLanguage::Unsupported) return facts;
    facts.supported = true;
    facts.language = structure.empty() ? syntax_tag(language) : std::string(structure);
    if (!tree || input.cancelled) return facts;
    const auto content = input.content;
    facts.complete = true;
    auto visited = input.syntax_nodes;
    std::size_t optional_gaps = 0;
    visit_tree(facts, tree.get(), language, content, path, visited, optional_gaps, contracts);
    if (!facts.complete || facts.native_bodies.size() > NativeBody::per_file)
        facts.native_bodies.clear();
    const bool only_optional_gaps = facts.complete && optional_gaps && optional_gaps == facts.error_nodes;
    if ((language == SyntaxLanguage::Cpp || language == SyntaxLanguage::C) && facts.complete &&
        (facts.error_nodes == 0 || only_optional_gaps))
        structure::inspect_cpp_calls({facts, content}, ts_tree_root_node(tree.get()),
                                     language == SyntaxLanguage::C, path.ends_with(".h") || path.ends_with(".H"));
    if (facts.error_nodes != 0) facts.complete = false;
    if ((language == SyntaxLanguage::Java || facts.language == "csharp") && facts.complete)
        structure::inspect_member_links({facts, content}, ts_tree_root_node(tree.get()), contracts);
    if ((language == SyntaxLanguage::Tsx || language == SyntaxLanguage::TypeScript) && (facts.complete || only_optional_gaps))
        structure::inspect_script_links({facts, content}, ts_tree_root_node(tree.get()), contracts);
    if (language == SyntaxLanguage::Structure && facts.complete)
        inspect_structure_links(facts, ts_tree_root_node(tree.get()), content, path);
    return facts;
}

SyntaxChunking ParsedSource::partition(std::size_t max_bytes, std::size_t max_chunks) const {
    SyntaxChunking result;
    const auto content = input.content;
    result.supported = language != SyntaxLanguage::Unsupported;
    if (content.size() > kMaxChunkSourceBytes) return result;
    result.visited_nodes = input.syntax_nodes;
    result.syntax_complete = tree && !input.cancelled && !ts_node_has_error(ts_tree_root_node(tree.get()));
    const auto emit = [&](std::size_t begin, std::size_t end, bool fallback) {
        if (begin == end) return true;
        if (!result.chunks.empty() && result.chunks.back().end == begin &&
            end - result.chunks.back().begin <= max_bytes) {
            result.chunks.back().end = end;
            result.chunks.back().fallback = result.chunks.back().fallback || fallback;
            return true;
        }
        if (result.chunks.size() == max_chunks) return false;
        result.chunks.push_back({begin, end, fallback});
        return true;
    };
    const auto window = [&](std::size_t begin, std::size_t end) {
        while (begin < end) {
            std::size_t cut = std::min(end, begin + max_bytes);
            if (cut < end) {
                while (cut > begin && (static_cast<unsigned char>(content[cut]) & 0xc0) == 0x80) --cut;
                if (cut == begin) return false;
                const auto newline = content.substr(begin, cut - begin).rfind('\n');
                if (newline != std::string_view::npos) cut = begin + newline + 1;
            }
            if (!emit(begin, cut, true)) return false;
            begin = cut;
        }
        return true;
    };
    if (!result.syntax_complete) {
        result.coverage_complete = window(0, content.size());
        // A header can probe multiple grammars. A failed secondary parse
        // must not freeze the first grammar's error recovery for this reader.
        result.reusable_text_fallback = result.coverage_complete && tree && !input.cancelled && !input.parser_failed;
        return result;
    }

    struct Pending { TSNode node; std::size_t begin; std::size_t end; unsigned depth; };
    std::vector<Pending> pending{{ts_tree_root_node(tree.get()), 0, content.size(), 0}};
    while (!pending.empty()) {
        const auto part = pending.back();
        pending.pop_back();
        if (part.begin == part.end) continue;
        if (part.end - part.begin <= max_bytes) {
            if (!emit(part.begin, part.end, false)) return result;
            continue;
        }
        const auto node_begin = ts_node_start_byte(part.node), node_end = ts_node_end_byte(part.node);
        if (node_begin >= part.begin && node_end <= part.end && node_end > node_begin &&
            node_end - node_begin <= max_bytes) {
            // Large surrounding whitespace must not force a fitting syntax
            // node apart merely because it owns that node's leading gap.
            if (!window(part.begin, node_begin) || !emit(node_begin, node_end, false) ||
                !window(node_end, part.end)) return result;
            continue;
        }
        if (part.depth == 64 || result.visited_nodes >= kMaxSyntaxNodes) {
            result.syntax_complete = false;
            if (!window(part.begin, part.end)) return result;
            continue;
        }
        std::vector<Pending> children;
        std::size_t position = part.begin;
        bool valid = true;
        TreeCursor cursor(part.node);
        if (ts_tree_cursor_goto_first_child(cursor.get())) do {
            if (++result.visited_nodes > kMaxSyntaxNodes) { valid = false; break; }
            const auto child = ts_tree_cursor_current_node(cursor.get());
            if (!ts_node_is_named(child)) continue;
            const auto start = ts_node_start_byte(child), end = ts_node_end_byte(child);
            if (end == start) continue;
            if (start < position || end > part.end || end < start) { valid = false; break; }
            // Leading gaps and the final suffix keep punctuation/comments and
            // whitespace in exactly one piece, without a separate text copy.
            children.push_back({child, position, end, part.depth + 1});
            position = end;
        } while (ts_tree_cursor_goto_next_sibling(cursor.get()));
        if (!valid || children.empty()) {
            if (!valid) result.syntax_complete = false;
            if (!window(part.begin, part.end)) return result;
            continue;
        }
        children.back().end = part.end;
        for (auto it = children.rbegin(); it != children.rend(); ++it) pending.push_back(*it);
    }
    result.coverage_complete = true;
    return result;
}

}  // namespace

namespace structure {
ScriptInterface collect_script_exports(TSNode root, std::string_view source);
}

ScriptInterface script_interface(std::string_view source, std::string_view path) {
    if (source_script_path(path)) {
        const ParsedSource parsed(source, path);
        if (parsed.tree && !parsed.input.cancelled) {
            const auto root = ts_tree_root_node(parsed.tree.get());
            if (!ts_node_has_error(root)) return structure::collect_script_exports(root, source);
        }
    }
    return {{}, {}, false};
}

// Supplement the ordinary programming-language facts only for an explicit
// inspection. Plain variables need not expand the persistent search index.
SyntaxFacts inspection_declarations(std::string_view content, std::string_view path) {
    const ParsedSource parsed(content, path);
    auto facts = parsed.facts(path);
    if (facts.complete && source_script_path(path)) {
        const auto module = structure::collect_script_exports(ts_tree_root_node(parsed.tree.get()), content);
        std::set<std::pair<int, std::string>> declared;
        for (const auto& decl : facts.declarations) declared.emplace(decl.line, decl.name);
        for (const auto& local : module.locals) {
            if (local.kind == "import" || declared.contains({local.line, local.name})) continue;
            facts.declarations.push_back({local.name, local.kind, true, local.line, local.line, local.end_line});
        }
        for (const auto& item : module.exports) {
            if (item.kind == "expression")
                facts.declarations.push_back({"default", "expression", true, item.line, item.line, item.end_line});
        }
    }
    return facts;
}

namespace {
// Follow the predicate itself. A comparison used to form an argument,
// a lambda or a subscript is not the operation that controls this branch.
TSNode unwrap_condition(TSNode node) {
    for (unsigned depth = 0; depth < 8; ++depth) {
        const auto type = structure::node_type(node);
        if (type != "condition_clause" && type != "parenthesized_expression") break;
        node = structure::child(node, 0);
    }
    return node;
}

unsigned branch_comparisons(TSNode node, unsigned depth = 0) {
    if (depth == 8 || ts_node_is_null(node)) return 0;
    node = unwrap_condition(node);
    const auto type = structure::node_type(node);
    if (type == "comparison_operator") return 1;
    if (type != "binary_expression" && type != "boolean_operator") return 0;
    const auto op = structure::node_type(structure::field(node, "operator"));
    if (op == "||" || op == "&&" || op == "or" || op == "and")
        return branch_comparisons(structure::field(node, "left"), depth + 1) +
               branch_comparisons(structure::field(node, "right"), depth + 1);
    return op == "<" || op == ">" || op == "<=" || op == ">=" ||
           op == "!=" || op == "==" || op == "!==" || op == "===";
}

// Only exact lvalues. Equal leaf names on two objects do not establish
// a relationship. A call, branch or an unsupported write ends the walk.
std::string_view comparison_name(TSNode node, std::string_view code) {
    const auto kind = structure::node_type(node);
    if (kind != "identifier" && kind != "field_expression" && kind != "member_expression" &&
        kind != "member_access_expression" && kind != "attribute") return {};
    const auto text = structure::node_text(node, code);
    if (text.size() > 128 || text.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$.->") != text.npos) return {};
    return text;
}

void guard_inputs(SyntaxGuard& guard, TSNode statement, TSNode condition, std::string_view code) {
    const auto scope = structure::node_type(structure::parent(statement));
    if (scope != "compound_statement" && scope != "statement_block" && scope != "block") return;
    condition = unwrap_condition(condition);
    if (structure::node_type(condition) != "binary_expression") return;
    const auto left = comparison_name(structure::field(condition, "left"), code);
    const auto right = comparison_name(structure::field(condition, "right"), code);
    if (left == right) return;
    auto prior = statement;
    for (int n = 0; n < 3; ++n) {
        prior = ts_node_prev_named_sibling(prior);
        if (structure::node_type(prior) != "expression_statement") break;
        const auto expression = structure::child(prior, 0);
        const auto kind = structure::node_type(expression);
        if (kind == "update_expression") {
            const auto name = comparison_name(structure::field(expression, "argument"), code);
            if (name.empty() || name == left || name == right) break;
            continue;
        }
        if (kind != "assignment_expression" && kind != "assignment") break;
        const auto name = comparison_name(structure::field(expression, "left"), code);
        if (name.empty() || (name != left && name != right) ||
            structure::node_type(ts_node_child(expression, 1)) != "=") break;
        auto& input = guard.inputs[name == left ? 0 : 1];
        if (input.end) break;
        input = {ts_node_start_byte(prior), ts_node_end_byte(prior)};
        if (guard.inputs[0].end && guard.inputs[1].end) break;
    }
}

// Only follow the straight-line success path of a small function. Never
// search descendants for a convenient allocation or a receiver spelling.
namespace outcome {
using structure::child;
using structure::field;
using structure::node_type;

TSNode uncast(TSNode value) {
    return node_type(value) == "cast_expression" &&
        node_type(field(field(value, "type"), "declarator")) == "abstract_pointer_declarator"
        ? field(value, "value") : value;
}

std::string_view identifier(TSNode node, std::string_view source) {
    return node_type(node) == "identifier" ? structure::node_text(node, source) : std::string_view{};
}

bool creates(TSNode value, std::string_view source) {
    const auto type = node_type(value);
    if (type == "new_expression") return ts_node_is_null(field(value, "placement"));
    if (type == "object_creation_expression") return true;
    if (type != "call_expression") return false;
    const auto fn = field(value, "function");
    const auto name = identifier(fn, source);
    if (name == "malloc" || name == "calloc" || name.ends_with("_malloc") || name.ends_with("_calloc"))
        return true;
    if (node_type(fn) != "qualified_identifier" || structure::node_text(field(fn, "scope"), source) != "std")
        return false;
    const auto factory = field(fn, "name");
    if (node_type(factory) != "template_function") return false;
    const auto leaf = identifier(field(factory, "name"), source);
    return leaf == "make_unique" || leaf == "make_shared";
}

struct Local {
    std::string_view name;
    TSNode value;
};

Local binding(TSNode statement, std::string_view source) {
    const auto kind = node_type(statement);
    auto decl = field(statement, "declarator");
    if (kind == "lexical_declaration" || kind == "variable_declaration") decl = child(statement, 0);
    if (node_type(decl) == "variable_declarator" && ts_node_is_null(ts_node_next_named_sibling(decl)))
        return {identifier(field(decl, "name"), source), uncast(field(decl, "value"))};
    if (node_type(decl) != "init_declarator" || !ts_node_is_null(ts_node_next_named_sibling(decl))) return {};
    auto name = field(decl, "declarator");
    if (node_type(name) == "pointer_declarator") name = field(name, "declarator");
    return {identifier(name, source), uncast(field(decl, "value"))};
}

bool parameter(TSNode owner, std::string_view name, std::string_view source) {
    if (name.empty()) return false;
    auto params = field(owner, "parameters");
    for (int i = 0; i < 3 && ts_node_is_null(params); ++i) {
        owner = field(owner, "declarator");
        params = field(owner, "parameters");
    }
    if (ts_node_is_null(params) || ts_node_named_child_count(params) > 16) return false;
    for (unsigned i = 0; i < ts_node_named_child_count(params); ++i) {
        const auto item = child(params, i);
        auto id = field(item, "name");
        if (node_type(item) == "identifier") id = item;
        if (node_type(item) == "required_parameter") id = field(item, "pattern");
        if (node_type(item) == "parameter_declaration") {
            id = field(item, "declarator");
            if (node_type(id) == "pointer_declarator") id = field(id, "declarator");
        }
        if (identifier(id, source) == name) return true;
    }
    return false;
}

std::string_view written_receiver(TSNode statement, std::string_view source) {
    if (node_type(statement) != "expression_statement") return {};
    const auto assign = child(statement, 0);
    if ((node_type(assign) != "assignment_expression" && node_type(assign) != "assignment") ||
        node_type(ts_node_child(assign, 1)) != "=") return {};
    const auto left = field(assign, "left");
    const auto kind = node_type(left);
    if (kind == "pointer_expression" && node_type(ts_node_child(left, 0)) == "*")
        return identifier(field(left, "argument"), source);
    if (kind == "field_expression" && node_type(field(left, "operator")) == "->")
        return identifier(field(left, "argument"), source);
    if (kind == "member_expression" || kind == "field_access" || kind == "attribute")
        return identifier(field(left, "object"), source);
    if (kind == "member_access_expression") return identifier(field(left, "expression"), source);
    return {};
}

SyntaxGuard::Operand origin(TSNode node, TSNode owner, std::string_view source,
                            std::string_view receiver, std::string_view argument) {
    TSNode member{};
    for (unsigned depth = 0; depth < 4; ++depth) {
        const auto type = node_type(node);
        if (type != "field_expression" && type != "field_access" && type != "member_expression" &&
            type != "member_access_expression" && type != "attribute") break;
        if (ts_node_named_child_count(node) != 2) return {};
        member = child(node, 1);
        node = child(node, 0);
    }
    const auto base = identifier(node, source);
    const bool own = base == receiver || base == argument;
    if (!own && !parameter(owner, base, source)) return {};
    const auto name = own ? member : node;
    if (ts_node_is_null(name) || ts_node_end_byte(name) > UINT16_MAX) return {};
    return {static_cast<std::uint16_t>(ts_node_start_byte(name)),
            static_cast<std::uint16_t>(ts_node_end_byte(name)), own};
}

GuardEffect after_exit(TSNode owner, TSNode check, TSNode action, std::string_view source,
                       std::array<SyntaxGuard::Operand, 2>& operands) {
    constexpr auto none = GuardEffect::none;
    if (!ts_node_eq(structure::parent(check), field(owner, "body")) ||
        !ts_node_is_null(field(check, "alternative"))) return none;
    if (node_type(action) == "return_statement") {
        const auto result = structure::node_text(child(action, 0), source);
        if (!result.empty() && result != "false" && result != "null" && result != "nullptr" &&
            result != "NULL" && result != "None" && result != "0") return none;
    } else if (node_type(action) != "throw_statement" && node_type(action) != "raise_statement") return none;
    auto next = ts_node_next_named_sibling(check);
    if (node_type(next) == "return_statement")
        return creates(uncast(child(next, 0)), source) ? GuardEffect::return_new : none;
    const auto local = binding(next, source);
    if (!local.name.empty() && creates(local.value, source)) {
        next = ts_node_next_named_sibling(next);
        if (written_receiver(next, source) == local.name) next = ts_node_next_named_sibling(next);
        if (node_type(next) == "return_statement" && identifier(uncast(child(next, 0)), source) == local.name)
            return GuardEffect::return_new;
        return none;
    }
    // A write through a parameter can use one immediate local alias.
    // Do not look through a previous statement that could rebind it.
    const auto prior = ts_node_prev_named_sibling(check);
    const auto alias = local.name.empty() ? binding(prior, source) : local;
    if (!ts_node_is_null(prior) && (!local.name.empty() || alias.name.empty() ||
            !ts_node_is_null(ts_node_prev_named_sibling(prior)))) return none;
    if (!local.name.empty()) next = ts_node_next_named_sibling(next);
    const auto receiver = written_receiver(next, source);
    if (receiver.empty() || (!alias.name.empty() && receiver != alias.name)) return none;
    const auto argument = alias.name.empty() ? receiver : identifier(alias.value, source);
    if (!parameter(owner, argument, source)) return none;
    // An incidental write before constructing a result is not an update.
    const auto tail = ts_node_next_named_sibling(next);
    if (!ts_node_is_null(tail)) {
        if (node_type(tail) != "return_statement") return none;
        const auto result = structure::node_text(child(tail, 0), source);
        if (!result.empty() && result != "true" && result != "True" && result != "1" &&
            result != receiver && result != argument) return none;
    }
    const auto test = unwrap_condition(field(check, "condition"));
    if (node_type(test) == "binary_expression") {
        operands[0] = origin(field(test, "left"), owner, source, receiver, argument);
        operands[1] = origin(field(test, "right"), owner, source, receiver, argument);
    }
    return GuardEffect::write_input;
}
} // namespace outcome
}

void verify_local_checks(std::string_view source, std::string_view path, std::size_t focus_begin,
                         std::size_t focus_end, std::vector<LocalCheck>& checks) {
    if (checks.empty() || checks.size() > 8 || source.size() > 64 * 1024 ||
        focus_end > source.size() || focus_begin >= focus_end) return;
    const ParsedSource parsed(source, path);
    if (!parsed.tree || parsed.input.cancelled ||
        (parsed.language != SyntaxLanguage::Cpp && parsed.language != SyntaxLanguage::C)) return;
    const auto root = ts_tree_root_node(parsed.tree.get());
    for (auto& check : checks) {
        if (check.begin >= source.size()) continue;
        const auto at = static_cast<uint32_t>(check.begin);
        auto node = ts_node_descendant_for_byte_range(root, at, at + 1);
        if (structure::node_type(node) == "if") node = structure::parent(node);
        if (structure::node_type(node) != "if_statement" || ts_node_start_byte(node) != at ||
            ts_node_has_error(node)) continue;
        const auto condition = structure::field(node, "condition");
        const auto count = branch_comparisons(condition);
        if (!count) continue;
        // An error elsewhere (often in a macro) cannot license a guessed
        // function range. Require real braces, no recovery node on the
        // path to the check and the selected excerpt in the same body.
        auto parent = structure::parent(node);
        for (int depth = 0; depth < 64 && !ts_node_is_null(parent); ++depth) {
            const auto kind = structure::node_type(parent);
            if (kind == "lambda_expression" || ts_node_is_error(parent)) break;
            if (kind == "function_definition") {
                const auto body = structure::field(parent, "body");
                if (!ts_node_has_error(parent) || structure::node_type(body) != "compound_statement" ||
                    ts_node_child_count(body) < 2 || ts_node_start_byte(body) >= focus_end ||
                    ts_node_end_byte(body) <= focus_begin ||
                    ts_node_start_byte(body) > at || ts_node_end_byte(body) < ts_node_end_byte(node)) break;
                const auto open = ts_node_child(body, 0);
                const auto close = ts_node_child(body, ts_node_child_count(body) - 1);
                if (structure::node_type(open) != "{" || structure::node_type(close) != "}" ||
                    ts_node_is_missing(open) || ts_node_is_missing(close)) break;
                check.comparisons = count;
                check.condition_end = ts_node_end_byte(condition);
                check.end = ts_node_end_byte(node);
                break;
            }
            parent = structure::parent(parent);
        }
    }
}

// A two-sided test must compare the same local against opposite bounds.
// An adjacent assignment counts only if it updates that same value.
static void native_bounds(SyntaxGuard& guard, TSNode condition, TSNode action, std::string_view source) {
    using structure::field;
    using structure::node_type;
    const auto test = unwrap_condition(condition);
    if (node_type(test) != "binary_expression") return;
    const auto op = node_type(field(test, "operator"));
    if (op != "||" && op != "&&") return;
    const auto left = unwrap_condition(field(test, "left")), right = unwrap_condition(field(test, "right"));
    if (node_type(left) != "binary_expression" || node_type(right) != "binary_expression") return;
    const auto lower = node_type(field(left, "operator")), upper = node_type(field(right, "operator"));
    if (!(((lower == "<" || lower == "<=") && (upper == ">" || upper == ">=")) ||
          ((upper == "<" || upper == "<=") && (lower == ">" || lower == ">=")))) return;
    const auto variable = field(left, "left");
    const auto name = structure::node_text(variable, source);
    const auto same = [&](TSNode node) {
        return node_type(node) == "identifier" && structure::node_text(node, source) == name;
    };
    if (node_type(variable) != "identifier" || !same(field(right, "left"))) return;
    guard.paired_bounds = true;
    if (node_type(action) != "expression_statement") return;
    const auto store = structure::child(action, 0);
    if (node_type(store) != "assignment_expression" || !same(field(store, "left"))) return;
    auto update = node_type(field(store, "operator"));
    if (update == "=") {
        const auto value = unwrap_condition(field(store, "right"));
        if (node_type(value) != "binary_expression" || !same(field(value, "left"))) return;
        update = node_type(field(value, "operator"));
    } else if (update.size() == 2 && update.back() == '=') update.remove_suffix(1);
    if (update.size() == 1) guard.update_operator = update.front();
}

static bool callable_node(std::string_view kind) {
    return kind == "function_definition" || kind == "method_definition" ||
        kind == "function_declaration" || kind == "method_declaration" || kind == "arrow_function" ||
        kind == "function_expression" || kind == "lambda_expression" || kind == "local_function_statement";
}

bool same_field_owner(std::string_view declaration, std::string_view path,
                      std::size_t anchor, std::size_t assignment) {
    if (declaration.size() > 64 * 1024 || anchor >= declaration.size() || assignment >= declaration.size())
        return false;
    const ParsedSource parsed(declaration, path);
    if (!parsed.tree || parsed.input.cancelled) return false;
    const auto root = ts_tree_root_node(parsed.tree.get());
    if (ts_node_has_error(root)) return false;
    const auto owner = [&](std::size_t pos) -> TSNode {
        const auto at = static_cast<uint32_t>(pos);
        auto node = ts_node_descendant_for_byte_range(root, at, at + 1);
        TSNode found{};
        for (unsigned depth = 0; depth < 64 && !ts_node_is_null(node); ++depth) {
            const auto kind = structure::node_type(node);
            if (kind == "comment" || kind == "string_literal" || kind == "raw_string_literal" ||
                kind == "template_string" || kind == "lambda") return {};
            if (callable_node(kind)) {
                if (!ts_node_is_null(found)) return {};
                found = node;
            }
            node = structure::parent(node);
        }
        return ts_node_is_null(node) ? found : TSNode{};
    };
    const auto first = owner(anchor);
    return !ts_node_is_null(first) && ts_node_eq(first, owner(assignment));
}

static std::optional<std::vector<SyntaxGuard>> collect_guards(
        TSNode root, std::string_view declaration, bool inspect_effect, bool native = false,
        NativeFloatTypes* types = nullptr) {
    TreeCursor cursor(root);
    std::vector<SyntaxGuard> guards;
    TSNode owner{};
    std::size_t owner_end = native ? ts_node_end_byte(root) : 0;
    std::size_t visited = 0;
    for (;;) {
        if (++visited > 4096) return {};
        const auto node = ts_tree_cursor_current_node(cursor.get());
        const auto kind = structure::node_type(node);
        const bool callable = callable_node(kind);
        // A physical line can contain more than one top-level callable.
        // Do not lend a sibling's conditions to the first declaration.
        if (callable && owner_end && ts_node_start_byte(node) >= owner_end) return {};
        const bool nested = callable && owner_end;
        if (types && kind == "primitive_type") {
            const auto type = structure::node_text(node, declaration);
            types->has_float |= type == "float";
            types->has_double |= type == "double";
        }
        if (callable && !nested) {
            owner = node;
            owner_end = ts_node_end_byte(node);
        }
        if (kind == "if_statement" && ts_node_start_byte(node) < owner_end) {
            const auto condition = structure::field(node, "condition");
            const auto consequence = structure::field(node, "consequence");
            auto action = consequence, tail = consequence;
            const auto block = structure::node_type(action);
            if (block == "block" || block == "compound_statement" || block == "statement_block") {
                action = structure::child(action, 0);
                while (!ts_node_is_null(action) && ts_node_is_extra(action))
                    action = ts_node_next_named_sibling(action);
                if (const auto count = ts_node_named_child_count(consequence))
                    tail = ts_node_named_child(consequence, count - 1);
            }
            if (!ts_node_is_null(condition)) {
                if (guards.size() == 160) return {};
                const auto end = ts_node_end_byte(condition);
                const bool simple = !ts_node_is_null(action) && structure::node_type(action) != "if_statement";
                const auto exits = [](TSNode statement) {
                    const auto type = structure::node_type(statement);
                    return type == "return_statement" || type == "throw_statement" ||
                        type == "raise_statement" || type == "break_statement" || type == "continue_statement";
                };
                const auto comparisons = branch_comparisons(condition);
                guards.push_back({ts_node_start_byte(condition), end,
                    simple ? ts_node_start_byte(action) : end, simple ? ts_node_end_byte(action) : end,
                    ts_node_start_byte(structure::parent(node)), exits(action) ? comparisons : 0, {},
                    ts_node_start_byte(node), ts_node_is_null(consequence) ? end : ts_node_end_byte(consequence),
                    comparisons != 0, exits(tail)});
                if (guards.back().comparisons == 1) guard_inputs(guards.back(), node, condition, declaration);
                if (native && comparisons == 2) native_bounds(guards.back(), condition, action, declaration);
                if (inspect_effect && guards.back().comparisons)
                    guards.back().effect = outcome::after_exit(owner, node, action, declaration, guards.back().operands);
            }
        }
        if (!nested && ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
            if (!ts_tree_cursor_goto_parent(cursor.get())) return guards;
        }
    }
}

std::vector<SyntaxGuard> declaration_guards(std::string_view declaration, std::string_view path, bool inspect_effect) {
    if (declaration.size() > 64 * 1024 || declaration.find("if") == declaration.npos) return {};
    const ParsedSource parsed(declaration, path);
    if (!parsed.tree || parsed.input.cancelled) return {};
    const auto root = ts_tree_root_node(parsed.tree.get());
    if (ts_node_has_error(root)) return {};
    auto guards = collect_guards(root, declaration, inspect_effect);
    return guards ? std::move(*guards) : std::vector<SyntaxGuard>{};
}

std::optional<std::vector<SyntaxGuard>> native_body_guards(
        std::string_view span, std::string_view path, const NativeBody& expected, NativeFloatTypes* types) {
    if (types) *types = {};
    if (!expected.valid() || span.size() != static_cast<std::size_t>(expected.end - expected.begin)) return {};
    const ParsedSource parsed(span, path);
    if (!parsed.tree || parsed.input.cancelled || parsed.input.parser_failed ||
        (parsed.language != SyntaxLanguage::Cpp && parsed.language != SyntaxLanguage::C)) return {};
    const auto root = ts_tree_root_node(parsed.tree.get());
    if (structure::node_type(root) != "translation_unit" || ts_node_child_count(root) != 1) return {};
    const auto fn = ts_node_child(root, 0);
    const auto actual = structure::native_body(fn, span);
    if (!actual.valid() || actual.begin || actual.end != expected.end - expected.begin ||
        actual.name != expected.name - expected.begin || actual.name_end != expected.name_end - expected.begin ||
        actual.open != expected.open - expected.begin) return {};
    // Never consult damaged parameters for operand origin or operation hints.
    return collect_guards(structure::field(fn, "body"), span, false, true, types);
}

namespace {
TSNode java_root(const ParsedSource& parsed) {
    if (!parsed.tree || parsed.input.cancelled || parsed.input.parser_failed) return {};
    const auto root = ts_tree_root_node(parsed.tree.get());
    return ts_node_has_error(root) ? TSNode{} : root;
}

// The spelling of an unimported parameter type is a lookup hint for a
// sibling file. It never changes the graph's explicit-import requirement.
std::string_view java_package(TSNode root, std::string_view source, std::string_view type) {
    using namespace structure;
    std::string_view package;
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        if (node_type(n) == "package_declaration" && ts_node_named_child_count(n) == 1)
            package = structure::node_text(child(n, 0), source);
        if (node_type(n) == "import_declaration") {
            const auto imported = child(n, 0);
            if (ts_node_named_child_count(n) != 1 || node_type(imported) != "scoped_identifier" ||
                structure::node_text(field(imported, "name"), source) == type) return {};
        }
    }
    return package;
}

JavaName java_name(std::string_view name, std::string_view text) {
    if (name.empty()) return {};
    return {static_cast<std::uint32_t>(name.data() - text.data()), static_cast<std::uint32_t>(name.size())};
}

// A zero first line marks a rejected occurrence.
// Even an ineligible invocation must disqualify another use of the same pair.
void inspect_write(JavaKeyWrite& site, TSNode root, TSNode node, std::string_view text) {
    using namespace structure;
    const auto statement = parent(node), args = field(node, "arguments");
    if (node_type(statement) != "expression_statement" || list_arity(args) != 2) return;
    auto owner = parent(statement);
    for (unsigned depth = 0; depth < kPathDepthLimit && node_type(owner) != "method_declaration"; ++depth) {
        if (ts_node_is_null(owner) || node_type(owner) == "lambda_expression" || node_type(owner) == "class_body") return;
        owner = parent(owner);
    }
    if (node_type(owner) != "method_declaration" || node_type(parent(parent(parent(owner)))) != "program") return;
    site.first = line_of(statement);
    site.last = end_line_of(statement);
    // Graph call sites have line precision. Only let the first hop use
    // the statement if no other expression shares either boundary line.
    const auto begin = ts_node_start_byte(statement), end = ts_node_end_byte(statement);
    const auto first = text.rfind('\n', begin) + 1;
    const auto last = text.find('\n', end);
    if (text.substr(first, begin - first).find_first_not_of(" \t\r") == text.npos &&
        text.substr(end, last - end).find_first_not_of(" \t\r") == text.npos)
        site.owner_start = line_of(owner);
    site.owner = java_name(structure::node_text(field(owner, "name"), text), text);
    const auto value = list_item(args, 1), input = field(value, "object");
    if (node_type(value) != "method_invocation" || node_type(input) != "identifier" ||
        structure::node_text(field(value, "name"), text) != site.key.in(text)) return;
    const auto parameters = field(owner, "parameters");
    for (auto p = child(parameters, 0); !ts_node_is_null(p); p = ts_node_next_named_sibling(p)) {
        const auto type = field(p, "type");
        if (node_type(type) != "type_identifier" ||
            structure::node_text(field(p, "name"), text) != structure::node_text(input, text)) continue;
        const auto name = structure::node_text(type, text);
        if (name.empty() || name.size() > 128 || name.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != name.npos) return;
        site.parameter_type = java_name(name, text);
        site.package = java_name(java_package(root, text, name), text);
        site.arguments = static_cast<unsigned>(list_arity(field(value, "arguments")));
        return;
    }
}

std::vector<JavaKeyWrite> collect_java_writes(const ParsedSource& parsed, std::string_view receiver = {},
                                              std::string_view key = {}) {
    using namespace structure;
    const auto root = java_root(parsed);
    if (ts_node_is_null(root)) return {};
    const auto text = parsed.input.content;
    std::vector<JavaKeyWrite> sites;
    const auto observe = [&](TSNode node) {
        const auto method = structure::node_text(field(node, "name"), text);
        if (method != "set" && method != "put") return;
        const auto object = field(node, "object");
        if (node_type(object) != "identifier") return;
        const auto name = structure::node_text(object, text);
        const auto literal = structure::node_text(list_item(field(node, "arguments"), 0), text);
        if (literal.size() < 3 || literal.size() > 66 || literal.front() != '"' || literal.back() != '"') return;
        const auto field_name = literal.substr(1, literal.size() - 2);
        for (auto& site : sites) {
            if (site.receiver.in(text) != name || site.key.in(text) != field_name) continue;
            // Preserve only the spelling positions. The first occurrence
            // must no longer carry an owner or parameter hint.
            site = JavaKeyWrite{0, 0, 0, site.receiver, site.key, {}};
            return;
        }
        // Continue checking duplicates after the speculative slots fill.
        // The explicitly requested pair always has a slot, even at EOF.
        if (sites.size() >= 16 && (name != receiver || field_name != key)) return;
        auto& site = sites.emplace_back();
        site.receiver = java_name(name, text);
        site.key = java_name(field_name, text);
        inspect_write(site, root, node, text);
    };
    TreeCursor cursor(root);
    for (std::size_t visited = 0; visited < kMaxSyntaxNodes; ++visited) {
        const auto node = ts_tree_cursor_current_node(cursor.get());
        if (node_type(node) == "method_invocation") observe(node);
        if (ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
            if (!ts_tree_cursor_goto_parent(cursor.get())) return sites;
    }
    return {}; // Incomplete traversal cannot establish uniqueness.
}
} // namespace

std::optional<JavaInvocation> JavaInvocations::find(Binding file, std::string_view text, std::string_view type,
                                                    int first, int last, std::string_view callee) {
    using namespace structure;
    static_assert(sizeof(JavaInvocations) + sizeof(Window) * std::tuple_size_v<decltype(windows)> <= budget);
    auto* cache = file.canonical ? file.cache : nullptr;
    if (cache) {
        for (const auto& window : cache->windows) {
            if (!window || window->canonical != file.canonical || window->first != first ||
                window->last != last || window->type.in(text) != type) continue;
            ++cache->reused;
            std::optional<JavaInvocation> result;
            for (const auto& site : std::span(window->sites).first(window->count)) {
                if (site.callee.in(text) != callee) continue;
                if (result) return {};
                result = JavaInvocation{window->method.in(text), site.first, site.last};
            }
            return result;
        }
    }
    const ParsedSource parsed(text, ".java");
    const auto root = java_root(parsed);
    if (ts_node_is_null(root)) return {};
    TSNode owner{}, definition{};
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        if (node_type(n) != "class_declaration" || structure::node_text(field(n, "name"), text) != type) continue;
        if (!ts_node_is_null(owner)) return {};
        owner = n;
        for (auto m = child(field(n, "body"), 0); !ts_node_is_null(m); m = ts_node_next_named_sibling(m)) {
            if (node_type(m) != "method_declaration") continue;
            const int header = line_of(field(m, "name"));
            if (header < first || header > last || end_line_of(m) <= last) continue;
            if (!ts_node_is_null(definition)) return {};
            definition = m;
        }
    }
    const auto body = field(definition, "body");
    if (ts_node_is_null(body)) return {};
    const auto name = structure::node_text(field(definition, "name"), text);
    for (auto m = child(field(owner, "body"), 0); !ts_node_is_null(m); m = ts_node_next_named_sibling(m)) {
        if (node_type(m) == "method_declaration" && !ts_node_eq(m, definition) &&
            structure::node_text(field(m, "name"), text) == name) return {};
    }
    std::unique_ptr<Window> pending;
    if (cache) {
        pending = std::make_unique<Window>();
        pending->canonical = file.canonical;
        pending->type = java_name(structure::node_text(field(owner, "name"), text), text);
        pending->method = java_name(name, text);
        pending->first = first;
        pending->last = last;
    }
    std::optional<JavaInvocation> result;
    TreeCursor cursor(body);
    for (std::size_t visited = 0; visited < kMaxSyntaxNodes; ++visited) {
        const auto node = ts_tree_cursor_current_node(cursor.get());
        const auto kind = node_type(node);
        if (kind == "method_invocation") {
            const auto id = structure::node_text(field(node, "name"), text);
            if (pending && pending->count == pending->sites.size()) pending.reset();
            if (pending) pending->sites[pending->count++] = {java_name(id, text), line_of(node), end_line_of(node)};
            if (id == callee) {
                if (result) return {};
                result = JavaInvocation{name, line_of(node), end_line_of(node)};
            }
        }
        // Keep lambdas in lexical scope, but never borrow a nested type's body.
        if (kind != "class_body" && kind != "enum_body" && kind != "interface_body" &&
            ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get())) {
            if (ts_tree_cursor_goto_parent(cursor.get())) continue;
            // Only a completed walk can exclude a late duplicate. An
            // overflowing method still has its ordinary uncached result.
            if (pending && result) {
                cache->windows[cache->next] = std::move(pending);
                cache->next = (cache->next + 1) % cache->windows.size();
            }
            return result;
        }
    }
    return {};
}

std::vector<JavaKeyWrite> java_key_writes(std::string_view text, std::string_view receiver, std::string_view key) {
    return collect_java_writes(ParsedSource(text, ".java"), receiver, key);
}

std::optional<std::pair<int, int>> java_key_peer(std::string_view text, const JavaKeyWrite& write,
                                                 std::string_view writer) {
    using namespace structure;
    if (!write.eligible()) return {};
    const auto key = write.key.in(writer);
    const auto type = write.parameter_type.in(writer);
    const auto package = write.package.in(writer);
    const ParsedSource parsed(text, ".java");
    const auto root = java_root(parsed);
    if (ts_node_is_null(root) || package.empty() || java_package(root, text, type) != package) return {};
    std::optional<std::pair<int, int>> result;
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        if (node_type(n) != "class_declaration" ||
            structure::node_text(field(n, "name"), text) != type) continue;
        const auto body = field(n, "body");
        for (auto m = child(body, 0); !ts_node_is_null(m); m = ts_node_next_named_sibling(m)) {
            if (node_type(m) != "method_declaration" || structure::node_text(field(m, "name"), text) != key) continue;
            const int count = list_arity(field(m, "parameters"));
            if (result || ts_node_is_null(field(m, "body")) || count < 0 ||
                static_cast<unsigned>(count) != write.arguments) return {};
            result.emplace(line_of(m), end_line_of(m));
        }
    }
    return result;
}

SyntaxFacts inspect_contract_syntax(std::string_view content, std::string_view path) {
    ParsedSource parsed(content, path);
    std::string projected;
    if (parsed.structure == "sql" && parsed.tree && !parsed.input.cancelled &&
        ts_node_has_error(ts_tree_root_node(parsed.tree.get())) &&
        structure::sql_contract_projection(ts_tree_root_node(parsed.tree.get()), content, projected,
                                           parsed.input.syntax_nodes, kMaxSyntaxNodes)) {
        // Contract inspection needs object names and source coordinates
        // only. Reparse the entire offset-preserving projection once,
        // charging both passes to the same input and traversal budgets.
        parsed.tree.reset();
        parsed.input.content = projected;
        parsed.tree = parse_syntax_tree(parsed.input, structure_grammar(parsed.structure));
    }
    return parsed.facts(path, true);
}

SyntaxFacts inspect_source_syntax(std::string_view content, std::string_view path, SyntaxChunking* routing) {
    const ParsedSource parsed(content, path);
    if (routing) *routing = parsed.partition(SyntaxChunking::default_bytes, SyntaxChunking::default_chunks);
    return parsed.facts(path);
}

SyntaxChunking chunk_source_syntax(std::string_view content, std::string_view path,
                                  std::size_t max_bytes, std::size_t max_chunks,
                                  std::vector<JavaKeyWrite>* writes) {
    if (max_bytes < 4 || max_bytes > 65536 || max_chunks == 0 || max_chunks > 16384)
        throw std::invalid_argument("Invalid syntax chunk budget.");
    const ParsedSource parsed(content, path);
    auto plan = parsed.partition(max_bytes, max_chunks);
    if (writes) {
        writes->clear();
        if (parsed.language == SyntaxLanguage::Java && plan.syntax_complete && plan.coverage_complete)
            *writes = collect_java_writes(parsed);
    }
    return plan;
}

}  // namespace shin::context
