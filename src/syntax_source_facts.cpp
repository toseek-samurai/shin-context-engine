#include "context_internal.h"
#include "source_relations.h"
#include "source_syntax.h"

namespace shin::context {
namespace {

bool primary_ts_declaration(const FactRow& row) {
    static const std::set<std::string> kinds = {
        "ts-class", "ts-interface", "ts-enum", "ts-type", "ts-function", "ts-arrow-function"
    };
    return kinds.contains(row.record_type);
}

bool primary_cpp_declaration(const FactRow& row) {
    return row.record_type == "cpp-function" || row.record_type == "cpp-class" ||
        row.record_type == "cpp-struct" || row.record_type == "cpp-enum" || row.record_type == "cpp-namespace" ||
        row.record_type == "c-function" || row.record_type == "c-struct" || row.record_type == "c-enum";
}

std::vector<std::string> import_candidates(const std::string& path, const std::string& target) {
    const fs::path base = (fs::path(path).parent_path() / target).lexically_normal();
    std::vector<std::string> result;
    const std::string extension = base.extension().generic_string();
    if (extension.empty()) {
        for (const char* suffix : {".ts", ".tsx", ".js", ".jsx", ".mts", ".cts", ".mjs", ".cjs"}) {
            result.push_back(base.generic_string() + suffix);
            result.push_back((base / (std::string("index") + suffix)).generic_string());
        }
    } else {
        result.push_back(base.generic_string());
        // NodeNext source may import the emitted .js name. Ambiguity is not resolved by preference.
        fs::path source = base;
        if (extension == ".js") {
            result.push_back(source.replace_extension(".ts").generic_string());
            result.push_back(source.replace_extension(".tsx").generic_string());
        } else if (extension == ".mjs" || extension == ".cjs") {
            result.push_back(source.replace_extension(extension == ".mjs" ? ".mts" : ".cts").generic_string());
        }
    }
    return result;
}

void set_syntax_range(FactRow& row, const SyntaxDeclaration& declaration) {
    row.start_line = declaration.start_line;
    row.end_line = declaration.end_line;
    row.range_origin = "syntax";
}

std::optional<std::string> configuration_root(const std::string& path, const SourceMembership& selected_paths,
                                              std::initializer_list<std::string_view> names) {
    for (auto directory = fs::path(path).parent_path();;) {
        for (const auto name : names) {
            if (selected_paths.contains((directory / name).generic_string()))
                return directory.generic_string();
        }
        if (directory.empty()) return std::nullopt;
        directory = directory.parent_path();
    }
}

std::string relative_python_module(const fs::path& file, std::string_view module,
                                  const SourceMembership& selected_paths) {
    auto directory = file.parent_path();
    const auto separator = module.find_first_not_of('.');
    const auto levels = separator == std::string_view::npos ? module.size() : separator;
    if (levels == 0) return {};
    for (std::size_t level = 1; level < levels; ++level) {
        if (directory.empty()) return {};
        directory = directory.parent_path();
    }
    module.remove_prefix(levels);
    if (module.empty()) return (directory / "__init__.py").generic_string();
    std::string components(module);
    std::replace(components.begin(), components.end(), '.', '/');
    const auto base = directory / components;
    const auto plain = base.generic_string() + ".py";
    const auto package = (base / "__init__.py").generic_string();
    const bool has_plain = selected_paths.contains(plain);
    const bool has_package = selected_paths.contains(package);
    if (has_plain == has_package) return {};
    return has_plain ? plain : package;
}

void apply_structure_relations(const SyntaxFacts& syntax, const std::string& path,
                               const SourceMembership& selected_paths, SourceRelationInputs& relations) {
    const auto file = fs::path(path);
    const auto directory = file.parent_path().generic_string();
    const bool chart_values = syntax.language == "yaml" && file.filename() == "values.yaml";
    const auto chart = (syntax.language == "gotmpl" || chart_values) ?
        configuration_root(path, selected_paths, {"Chart.yaml"}) : std::nullopt;
    const bool chart_template = chart && path.starts_with(chart->empty() ? "templates/" : *chart + "/templates/");
    const bool gradle_script = path.ends_with(".gradle") || path.ends_with(".gradle.kts");
    const auto gradle_root = gradle_script ? configuration_root(path, selected_paths,
        {"settings.gradle", "settings.gradle.kts"}) : std::nullopt;
    if (chart_values && chart && *chart == directory) {
        for (const auto& key : syntax.declarations) {
            if (key.kind == "key" && key.name.find("[]") == std::string::npos) {
                relations.bindings.push_back({"helm-value:" + *chart, key.name, path, "", key.line,
                                              key.end_line, "syntax-declaration"});
            }
        }
    }
    for (const auto& entry : syntax.relations) {
        if (entry.domain != SyntaxRelationDomain::native_header ||
            entry.name.find_first_of(":\\\r\n") != std::string::npos || entry.name.starts_with('/')) continue;
        std::set<std::string> choices;
        auto consider = [&](const fs::path& full) {
            auto candidate = full.lexically_normal().generic_string();
            if (candidate != path && !candidate.starts_with("../") && selected_paths.contains(candidate))
                choices.insert(std::move(candidate));
        };
        consider(file.parent_path() / entry.name);
        for (auto base = file.parent_path();;) {
            consider(base / "include" / entry.name);
            if (base.empty()) break;
            base = base.parent_path();
        }
        if (choices.size() > 1) continue;
        relations.native.push_back({NativeDirective::header, entry.name,
                                    choices.empty() ? std::string{} : *choices.begin(), entry.line});
    }
    // The per-file cache stores binding slots, independent of the syntax
    // pass's interleaving of declarations, implements clauses and calls.
    std::vector<int> slots;
    if (!syntax.java_calls.empty()) slots.resize(syntax.relations.size() + 1);
    for (std::size_t i = 0; i < syntax.relations.size(); ++i) {
        const auto& entry = syntax.relations[i];
        std::string scope;
        switch (entry.domain) {
            case SyntaxRelationDomain::retool_workflow_block: continue;
            case SyntaxRelationDomain::trigger_argument:
                if (relations.retool_scope.empty()) continue;
                scope = relations.retool_scope;
                break;
            case SyntaxRelationDomain::native_header: continue;
            case SyntaxRelationDomain::native_function:
                if (syntax.complete)
                    relations.native.push_back({entry.definition ? NativeDirective::declaration : NativeDirective::call,
                                                entry.name, {}, entry.line, entry.end_line});
                continue;
            case SyntaxRelationDomain::unreal_module:
                if (syntax.complete)
                    relations.native.push_back({entry.definition ? NativeDirective::module : NativeDirective::dependency,
                                                entry.name, {}, entry.line});
                continue;
            case SyntaxRelationDomain::typed_member:
                scope = entry.qualifier;
                break;
            case SyntaxRelationDomain::workflow:
                scope = "workflow:" + path;
                break;
            case SyntaxRelationDomain::kubernetes_config:
                // Without an explicit namespace, scope names to adjacent manifests.
                scope = entry.name.find('/') == std::string::npos ? "kube-local:" + directory : "kube-namespaced";
                break;
            case SyntaxRelationDomain::helm_template:
            case SyntaxRelationDomain::helm_value:
                if (!chart_template) continue;
                scope = (entry.domain == SyntaxRelationDomain::helm_template ? "helm-template:" : "helm-value:") + *chart;
                break;
            case SyntaxRelationDomain::terraform:
                scope = file.extension() == ".tf" ? "terraform:" + directory : "hcl:" + path;
                break;
            case SyntaxRelationDomain::python_symbol: {
                const auto target = entry.definition ? path : relative_python_module(file, entry.qualifier, selected_paths);
                if (target.empty()) continue;
                scope = std::string(kPythonSymbolScope) + target;
                break;
            }
            case SyntaxRelationDomain::script_method:
                scope = script_method_scope(path, entry.qualifier, entry.kind == "static-method");
                break;
            case SyntaxRelationDomain::script_export: {
                if (entry.definition) {
                    const bool local = entry.qualifier.empty();
                    relations.bindings.push_back({std::string(local ? kScriptLocalScope : kScriptExportScope) + path,
                        local ? entry.name : entry.qualifier, path, "", entry.line, entry.end_line,
                        "syntax-declaration", entry.name, entry.kind == "function-value"});
                    continue;
                }
                continue;
            }
            case SyntaxRelationDomain::gradle_module:
                if (!gradle_root) continue;
                scope = "gradle-module:" + *gradle_root;
                break;
            case SyntaxRelationDomain::gradle_catalog:
                scope = "gradle-catalog:" + (entry.definition
                    ? file.parent_path().parent_path().generic_string() : gradle_root.value_or(""));
                break;
            case SyntaxRelationDomain::sql_object:
                scope = "sql-object";
                break;
            case SyntaxRelationDomain::workflow_script: {
                const auto script = (fs::path(entry.qualifier) / entry.name).lexically_normal().generic_string();
                relations.direct.push_back({path, entry.kind, entry.name, entry.name, "", script, entry.line});
                continue;
            }
            case SyntaxRelationDomain::docker_stage:
                scope = "docker-stage:" + path;
                break;
        }
        if (entry.definition) {
            relations.bindings.push_back({std::move(scope), entry.name, path, "", entry.line,
                                          entry.end_line, "syntax-declaration"});
            relations.bindings.back().member_arity = entry.member_arity;
            relations.bindings.back().csharp_type_flags = entry.csharp_type_flags;
            if (!slots.empty()) slots[i + 1] = static_cast<int>(relations.bindings.size());
        } else {
            relations.references.push_back({std::move(scope), path, entry.name, entry.line, entry.kind});
            relations.references.back().member_arity = entry.member_arity;
            if (entry.caller) {
                const auto& owner = syntax.relations.at(entry.caller - 1);
                relations.references.back().source_symbol = owner.name;
                relations.references.back().source_start_line = owner.line;
            }
        }
    }
    for (const auto& site : syntax.java_calls)
        relations.java_calls.push_back({slots.at(site.target), slots.at(site.caller), site.line, site.deferred});
}

}  // namespace

void apply_syntax_source_facts(const Profile& profile, const std::string& path,
                               const SyntaxFacts& syntax, const std::vector<std::string>& lines,
                               std::string& language, std::vector<FactRow>& rows,
                               SourceRelationInputs& relations,
                               const SourceMembership& selected_paths) {
    if (!syntax.supported) return;
    const bool cpp_family = language == "c" || language == "cpp" || language == "objc" || language == "objcpp";
    const bool lexical_only = !syntax.complete && syntax.error_nodes == 0 && syntax.declarations.empty();
    if (!lexical_only) {
        std::erase_if(rows, [&](const FactRow& row) { return row.path == path &&
            (primary_ts_declaration(row) || (cpp_family && primary_cpp_declaration(row))); });
    }
    if (!syntax.language.empty()) language = syntax.language;
    const std::string source = "source-fact:" + language;
    // Retain export/test retrieval metadata, but never infer its body by looking for the next brace.
    for (FactRow& row : rows) {
        if (row.path != path || (row.source != source &&
            !(cpp_family && row.source == "source-fact:cpp"))) continue;
        row.range_origin = "lexical";
        for (const SyntaxDeclaration& declaration : syntax.declarations) {
            if (cpp_family) break;
            if (row.symbol_name == declaration.name && row.line >= declaration.start_line &&
                row.line <= declaration.line) {
                set_syntax_range(row, declaration);
                break;
            }
        }
    }
    // Minified sources can put hundreds of declarations on one long line.
    // Keep only the last bounded preview for this file.
    std::optional<std::pair<int, int>> preview_range;
    std::string preview;
    for (const SyntaxDeclaration& declaration : syntax.declarations) {
        if (language == "yaml" && declaration.kind != "http-operation") continue;
        const bool has_enriched_fact = (language == "csharp" || language == "kotlin" || declaration.kind == "arrow-function") &&
            std::any_of(rows.begin(), rows.end(), [&](const FactRow& row) {
                return row.path == path && row.source == source &&
                    row.symbol_name == declaration.name && row.range_origin == "syntax" &&
                    row.start_line == declaration.start_line &&
                    (row.record_type == "ts-hook" || row.record_type == "ts-component" ||
                     (language == "csharp" && row.record_type == "csharp-" + declaration.kind) ||
                     (language == "kotlin" && row.record_type == "kotlin-" + declaration.kind));
            });
        if (!has_enriched_fact) {
            const auto range = std::pair{declaration.start_line, declaration.line};
            if (!cpp_family && preview_range != range) {
                preview = preview_from_line_range(lines, static_cast<std::size_t>(declaration.start_line - 1),
                                                  static_cast<std::size_t>(declaration.line), 420);
                preview_range = range;
            }
            add_source_fact_row(rows, profile, path, declaration.line, language, declaration.kind,
                                declaration.name, cpp_family ? declaration.header : preview);
            set_syntax_range(rows.back(), declaration);
            if (cpp_family || profile.automatic_project_files)
                rows.back().id += "-b" + std::to_string(declaration.byte_offset);
            if (cpp_family) {
                const auto& qualified = declaration.qualified_name;
                if (!qualified.empty() && qualified.size() <= 128 &&
                    std::all_of(qualified.begin(), qualified.end(), [objc = language != "cpp"](unsigned char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == ':' ||
                            (objc && (c == '+' || c == '-' || c == '(' || c == ')'));
                    }))
                    rows.back().identifier_terms.push_back(declaration.qualified_name);
            }
        }
        if (language == "java" && declaration.top_level) {
            const std::string qualified = syntax.package_name.empty() ? declaration.name
                : syntax.package_name + "." + declaration.name;
            relations.bindings.push_back({"java-qualified-type", qualified, path, "", declaration.start_line,
                                          declaration.end_line, "syntax-declaration"});
        }
    }
    if (language == "csharp") relations.namespaces.push_back(syntax.package_name);
    if (language == "java" && !syntax.package_name.empty()) {
        add_source_fact_row(rows, profile, path, syntax.package_line, language, "package",
                            syntax.package_name, "package " + syntax.package_name);
        rows.back().range_origin = "syntax-header";
    }
    relations.script = syntax.script;
    relations.script.insert(relations.script.end(), syntax.method_calls.begin(), syntax.method_calls.end());
    for (const SyntaxImport& import : syntax.imports) {
        if (language == "ts") {
            relations.script.push_back({import.target, {}, {}, "source-import", import.line});
        } else if (language == "csharp") {
            relations.namespaces.push_back(import.target);
        } else if (import.relative) {
            relations.imports.push_back({path, import.target, import_candidates(path, import.target), import.line});
        } else if (language == "java") {
            relations.references.push_back({"java-qualified-type", path, import.target, import.line, "source-import"});
        }
    }
    apply_structure_relations(syntax, path, selected_paths, relations);
    if (!syntax.complete) {
        add_source_fact_row(rows, profile, path, 1, language, "syntax-incomplete", "incomplete-syntax",
                            "Partial syntax observation: malformed source or bounded parser limit; ranges cover only observed valid declarations.");
        rows.back().range_origin = "syntax-header";
    }
}

}  // namespace shin::context
