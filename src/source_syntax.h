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
    std::string module, name, exported, kind;
    int line;
    std::string source_symbol{};
    int source_start_line = 0;
};

enum class SyntaxRelationDomain {
    workflow, kubernetes_config, helm_template, helm_value, terraform,
    python_symbol, gradle_module, gradle_catalog, sql_object, workflow_script, docker_stage, script_export,
    typed_member, native_header, native_function, trigger_argument
};

struct SyntaxRelation {
    SyntaxRelationDomain domain;
    std::string name;
    int line;
    int end_line;
    bool definition;
    std::string qualifier{};
    std::string kind = "source-reference";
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
    std::vector<ScriptUse> script;
};

// Use the project-relative path when a name or directory selects the grammar.
std::string_view structure_language(std::string_view path, std::string_view content) noexcept;
SyntaxFacts inspect_source_syntax(std::string_view content, std::string_view path);

struct SyntaxChunk {
    std::size_t begin = 0;
    std::size_t end = 0;
    bool fallback = false;
};

struct SyntaxChunking {
    bool supported = false;
    bool syntax_complete = false;
    bool coverage_complete = false;
    std::size_t visited_nodes = 0;
    std::vector<SyntaxChunk> chunks;
};

// Byte-exact, contiguous pieces; fallback and coverage are independent of syntax.
SyntaxChunking chunk_source_syntax(std::string_view content, std::string_view path,
                                  std::size_t max_bytes = 1024, std::size_t max_chunks = 4096);

}  // namespace shin::context
