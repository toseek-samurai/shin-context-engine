#include "structure_syntax_detail.h"
#include <re2/re2.h>

namespace shin::context::structure {
namespace {

TSNode immediate_child(TSNode node, std::string_view type) {
    for (auto candidate = child(node, 0); !ts_node_is_null(candidate); candidate = ts_node_next_named_sibling(candidate)) {
        if (node_type(candidate) == type) return candidate;
    }
    return {};
}

std::string sql_identifier(TSNode node, std::string_view content) {
    auto text = node_text(node, content);
    const bool quoted = text.size() >= 2 && text.front() == '"' && text.back() == '"';
    if (quoted) text = text.substr(1, text.size() - 2);
    if (text.empty() || text.size() > 160 || !std::all_of(text.begin(), text.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
        })) return {};
    std::string result(text);
    // PostgreSQL folds unquoted identifiers, while simple quoted names are
    // case sensitive. Keep them distinct in the published graph.
    if (!quoted) for (char& c : result) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return result;
}

bool local_cte(TSNode node, std::string_view name, std::string_view content) {
    for (unsigned depth = 0; !ts_node_is_null(node); ++depth, node = parent(node)) {
        if (depth == kPathDepthLimit) return true;
        if (node_type(node) != "statement") continue;
        for (auto part = child(node, 0); !ts_node_is_null(part); part = ts_node_next_named_sibling(part)) {
            if (node_type(part) == "cte" && sql_identifier(child(part, 0), content) == name) return true;
        }
    }
    return false;
}

// The grammar rejects the name before FOREIGN KEY and BY DEFAULT in
// identity columns. Recognize only those complete clauses at their AST
// positions. A comment, expression or different recovery shape must fail.
bool project_table_clause(TSNode error, std::string_view source, std::string& projected) {
    const auto owner = parent(error);
    if (node_type(parent(owner)) != "column_definitions" ||
        node_type(parent(parent(owner))) != "create_table") return false;
    const auto next = ts_node_next_named_sibling(error);
    const auto start = ts_node_start_byte(error);
    auto end = ts_node_end_byte(error);
    if (node_type(owner) == "constraints" && node_type(next) == "constraint" &&
        node_type(child(next, 0)) == "keyword_key" && node_type(child(error, 1)) == "identifier") {
        static const re2::RE2 prefix(R"((?i)(constraint[ \t\r\n]+[a-z_][a-z0-9_$]*[ \t\r\n]+)foreign)");
        re2::StringPiece name;
        if (!re2::RE2::FullMatch(source.substr(start, end - start), prefix, &name)) return false;
        end = start + static_cast<uint32_t>(name.size());
    } else if (node_type(owner) == "column_definition" && node_type(next) == "keyword_as") {
        const auto identity = ts_node_next_named_sibling(next);
        if (node_type(identity) != "field") return false;
        end = ts_node_end_byte(identity);
        static const re2::RE2 clause(R"((?i)generated[ \t\r\n]+by[ \t\r\n]+default[ \t\r\n]+as[ \t\r\n]+identity)");
        if (!re2::RE2::FullMatch(source.substr(start, end - start), clause)) return false;
    } else return false;
    if (projected.empty()) projected.assign(source);
    for (auto i = start; i < end; ++i)
        if (projected[i] != '\n' && projected[i] != '\r') projected[i] = ' ';
    return true;
}

}  // namespace

bool sql_contract_projection(TSNode root, std::string_view source, std::string& projected,
                             std::size_t& visited, std::size_t limit) {
    TreeCursor cursor(root);
    for (;;) {
        if (++visited > limit) return false;
        const auto node = ts_tree_cursor_current_node(cursor.get());
        if (ts_node_is_missing(node) || (ts_node_is_error(node) && !project_table_clause(node, source, projected)))
            return false;
        if (ts_node_has_error(node) && ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
            if (!ts_tree_cursor_goto_parent(cursor.get())) return !projected.empty();
    }
}

void inspect_sql(const Observations& out, TSNode node, bool contracts) {
    if (node_type(node) != "object_reference") return;
    const auto owner = parent(node);
    const auto type = node_type(owner);
    const bool table = type == "create_table" || type == "create_table_as";
    const bool view = type == "create_view" || type == "create_materialized_view";
    const bool definition = (table || view) && ts_node_eq(immediate_child(owner, "object_reference"), node);
    const bool foreign_key = contracts && (type == "constraint" || type == "column_definition") &&
        node_type(ts_node_prev_named_sibling(node)) == "keyword_references";
    const bool reference = foreign_key || type == "relation" || type == "insert" ||
        (type == "from" && node_type(immediate_child(parent(owner), "delete")) == "delete");
    if (!definition && !reference) return;
    // An object reference in a column expression or a routine invocation
    // does not identify a table dependency.
    const auto name_node = field(node, "name");
    const auto schema_node = field(node, "schema");
    const auto database_node = field(node, "database");
    const auto name = sql_identifier(name_node, out.content);
    const auto schema = sql_identifier(schema_node, out.content);
    if (name.empty() || !ts_node_is_null(database_node) || (!ts_node_is_null(schema_node) && schema.empty())) return;
    const auto object = schema.empty() ? name : schema + "." + name;
    if (definition) {
        out.declaration(owner, name_node, object, table ? "table" : "view");
        out.relation(SyntaxRelationDomain::sql_object, owner, object, true);
        if (!schema.empty()) out.relation(SyntaxRelationDomain::sql_object, owner, name, true);
    } else if (!schema.empty() || !local_cte(node, name, out.content)) {
        out.relation(SyntaxRelationDomain::sql_object, node, object, false);
    }
}

}  // namespace shin::context::structure
