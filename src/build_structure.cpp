#include "structure_syntax_detail.h"
#include <set>

namespace shin::context::structure {
namespace {

std::string_view unquote(std::string_view value) {
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
        return value.substr(1, value.size() - 2);
    return value;
}

std::string module_path(TSNode argument, std::string_view content) {
    if (node_type(argument) == "value_argument") {
        const auto first = child(argument, 0);
        argument = node_type(first) == "identifier" && node_text(first, content) == "path" ? child(argument, 1) : first;
    }
    if (node_type(argument) != "string_literal" && node_type(argument) != "string") return {};
    const auto value = unquote(node_text(argument, content));
    if (value.empty() || value.size() > 160 || value.ends_with(':')) return {};
    std::string_view rest = value.starts_with(':') ? value.substr(1) : value;
    while (!rest.empty()) {
        const auto separator = rest.find(':');
        if (literal(rest.substr(0, separator)).empty()) return {};
        if (separator == std::string_view::npos) break;
        rest.remove_prefix(separator + 1);
    }
    return value.starts_with(':') ? std::string(value) : ":" + std::string(value);
}

std::string_view gradle_call_name(TSNode node, bool kotlin, std::string_view content) {
    const auto type = node_type(node);
    if (kotlin && type == "call_expression") return node_text(child(node, 0), content);
    if (!kotlin && (type == "function_call" || type == "juxt_function_call"))
        return node_text(field(node, "function"), content);
    return {};
}

void inspect_gradle_accessor(const Observations& out, TSNode node, bool kotlin) {
    const std::string_view navigation = kotlin ? "navigation_expression" : "dotted_identifier";
    if (node_type(node) != navigation || node_type(parent(node)) == navigation) return;
    auto value = node_text(node, out.content);
    if (!value.starts_with("libs.")) return;
    const auto owner = parent(node);
    const auto function = kotlin ? child(owner, 0) : field(owner, "function");
    if (ts_node_eq(function, node) && (node_type(owner) == "call_expression" || node_type(owner) == "function_call")) {
        if (!value.ends_with(".get")) return;
        value.remove_suffix(4);
    }
    if (!literal(value, true).empty() && !value.ends_with('.') && value.find("..") == std::string_view::npos)
        out.relation(SyntaxRelationDomain::gradle_catalog, node, value, false);
}

std::string stage_name(std::string_view raw) {
    std::string name(literal(raw));
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return name;
}

bool static_script_path(std::string_view path) {
    if (path.empty() || path.size() > 512 || path.starts_with('/') || path.starts_with('-')) return false;
    return std::all_of(path.begin(), path.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '/' || c == '.' || c == '_' || c == '-';
    });
}

}  // namespace

void inspect_gradle(const Observations& out, TSNode node, std::string_view path) {
    const bool kotlin = out.facts.language == "kotlin";
    const auto call = gradle_call_name(node, kotlin, out.content);
    const auto args = kotlin ? child(node, 1) : field(node, "args");
    const auto name = filename(path);
    const bool settings = name == "settings.gradle" || name == "settings.gradle.kts";
    if (settings && call == "include" && node_type(parent(node)) == "source_file") {
        for (auto arg = child(args, 0); !ts_node_is_null(arg); arg = ts_node_next_named_sibling(arg)) {
            const auto module = module_path(arg, out.content);
            out.relation(SyntaxRelationDomain::gradle_module, arg, module, true);
        }
    } else if (call == "project") {
        const auto arg = child(args, 0);
        const auto host = parent(node);
        const bool block = node_type(host) == "source_file" ||
            (node_type(host) == "call_expression" && ts_node_eq(child(host, 0), node) &&
             node_type(child(host, 1)) == "annotated_lambda");
        out.relation(SyntaxRelationDomain::gradle_module, node, module_path(arg, out.content), false,
                     {}, block ? "source-module" : "source-reference");
    } else if (!kotlin && node_type(node) == "juxt_function_call") {
        // Groovy's grammar splits "implementation project(\":mod\")" into
        // adjacent nodes. An exact juxtaposition still identifies the literal.
        const auto arg = child(args, 0);
        const auto next = ts_node_next_named_sibling(node);
        if (node_type(arg) == "identifier" && node_text(arg, out.content) == "project" &&
            ts_node_named_child_count(args) == 1 && node_type(next) == "parenthesized_expression" &&
            ts_node_end_byte(node) == ts_node_start_byte(next)) {
            out.relation(SyntaxRelationDomain::gradle_module, next, module_path(child(next, 0), out.content), false);
        }
    }
    inspect_gradle_accessor(out, node, kotlin);
}

