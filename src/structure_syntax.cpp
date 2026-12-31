#include "structure_syntax_detail.h"
#include <algorithm>
#include <array>

extern "C" const TSLanguage *tree_sitter_python(void);
extern "C" const TSLanguage *tree_sitter_groovy(void);
extern "C" const TSLanguage *tree_sitter_c_sharp(void);
extern "C" const TSLanguage *tree_sitter_css(void);
extern "C" const TSLanguage *tree_sitter_yaml(void);
extern "C" const TSLanguage *tree_sitter_hcl(void);
extern "C" const TSLanguage *tree_sitter_gotmpl(void);
extern "C" const TSLanguage *tree_sitter_kotlin(void);
extern "C" const TSLanguage *tree_sitter_sql(void);
extern "C" const TSLanguage *tree_sitter_dockerfile(void);
extern "C" const TSLanguage *tree_sitter_bash(void);
extern "C" const TSLanguage *tree_sitter_toml(void);

namespace shin::context {
namespace {

using namespace structure;

bool yaml_pair(TSNode node) {
    const auto type = node_type(node);
    return type == "block_mapping_pair" || type == "flow_pair";
}

TSNode yaml_content(TSNode wrapper) {
    TSNode value{};
    for (auto item = child(wrapper, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
        if (node_type(item) == "comment") continue;
        if (!ts_node_is_null(value)) return {};
        value = item;
    }
    return value;
}

TSNode unwrap_yaml(TSNode node) {
    for (unsigned depth = 0; depth < kPathDepthLimit; ++depth) {
        const auto type = node_type(node);
        if (type != "block_node" && type != "flow_node" && type != "block_sequence_item" && type != "document")
            return node;
        node = yaml_content(node);
    }
    return {};
}

TSNode yaml_entry(TSNode mapping, std::string_view key, std::string_view source) {
    mapping = unwrap_yaml(mapping);
    if (node_type(mapping) != "block_mapping" && node_type(mapping) != "flow_mapping") return {};
    TSNode found{};
    for (auto pair = ts_node_named_child(mapping, 0); !ts_node_is_null(pair); pair = ts_node_next_named_sibling(pair)) {
        if (!yaml_pair(pair) || literal(node_text(field(pair, "key"), source)) != key) continue;
        if (!ts_node_is_null(found)) return {};
        found = pair;
    }
    return found;
}

TSNode yaml_value(TSNode mapping, std::string_view key, std::string_view source) {
    return field(yaml_entry(mapping, key, source), "value");
}

void inspect_retool_workflow_ports(const Observations& out, TSNode root) {
    const auto document = yaml_content(root);
    if (node_type(document) != "document") return;
    const auto id = yaml_value(document, "id", out.content);
    const auto block = yaml_value(document, "blockData", out.content);
    const auto uuid = yaml_value(block, "uuid", out.content);
    const auto resource = yaml_value(document, "resourceName", out.content);
    out.relation(SyntaxRelationDomain::retool_workflow_block, resource,
                 literal(node_text(resource, out.content)), false, {}, "source-resource-binding");
    const auto block_id = literal(node_text(id, out.content));
    const auto own_uuid = literal(node_text(uuid, out.content));
    if (block_id.empty() || own_uuid.empty()) return;
    out.relation(SyntaxRelationDomain::retool_workflow_block, id, own_uuid, true, block_id);
    const auto ports = unwrap_yaml(yaml_value(block, "incomingPorts", out.content));
    if (node_type(ports) != "block_sequence" && node_type(ports) != "flow_sequence") return;
    for (auto item = child(ports, 0); !ts_node_is_null(item) && !out.exhausted();
         item = ts_node_next_named_sibling(item)) {
        const auto predecessor = yaml_value(item, "blockId", out.content);
        const auto target = literal(node_text(predecessor, out.content));
        if (target != own_uuid)
            out.relation(SyntaxRelationDomain::retool_workflow_block, predecessor, target, false);
    }
}

std::string yaml_key_path(TSNode pair, std::string_view source) {
    std::array<std::string_view, kPathDepthLimit> parts{};
    std::size_t count = 0;
    for (unsigned depth = 0; !ts_node_is_null(pair); ++depth, pair = ts_node_parent(pair)) {
        if (depth == kPathDepthLimit) return {};
        if (yaml_pair(pair)) {
            const auto name = literal(node_text(field(pair, "key"), source));
            if (name.empty()) return {};
            parts[count++] = name;
        } else if (node_type(pair) == "block_sequence_item" || node_type(pair) == "flow_sequence") {
            parts[count++] = "[]";
        }
    }
    std::string path;
    while (count) {
        const auto part = parts[--count];
        if (!path.empty() && part != "[]") path += '.';
        path += part;
        if (path.size() > 512) return {};
    }
    return path;
}

bool gitlab_config(std::string_view path) {
    return path == ".gitlab-ci.yml" || path == ".gitlab-ci.yaml" || path.starts_with(".gitlab/");
}

TSNode yaml_document(TSNode node) {
    for (unsigned depth = 0; !ts_node_is_null(node) && depth < kPathDepthLimit; ++depth, node = parent(node)) {
        if (node_type(node) == "document") return node;
    }
    return {};
}

std::string_view unquote_yaml(std::string_view value) {
    if (value.size() >= 2 && (value.front() == '\'' || value.front() == '"') && value.back() == value.front())
        return value.substr(1, value.size() - 2);
    return value;
}

TSNode workflow_default(TSNode owner, std::string_view key, std::string_view source) {
    return yaml_value(yaml_value(yaml_value(owner, "defaults", source), "run", source), key, source);
}

void yaml_script(const Observations& out, TSNode node, std::string_view key, std::string_view path) {
    TSNode working_directory{};
    if (path.starts_with(".github/workflows/") && key.starts_with("jobs.") && key.ends_with(".steps[].run")) {
        const auto job = key.substr(5, key.size() - 5 - std::string_view(".steps[].run").size());
        if (literal(job).empty()) return;
        const auto document = yaml_document(node);
        const auto job_map = yaml_value(yaml_value(document, "jobs", out.content), job, out.content);
        const auto value = [&](std::string_view option) {
            const auto step = yaml_value(parent(node), option, out.content);
            if (!ts_node_is_null(step)) return step;
            const auto job_value = workflow_default(job_map, option, out.content);
            return ts_node_is_null(job_value) ? workflow_default(document, option, out.content) : job_value;
        };
        const auto shell_node = value("shell");
        const auto shell = literal(node_text(shell_node, out.content));
        if (!ts_node_is_null(shell_node) && shell != "bash" && shell != "sh") return;
        working_directory = value("working-directory");
    } else if (gitlab_config(path) && key.ends_with(".script")) {
        const auto job = key.substr(0, key.size() - 7);
        if (literal(job).empty()) return;
        const auto document = yaml_document(node);
        if (!ts_node_is_null(yaml_value(parent(node), "extends", out.content)) ||
            !ts_node_is_null(yaml_value(parent(node), "before_script", out.content)) ||
            !ts_node_is_null(yaml_value(document, "before_script", out.content)) ||
            !ts_node_is_null(yaml_value(yaml_value(document, "default", out.content), "before_script", out.content))) return;
    } else if (!path.starts_with(".buildkite/") || (key != "steps[].command" && key != "steps[].commands")) {
        return;
    }

    const auto directory = unquote_yaml(node_text(working_directory, out.content));
    if (!ts_node_is_null(working_directory) && (directory.empty() || directory.starts_with('/') ||
        directory.find_first_of("$\\:\r\n{}`~") != std::string_view::npos)) return;
    auto scalar = unwrap_yaml(field(node, "value"));
    if (node_type(scalar) == "block_sequence" || node_type(scalar) == "flow_sequence") {
        if (ts_node_named_child_count(scalar) != 1) return;
        scalar = unwrap_yaml(child(scalar, 0));
    }
    auto command = node_text(scalar, out.content);
    int source_offset = 0;
    if (command.starts_with('|')) {
        const auto line_break = command.find('\n');
        if (line_break == std::string_view::npos) return;
        command.remove_prefix(line_break + 1);
        source_offset = 1;
    } else if (command.starts_with('>') || command.find_first_of("\r\n") != std::string_view::npos) {
        return;
    } else {
        command = unquote_yaml(command);
    }
    const auto script = parse_shell_script(command);
    out.relation(SyntaxRelationDomain::workflow_script, scalar, script.path, false, directory, "source-reference",
                 source_offset + script.line_offset);
}

void yaml_workflow(const Observations& out, TSNode node, std::string_view key_path, std::string_view path) {
    const bool github = path.starts_with(".github/workflows/");
    if (!github && !gitlab_config(path)) return;
    const auto local = github && key_path.starts_with("jobs.") ? key_path.substr(5) : key_path;
    if (github && local.size() == key_path.size()) return;
    if (local.find('.') == std::string_view::npos && !local.empty()) {
        const auto value = field(node, "value");
        if (github || !ts_node_is_null(yaml_entry(value, "script", out.content)) ||
            !ts_node_is_null(yaml_entry(value, "trigger", out.content))) {
            const auto name = literal(local);
            out.relation(SyntaxRelationDomain::workflow, node, name, true);
        }
        return;
    }
    if (!local.ends_with(".needs") || literal(local.substr(0, local.size() - 6)).empty()) return;
    const auto needs = unwrap_yaml(field(node, "value"));
    if (node_type(needs) == "flow_sequence" || node_type(needs) == "block_sequence") {
        for (auto item = ts_node_named_child(needs, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
            auto target = literal(node_text(unwrap_yaml(item), out.content));
            if (!github && target.empty() && ts_node_is_null(yaml_entry(item, "project", out.content)) &&
                ts_node_is_null(yaml_entry(item, "pipeline", out.content))) {
                target = literal(node_text(yaml_value(item, "job", out.content), out.content));
            }
            out.relation(SyntaxRelationDomain::workflow, item, target, false);
        }
    } else if (github) {
        out.relation(SyntaxRelationDomain::workflow, needs, literal(node_text(needs, out.content)), false);
    }
}

void yaml_kubernetes(const Observations& out, TSNode node, std::string_view key_path) {
    const bool declaration = key_path == "metadata.name";
    if (!declaration && !key_path.ends_with(".configMapRef.name") && !key_path.ends_with(".configMapKeyRef.name") &&
        !key_path.ends_with(".configMap.name")) return;
    const auto document = yaml_document(node);
    if (ts_node_is_null(yaml_entry(document, "apiVersion", out.content))) return;
    const auto kind = literal(node_text(yaml_value(document, "kind", out.content), out.content));
    if (kind.empty() || (declaration && kind != "ConfigMap")) return;
    const auto metadata = yaml_value(document, "metadata", out.content);
    const auto name = literal(node_text(field(node, "value"), out.content), true);
    const auto namespace_node = yaml_value(metadata, "namespace", out.content);
    const auto namespace_name = literal(node_text(namespace_node, out.content));
    if (name.empty() || (!ts_node_is_null(namespace_node) && namespace_name.empty())) return;
    const auto symbol = namespace_name.empty() ? std::string(name) : std::string(namespace_name) + "/" + std::string(name);
    out.relation(SyntaxRelationDomain::kubernetes_config, node, symbol, declaration);
}

void inspect_yaml(const Observations& out, TSNode node, std::string_view path, bool contracts) {
    if (!yaml_pair(node)) return;
    if (unquote_yaml(node_text(field(node, "key"), out.content)) == "paths" &&
        !ts_node_is_null(yaml_entry(yaml_document(node), "openapi", out.content)) &&
        ts_node_eq(yaml_entry(yaml_document(node), "paths", out.content), node)) {
        for (auto item = child(unwrap_yaml(field(node, "value")), 0); !ts_node_is_null(item) && !out.exhausted();
             item = ts_node_next_named_sibling(item)) {
            const auto resource = unquote_yaml(node_text(field(item, "key"), out.content));
            const auto operations = unwrap_yaml(field(item, "value"));
            for (auto verb = child(operations, 0); !ts_node_is_null(verb) && !out.exhausted();
                 verb = ts_node_next_named_sibling(verb)) {
                const auto key_node = field(verb, "key");
                const auto method = unquote_yaml(node_text(key_node, out.content));
                if (method != "get" && method != "post" && method != "put" && method != "patch" && method != "delete" &&
                    !(contracts && (method == "head" || method == "options"))) continue;
                std::string upper(method);
                for (auto& c : upper) c = static_cast<char>(c - 'a' + 'A');
                route(out, key_node, upper, resource, "http-operation");
            }
        }
    }
    // The visitor still checks every node for syntax errors and enforces
    // the same limits. Schema properties do not consume contract slots.
    // Retool resource bindings come from the checked document root.
    if (contracts) return;
    const auto key = yaml_key_path(node, out.content);
    if (key.empty()) return;
    out.declaration(node, field(node, "key"), key, "key");
    yaml_workflow(out, node, key, path);
    yaml_kubernetes(out, node, key);
    yaml_script(out, node, key, path);
}

void inspect_hcl(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    if (type == "variable_expr") {
        const auto head = node_text(ts_node_named_child(node, 0), out.content);
        const auto attribute = ts_node_next_named_sibling(node);
        if (literal(head).empty() || node_type(attribute) != "get_attr") return;
        // Loop-local names may shadow a Terraform address. Leave their context
        // searchable without publishing an ambiguous binding.
        auto scope = ts_node_parent(node);
        for (unsigned depth = 0; node_type(scope) != "config_file"; ++depth, scope = parent(scope)) {
            const auto scope_type = node_type(scope);
            if (depth == kPathDepthLimit || scope_type.empty() || scope_type == "for_expr" ||
                scope_type == "template_for") return;
        }
        const auto key = literal(node_text(ts_node_named_child(attribute, 0), out.content));
        if (key.empty()) return;
        auto target = std::string(head) + "." + std::string(key);
        if (head == "data") {
            const auto second = ts_node_next_named_sibling(attribute);
            const auto name = literal(node_text(child(second, 0), out.content));
            if (node_type(second) != "get_attr" || name.empty()) return;
            target += "." + std::string(name);
        }
        out.relation(SyntaxRelationDomain::terraform, node, target, false);
        return;
    }
    const auto identifier = ts_node_named_child(node, 0);
    if (type == "attribute") {
        const auto key = literal(node_text(identifier, out.content));
        if (key.empty()) return;
        const auto block = parent(parent(node));
        if (node_type(block) == "block" && node_type(parent(parent(block))) == "config_file" &&
            node_text(ts_node_named_child(block, 0), out.content) == "locals") {
            const auto name = "local." + std::string(key);
            out.declaration(node, identifier, name, "local");
            out.relation(SyntaxRelationDomain::terraform, node, name, true);
        } else if (node_type(block) == "config_file") {
            out.declaration(node, identifier, key, "attribute");
        }
        return;
    }
    if (type != "block" || node_type(parent(parent(node))) != "config_file") return;
    const auto tag = node_text(identifier, out.content);
    const auto label = ts_node_named_child(node, 1);
    if (node_type(label) != "string_lit") return;
    const auto name = literal(node_text(label, out.content));
    if (name.empty()) return;
    std::string target;
    if (tag == "variable") target = "var." + std::string(name);
    else if (tag == "module" || tag == "output") target = std::string(tag) + "." + std::string(name);
    else if (tag == "resource" || tag == "data") {
        const auto second_label = ts_node_named_child(node, 2);
        const auto second = literal(node_text(second_label, out.content));
        if (node_type(second_label) != "string_lit" || second.empty()) return;
        target = tag == "data" ? "data." : "";
        target += std::string(name) + "." + std::string(second);
    } else return;
    out.declaration(node, label, target, "block");
    out.relation(SyntaxRelationDomain::terraform, node, target, true);
}

bool helm_value_context(TSNode node) {
    for (unsigned depth = 0; !ts_node_is_null(node) && depth < kPathDepthLimit; ++depth, node = ts_node_parent(node)) {
        const auto type = node_type(node);
        if (type == "with_action" || type == "range_action" || type == "define_action" || type == "block_action")
            return false;
        if (type == "template") return true;
    }
    return false;
}

void inspect_template(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    if (type == "selector_expression" && node_type(ts_node_parent(node)) != "selector_expression") {
        const auto expression = node_text(node, out.content);
        if (!expression.starts_with(".Values.") || !helm_value_context(node)) return;
        const auto name = literal(expression.substr(8), true);
        if (name.empty() || name.front() == '.' || name.back() == '.' || name.find("..") != std::string_view::npos) return;
        out.declaration(node, node, name, "value-use");
        out.relation(SyntaxRelationDomain::helm_value, node, name, false);
    } else if (type == "define_action" || type == "template_action" ||
               (type == "function_call" && node_text(field(node, "function"), out.content) == "include")) {
        const auto name_node = type == "function_call" ? child(field(node, "arguments"), 0) : field(node, "name");
        if (node_type(name_node) != "interpreted_string_literal" && node_type(name_node) != "raw_string_literal") return;
        const auto name = literal(node_text(name_node, out.content), true);
        if (type == "define_action") out.declaration(node, name_node, name, "template");
        out.relation(SyntaxRelationDomain::helm_template, node, name, type == "define_action");
    }
}

void inspect_groovy(const Observations& out, TSNode node, std::string_view path) {
    const auto type = node_type(node);
    if (type == "class_definition" || type == "interface_definition" || type == "enum_definition" ||
        type == "trait_definition" || type == "function_definition" || type == "groovy_import") {
        const auto label = type == "function_definition" ? "function" : type == "groovy_import" ? "import" : "name";
        const auto name = field(node, label);
        const auto kind = type == "groovy_import" ? "import" : type.substr(0, type.find('_'));
        out.declaration(node, name, node_text(name, out.content), kind);
    } else if (filename(path) == "Jenkinsfile" && (type == "function_call" || type == "juxt_function_call") &&
               node_text(field(node, "function"), out.content) == "stage") {
        const auto arg = child(field(node, "args"), 0);
        if (node_type(arg) != "string" || ts_node_named_child_count(arg) != 1) return;
        const auto name = ts_node_named_child(arg, 0);
        if (node_type(name) == "string_content")
            out.declaration(node, name, node_text(name, out.content), "jenkins-stage");
    }
}

// Build rules are executable C#. Only accept standalone literal additions
// in the matching ModuleRules constructor. Never evaluate a target or a
// conditional branch, or interpret a string/comment as a build instruction.
void unreal_dependency(const Observations& out, TSNode statement) {
    if (node_type(statement) != "expression_statement") return;
    const auto call = child(statement, 0);
    if (node_type(call) != "invocation_expression") return;
    const auto method = field(call, "function");
    if (node_type(method) != "member_access_expression") return;
    const auto object = node_text(field(method, "expression"), out.content);
    if (object != "PrivateDependencyModuleNames" && object != "PublicDependencyModuleNames") return;
    const auto operation = node_text(field(method, "name"), out.content);
    const auto args = field(call, "arguments");
    if (list_arity(args) != 1) return;
    const auto value = list_item(list_item(args, 0), 0);
    const auto add = [&](TSNode item) {
        if (node_type(item) != "string_literal") return;
        const auto name = literal(node_text(item, out.content));
        if (!name.empty()) out.relation(SyntaxRelationDomain::unreal_module, item, name, false);
    };
    if (operation == "Add") add(value);
    else if (operation == "AddRange" && (node_type(value) == "array_creation_expression" ||
             node_type(value) == "implicit_array_creation_expression")) {
        for (auto list = child(value, 0); !ts_node_is_null(list); list = ts_node_next_named_sibling(list)) {
            if (node_type(list) != "initializer_expression") continue;
            for (auto item = child(list, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item))
                add(item);
        }
    }
}

void unreal_module(const Observations& out, TSNode root, std::string_view file) {
    const auto name = file.substr(0, file.size() - std::string_view(".Build.cs").size());
    if (literal(name).empty()) return;
    for (auto cls = child(root, 0); !ts_node_is_null(cls); cls = ts_node_next_named_sibling(cls)) {
        if (node_type(cls) != "class_declaration" || node_text(field(cls, "name"), out.content) != name) continue;
        bool module = false;
        for (auto base = child(cls, 0); !ts_node_is_null(base); base = ts_node_next_named_sibling(base))
            if (node_type(base) == "base_list" && node_text(list_item(base, 0), out.content) == "ModuleRules")
                module = true;
        if (!module) return;
        TSNode constructor{};
        for (auto member = child(field(cls, "body"), 0); !ts_node_is_null(member); member = ts_node_next_named_sibling(member)) {
            if (node_type(member) != "constructor_declaration") continue;
            if (!ts_node_is_null(constructor) || node_text(field(member, "name"), out.content) != name) return;
            constructor = member;
        }
        const auto body = field(constructor, "body");
        if (node_type(body) != "block") return;
        out.relation(SyntaxRelationDomain::unreal_module, field(cls, "name"), name, true);
        for (auto stmt = child(body, 0); !ts_node_is_null(stmt); stmt = ts_node_next_named_sibling(stmt))
            unreal_dependency(out, stmt);
        return;
    }
}

void inspect_csharp(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    if (type == "class_declaration" || type == "struct_declaration" || type == "interface_declaration" ||
        type == "record_declaration" || type == "enum_declaration" || type == "method_declaration" ||
        type == "constructor_declaration" || type == "property_declaration" || type == "namespace_declaration" ||
        type == "file_scoped_namespace_declaration") {
        const auto name = field(node, "name");
        const auto kind = type == "file_scoped_namespace_declaration" ? "namespace" : type.substr(0, type.find('_'));
        const auto observed = out.facts.declarations.size();
        out.declaration(node, name, node_text(name, out.content), kind);
        if (kind == "method" && out.facts.declarations.size() > observed) {
            const auto owner = field(parent(parent(node)), "name");
            if (!ts_node_is_null(owner)) {
                auto& declaration = out.facts.declarations.back();
                declaration.qualified_name = std::string(node_text(owner, out.content)) + "." + declaration.name;
            }
        }
    }
}

void inspect_css(const Observations& out, TSNode node) {
    const auto type = node_type(node);
    const auto first = ts_node_named_child(node, 0);
    if (type == "rule_set" && node_type(first) == "selectors") {
        out.declaration(node, first, node_text(first, out.content), "selector");
    } else if (type == "media_statement" && node_type(first) != "block") {
        out.declaration(node, first, node_text(first, out.content), "media");
    } else if (type == "declaration") {
        const auto name = node_text(first, out.content);
        if (node_type(first) == "property_name" && name.starts_with("--"))
            out.declaration(node, first, name, "custom-property");
    } else if (type == "call_expression" && node_text(first, out.content) == "var") {
        const auto input = child(child(node, 1), 0);
        const auto name = node_text(input, out.content);
        if (name.starts_with("--")) out.declaration(node, input, name, "custom-property-use");
    }
}

}  // namespace

std::string_view structure_language(std::string_view path, std::string_view content) noexcept {
    const auto name = filename(path);
    if (name.ends_with(".py") || name.ends_with(".pyi")) return "python";
    if (name.ends_with(".kt") || name.ends_with(".kts")) return "kotlin";
    if (name == "Jenkinsfile" || name.ends_with(".groovy") || name.ends_with(".gradle")) return "groovy";
    if (name.ends_with(".sql")) return "sql";
    if (name == "Dockerfile" || name == "Containerfile" || name.starts_with("Dockerfile.") ||
        name.starts_with("Containerfile.") || name.ends_with(".Dockerfile")) return "dockerfile";
    if (name.ends_with(".sh") || name.ends_with(".bash")) return "shell";
    if (path == "gradle/libs.versions.toml" || path.ends_with("/gradle/libs.versions.toml")) return "toml";
    if (name.ends_with(".cs")) return "csharp";
    if (name.ends_with(".css")) return "css";
    if (name.ends_with(".tf") || name.ends_with(".tfvars") || name.ends_with(".hcl")) return "hcl";
    const bool yaml = name.ends_with(".yml") || name.ends_with(".yaml") || name == "Chart.lock" || name == ".yamllint" ||
        (name.ends_with(".json") && content.find("\"openapi\"") != content.npos && content.find("\"paths\"") != content.npos);
    if (name.ends_with(".gotmpl") || ((yaml || name.ends_with(".tpl")) &&
        (path.starts_with("templates/") || path.find("/templates/") != std::string_view::npos) &&
        content.find("{{") != std::string_view::npos)) return "gotmpl";
    return yaml ? "yaml" : std::string_view{};
}

const TSLanguage* structure_grammar(std::string_view language) noexcept {
    if (language == "python") return tree_sitter_python();
    if (language == "groovy") return tree_sitter_groovy();
    if (language == "csharp") return tree_sitter_c_sharp();
    if (language == "css") return tree_sitter_css();
    if (language == "yaml") return tree_sitter_yaml();
    if (language == "hcl") return tree_sitter_hcl();
    if (language == "gotmpl") return tree_sitter_gotmpl();
    if (language == "kotlin") return tree_sitter_kotlin();
    if (language == "sql") return tree_sitter_sql();
    if (language == "dockerfile") return tree_sitter_dockerfile();
    if (language == "shell") return tree_sitter_bash();
    if (language == "toml") return tree_sitter_toml();
    return nullptr;
}

void inspect_structure_node(SyntaxFacts& facts, TSNode node, std::string_view content, std::string_view path,
                            bool contracts) {
    const Observations out{facts, content};
    if (out.exhausted()) return;
    if (facts.language == "yaml") inspect_yaml(out, node, path, contracts);
    else if (facts.language == "hcl") inspect_hcl(out, node);
    else if (facts.language == "gotmpl") inspect_template(out, node);
    else if (facts.language == "python") inspect_python(out, node);
    else if (facts.language == "groovy" || facts.language == "kotlin") {
        if (facts.language == "groovy") inspect_groovy(out, node, path);
        else inspect_kotlin(out, node);
        if (path.ends_with(".gradle") || path.ends_with(".gradle.kts")) inspect_gradle(out, node, path);
    }
    else if (facts.language == "csharp") inspect_csharp(out, node);
    else if (facts.language == "css") inspect_css(out, node);
    else if (facts.language == "sql") inspect_sql(out, node, contracts);
    else if (facts.language == "dockerfile") inspect_dockerfile(out, node);
    else if (facts.language == "shell") inspect_shell(out, node);
    else if (facts.language == "toml") inspect_gradle_catalog(out, node);
}

void inspect_structure_links(SyntaxFacts& facts, TSNode root, std::string_view content, std::string_view path) {
    const Observations out{facts, content};
    if (facts.language == "python") inspect_python_links(out, root);
    else if (facts.language == "csharp" && path.ends_with(".Build.cs"))
        unreal_module(out, root, filename(path));
    else if (facts.language == "dockerfile") inspect_docker_links(out, root);
    else if (facts.language == "yaml" && retool_workflow_yaml(path)) inspect_retool_workflow_ports(out, root);
}

}  // namespace shin::context
