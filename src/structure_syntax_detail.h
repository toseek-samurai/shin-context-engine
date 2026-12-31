#pragma once

#include "structure_syntax.h"
#include <algorithm>

namespace shin::context::structure {

NativeBody native_body(TSNode node, std::string_view source);

inline constexpr std::size_t kObservationLimit = 512;
inline constexpr unsigned kPathDepthLimit = 64;

class TreeCursor {
public:
    explicit TreeCursor(TSNode node) : cursor_(ts_tree_cursor_new(node)) {}
    ~TreeCursor() { ts_tree_cursor_delete(&cursor_); }
    TreeCursor(const TreeCursor&) = delete;
    TreeCursor& operator=(const TreeCursor&) = delete;
    TSTreeCursor* get() { return &cursor_; }

private:
    TSTreeCursor cursor_;
};

inline std::string_view node_type(TSNode node) {
    return ts_node_is_null(node) ? std::string_view{} : ts_node_type(node);
}

inline bool script_class(std::string_view kind) {
    return kind == "class_declaration" || kind == "abstract_class_declaration";
}

inline TSNode field(TSNode node, std::string_view name) {
    return ts_node_is_null(node) ? TSNode{} :
        ts_node_child_by_field_name(node, name.data(), static_cast<uint32_t>(name.size()));
}

inline TSNode child(TSNode node, uint32_t index) {
    return ts_node_is_null(node) ? TSNode{} : ts_node_named_child(node, index);
}

// Named children include comments. In a list, only grammar children
// occupy argument, parameter or binding positions.
inline TSNode list_item(TSNode list, unsigned index) {
    for (auto n = child(list, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n))
        if (!ts_node_is_extra(n) && index-- == 0) return n;
    return {};
}

inline int list_arity(TSNode list) {
    if (ts_node_is_null(list) || ts_node_has_error(list)) return -1;
    int count = 0;
    for (auto n = child(list, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        if (node_type(n) == "spread_parameter") return -1;
        if (!ts_node_is_extra(n) && node_type(n) != "receiver_parameter") ++count;
    }
    return count;
}

inline TSNode parent(TSNode node) {
    return ts_node_is_null(node) ? TSNode{} : ts_node_parent(node);
}

inline std::string_view node_text(TSNode node, std::string_view source) {
    if (ts_node_is_null(node) || ts_node_has_error(node)) return {};
    const auto start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    if (end <= start || end > source.size()) return {};
    return source.substr(start, end - start);
}

inline std::string_view literal(std::string_view value, bool qualified = false) {
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
        value.remove_prefix(1);
        value.remove_suffix(1);
    }
    if (value.empty() || value.size() > 160 || !std::all_of(value.begin(), value.end(), [qualified](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-' || (qualified && c == '.');
        })) return {};
    return value;
}

inline int line_of(TSNode node) {
    return static_cast<int>(ts_node_start_point(node).row) + 1;
}

inline int end_line_of(TSNode node) {
    const auto end = ts_node_end_point(node);
    return std::max(line_of(node), static_cast<int>(end.row) + (end.column ? 1 : 0));
}

inline std::string_view filename(std::string_view path) {
    const auto separator = path.rfind('/');
    return separator == std::string_view::npos ? path : path.substr(separator + 1);
}

struct Observations {
    SyntaxFacts& facts;
    std::string_view content;

    bool exhausted() const {
        if (facts.declarations.size() + facts.relations.size() + facts.method_calls.size() < kObservationLimit) return false;
        facts.complete = false;
        return true;
    }

    void declaration(TSNode range, TSNode at, std::string_view name, std::string_view kind,
                     bool top_level = false) const {
        if (name.empty() || name.size() > 512 || node_text(range, content).empty() ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }) || exhausted()) return;
        facts.declarations.push_back({std::string(name), std::string(kind), top_level, line_of(at),
                                      line_of(range), end_line_of(range), ts_node_start_byte(at)});
    }

    void relation(SyntaxRelationDomain domain, TSNode range, std::string_view name, bool definition,
                  std::string_view qualifier = {}, std::string_view kind = "source-reference",
                  int line_offset = 0) const {
        if (name.empty() || name.size() > 512 || qualifier.size() > 512 ||
            node_text(range, content).empty() || exhausted()) return;
        facts.relations.push_back({domain, std::string(name), line_of(range) + line_offset,
                                  end_line_of(range), definition, std::string(qualifier), std::string(kind)});
    }
};

inline void route(const Observations& out, TSNode node, std::string_view verb, std::string_view path,
                  std::string_view role) {
    if (path.size() < 2 || path.size() > 240 || !path.starts_with('/') || path.starts_with("//") ||
        path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./{}-") != path.npos)
        return;
    const auto label = std::string(verb) + " " + std::string(path);
    out.declaration(node, node, label, role);
}

void inspect_python(const Observations& out, TSNode node);
void inspect_python_links(const Observations& out, TSNode root);
void inspect_script_links(const Observations& out, TSNode root, bool contracts);
void inspect_member_links(const Observations& out, TSNode root, bool contracts);
void inspect_cpp_calls(const Observations& out, TSNode root, bool c_file, bool header);
void inspect_kotlin(const Observations& out, TSNode node);
void inspect_gradle(const Observations& out, TSNode node, std::string_view path);
void inspect_gradle_catalog(const Observations& out, TSNode node);
bool sql_contract_projection(TSNode root, std::string_view source, std::string& projected,
                             std::size_t& visited, std::size_t limit);
void inspect_sql(const Observations& out, TSNode node, bool contracts);
void inspect_dockerfile(const Observations& out, TSNode node);
void inspect_docker_links(const Observations& out, TSNode root);
void inspect_shell(const Observations& out, TSNode node);

struct ShellScript {
    std::string_view path;
    int line_offset = 0;
};

ShellScript observe_shell_script(TSNode root, std::string_view content);
ShellScript parse_shell_script(std::string_view content);

}  // namespace shin::context::structure