void inspect_gradle_catalog(const Observations& out, TSNode node) {
    const auto table = parent(node);
    if (node_type(node) != "pair" || node_type(table) != "table") return;
    const auto section = node_text(child(table, 0), out.content);
    if (section != "libraries" && section != "plugins" && section != "versions" && section != "bundles") return;
    const auto key = child(node, 0);
    const auto alias = literal(node_text(key, out.content), true);
    if (alias.empty()) return;
    std::string accessor = "libs.";
    if (section != "libraries") accessor += std::string(section) + ".";
    for (const char c : alias) accessor += c == '-' || c == '_' ? '.' : c;
    if (accessor.ends_with('.') || accessor.find("..") != std::string::npos) return;
    out.declaration(node, key, accessor, "catalog-alias");
    out.relation(SyntaxRelationDomain::gradle_catalog, node, accessor, true);
}

void inspect_dockerfile(const Observations& out, TSNode node) {
    if (node_type(node) != "from_instruction") return;
    const auto alias = field(node, "as");
    out.declaration(node, alias, stage_name(node_text(alias, out.content)), "stage");
}

void inspect_docker_links(const Observations& out, TSNode root) {
    std::set<std::string> previous;
    std::string current;
    for (auto node = child(root, 0); !ts_node_is_null(node); node = ts_node_next_named_sibling(node)) {
        const auto type = node_type(node);
        if (type == "from_instruction") {
            if (!current.empty()) previous.insert(current);
            const auto alias = field(node, "as");
            current = stage_name(node_text(alias, out.content));
            out.relation(SyntaxRelationDomain::docker_stage, node, current, true);
        } else if (type == "copy_instruction") {
            TSNode flag{};
            for (auto part = child(node, 0); node_type(part) == "param"; part = ts_node_next_named_sibling(part)) {
                if (!node_text(part, out.content).starts_with("--from=")) continue;
                if (!ts_node_is_null(flag)) { flag = {}; break; }
                flag = part;
            }
            if (ts_node_is_null(flag)) continue;
            const auto target = stage_name(node_text(flag, out.content).substr(7));
            if (target != current && previous.contains(target))
                out.relation(SyntaxRelationDomain::docker_stage, flag, target, false);
        }
        if (out.exhausted()) return;
    }
}

void inspect_shell(const Observations& out, TSNode node) {
    if (node_type(node) != "function_definition") return;
    const auto name = field(node, "name");
    out.declaration(node, name, node_text(name, out.content), "function");
}

ShellScript observe_shell_script(TSNode root, std::string_view content) {
    TSNode command{};
    for (auto node = child(root, 0); !ts_node_is_null(node); node = ts_node_next_named_sibling(node)) {
        if (node_type(node) == "comment") continue;
        if (!ts_node_is_null(command) || node_type(node) != "command") return {};
        command = node;
    }
    const auto executable = unquote(node_text(field(command, "name"), content));
    const bool interpreter = executable == "sh" || executable == "bash" || executable == "/bin/sh" ||
                             executable == "/bin/bash";
    const auto path = interpreter ? unquote(node_text(field(command, "argument"), content)) : executable;
    if (!static_script_path(path) || (!interpreter &&
        (path.find('/') == std::string_view::npos || (!path.ends_with(".sh") && !path.ends_with(".bash"))))) return {};
    return {path, line_of(command) - 1};
}

}  // namespace shin::context::structure
