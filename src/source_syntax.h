#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {

struct SyntaxDeclaration {
    std::string name;
    std::string kind;
    bool top_level = false;
    int line = 1;
    int start_line = 1;
    int end_line = 1;
    std::size_t byte_offset = 0;
    std::string header{};
    std::string qualified_name{};
};

struct SyntaxImport {
    std::string target;
    bool relative = false;
    int line = 1;
};

// Import spelling and exported name are file-local facts. The target
// depends on other files and must be bound again on every generation.
struct ScriptUse {
    // selector carries the public alias on a forward, the declaring
    // name on an extends/factory fact, or the member on a call/write.
    // A direct call may share its slot with a same-line chained member.
    // An assigned call uses member.function (two plain identifiers).
    std::string module, name, selector, kind;
    int line;
    std::string source_symbol{};
    int source_start_line = 0;
};

enum class SyntaxRelationDomain {
    workflow, kubernetes_config, helm_template, helm_value, terraform,
    python_symbol, gradle_module, gradle_catalog, sql_object, workflow_script, docker_stage, script_export,
    script_method, typed_member, native_header, native_function, trigger_argument,
    retool_workflow_block
};

struct SyntaxRelation {
    SyntaxRelationDomain domain;
    std::string name;
    int line;
    int end_line;
    bool definition;
    std::string qualifier{};
    std::string kind = "source-reference";
    int caller = 0;
    int member_arity = 0; // Java or C# method, one plus the explicit argument or parameter count.
    int csharp_type_flags = 0;
};

// One-based declaration slots, first in the syntax relations and then in
// the file's bindings. A lambda keeps its lexical owner but is a deferred site.
struct JavaLocalCall {
    int target, caller, line;
    int deferred = 0;
};

enum CSharpTypeFlag {
    csharp_partial = 1, csharp_has_bases = 2, csharp_interface = 4, csharp_generic = 8, csharp_conditional_members = 16
};

// Only names and locations from the syntax tree. File membership
// and visible headers are resolved again after incremental extraction.
struct CppSite {
    std::string scope, name, kind, owner;
    int line, end, owner_line;
    std::string parameters{};
};

struct SyntaxFacts {
    bool supported = false;
    // Actual syntax route; Objective-C-family headers can differ from their suffix.
    std::string language;
    // False means parsing or bounded traversal did not observe a complete tree.
    bool complete = false;
    // Count observed during cursor traversal; it can be a lower bound when complete is false.
    std::size_t error_nodes = 0;
    std::string package_name;
    int package_line = 0;
    std::vector<SyntaxDeclaration> declarations;
    std::vector<SyntaxImport> imports;
    std::vector<SyntaxRelation> relations;
    std::vector<JavaLocalCall> java_calls;
    bool java_calls_limited = false;
    std::vector<ScriptUse> script;
    // Receiver observations share the structural budget with declarations
    // and relations. They must not displace existing script sites.
    std::vector<ScriptUse> method_calls;
    std::vector<CppSite> cpp;
};

inline bool retool_workflow_yaml(std::string_view path) {
    return path.starts_with("workflows/") && (path.ends_with(".yml") || path.ends_with(".yaml")) &&
        !path.ends_with("/workflow.yml");
}

// Use the project-relative path when a name or directory selects the grammar.
std::string_view structure_language(std::string_view path, std::string_view content) noexcept;
// True for paths with a programming grammar, including text fallback
// fragments. No parsing or source read is needed for this classification.
bool source_program_path(std::string_view path);
bool source_script_path(std::string_view path);
bool source_native_path(std::string_view path);

// Relative byte offsets into a bounded source prefix at a known Python
// declaration. The docstring and the first statement are separate evidence.
struct PythonLead {
    std::size_t header = 0, name_end = 0;
    std::size_t doc_begin = 0, doc_end = 0;
    std::size_t statement = 0, statement_end = 0;
};
PythonLead python_lead(std::string_view prefix, std::string_view name, std::size_t following_bytes = 0);

struct SyntaxChunk {
    std::size_t begin = 0;
    std::size_t end = 0;
    bool fallback = false;
};

struct SyntaxChunking {
    static constexpr std::size_t default_bytes = 1024, default_chunks = 4096;
    bool supported = false;
    bool syntax_complete = false;
    bool coverage_complete = false;
    // A finished parse reported syntax errors and the text windows cover
    // the entire input. Missing, interrupted or truncated parses retry.
    bool reusable_text_fallback = false;
    std::size_t visited_nodes = 0;
    std::vector<SyntaxChunk> chunks;
};

// A file-first index needs both views of the same source input. Only the
// parse is shared. Traversal budgets and completion flags remain independent.
SyntaxFacts inspect_source_syntax(std::string_view content, std::string_view path,
                                  SyntaxChunking* routing = nullptr);

// Byte-exact, contiguous pieces; fallback and coverage are independent of syntax.
SyntaxChunking chunk_source_syntax(std::string_view content, std::string_view path,
                                  std::size_t max_bytes = SyntaxChunking::default_bytes,
                                  std::size_t max_chunks = SyntaxChunking::default_chunks);

}  // namespace shin::context
