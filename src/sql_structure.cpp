#include "structure_syntax_detail.h"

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

}  // namespace

void inspect_sql(const Observations& out, TSNode node) {
    if (node_type(node) != "object_reference") return;
    const auto owner = parent(node);
    const auto type = node_type(owner);
    const bool table = type == "create_table" || type == "create_table_as";
    const bool view = type == "create_view" || type == "create_materialized_view";
    const bool definition = (table || view) && ts_node_eq(immediate_child(owner, "object_reference"), node);
    const bool reference = type == "relation" || type == "insert" ||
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
