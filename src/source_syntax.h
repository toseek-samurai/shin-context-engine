#pragma once

#include "native_body.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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
    script_method, typed_member, native_header, native_function, unreal_module, trigger_argument,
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
    // Contract-only evidence. A dynamic topic or listener is not a
    // reason to discard other independently verified sites in this file.
    bool unverified_kafka_listener = false;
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
    std::vector<NativeBody> native_bodies;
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

// Local syntactic evidence after an early exit, never a resolved call.
enum class GuardEffect { none, return_new, write_input };

// Byte ranges relative to one already bound declaration. The optional
// action is the first statement of the branch, never a subsequent sibling.
struct SyntaxGuard {
    std::size_t begin, end, action_begin, action_end;
    // Guards in the same lexical block can share a preceding update.
    std::size_t block;
    // Direct comparisons controlling a return, raise, throw or loop exit.
    unsigned comparisons = 0;
    // Same-block assignments to the two direct comparison operands.
    // A zero end denotes an unavailable input.
    struct Input { std::size_t begin = 0, end = 0; };
    std::array<Input, 2> inputs{};
    // Enclose the full consequence without borrowing an else branch.
    std::size_t statement_begin = 0, consequence_end = 0;
    bool controls_comparison = false, ends_in_exit = false;
    // Opposite bounds on one local and its immediate arithmetic update.
    bool paired_bounds = false;
    char update_operator = 0;
    GuardEffect effect = GuardEffect::none;
    // Direct argument or first field read through the object being written.
    // Offsets are relative to the bounded declaration, like the guard itself.
    struct Operand { std::uint16_t begin = 0, end = 0; bool member = false; };
    std::array<Operand, 2> operands{};
};
// Offsets within one verified declaration. Nested callbacks are separate scopes.
bool same_field_owner(std::string_view declaration, std::string_view path,
                      std::size_t anchor, std::size_t assignment);
std::vector<SyntaxGuard> declaration_guards(std::string_view declaration, std::string_view path,
                                            bool inspect_effect = false);
// Search cues from primitive type nodes in the intact body only.
struct NativeFloatTypes {
    bool has_float = false, has_double = false;
};
std::optional<std::vector<SyntaxGuard>> native_body_guards(
    std::string_view span, std::string_view path, const NativeBody& expected, NativeFloatTypes* types = nullptr);

// A lexical invocation, including a deferred lambda. This does not resolve
// the receiver or establish that control reaches the call.
struct JavaInvocation {
    std::string_view method; // borrows text
    int first, last;
};

// Only offsets into a complete, verified Java file. Resolve names against
// those same bytes, never the lifetime of the parser or a request buffer.
struct JavaName {
    std::uint32_t offset = 0, size = 0;
    std::string_view in(std::string_view text) const { return text.substr(offset, size); }
};
struct JavaKeyWrite {
    int first = 0, last = 0, owner_start = 0;
    JavaName receiver, key, owner, parameter_type{}, package{};
    unsigned arguments = 0;
    // An observed pair can be ambiguous or nested in a callback. Its
    // spelling is known, but it cannot supply a statement or a caller.
    bool eligible() const { return first > 0; }
};

// A successful probe certifies one complete lexical method window. Names
// are offsets into the current verified file, never borrowed across calls.
class JavaInvocations {
public:
    static constexpr std::size_t budget = 4096;
    struct Binding {
        JavaInvocations* cache = nullptr;
        const std::string* canonical = nullptr;
    };
    static std::optional<JavaInvocation> find(Binding file, std::string_view text, std::string_view type,
                                               int first, int last, std::string_view callee);
    std::size_t hits() const { return reused; }
private:
    struct Site { JavaName callee; int first, last; };
    struct Window {
        const std::string* canonical;
        JavaName type, method;
        int first, last;
        std::array<Site, 56> sites;
        std::size_t count = 0;
    };
    std::array<std::unique_ptr<Window>, 4> windows;
    std::size_t next = 0, reused = 0;
};
// Includes the requested pair if observed, plus a bounded set of other
// sites from the same completed traversal. Absence is not cached.
std::vector<JavaKeyWrite> java_key_writes(std::string_view text, std::string_view receiver, std::string_view key);
std::optional<std::pair<int, int>> java_key_peer(std::string_view text, const JavaKeyWrite& write,
                                                 std::string_view writer);

// A complete statement in an otherwise incomplete native function can
// supply text. It confers no authority on the surrounding declaration.
struct LocalCheck {
    std::size_t begin, condition_end = 0, end = 0;
    unsigned comparisons = 0;
};
void verify_local_checks(std::string_view source, std::string_view path, std::size_t focus_begin,
                         std::size_t focus_end, std::vector<LocalCheck>& checks);

// Relative byte offsets into a bounded source prefix at a known Python
// declaration. The docstring and the first statement are separate evidence.
struct PythonLead {
    std::size_t header = 0, name_end = 0;
    std::size_t doc_begin = 0, doc_end = 0;
    std::size_t statement = 0, statement_end = 0;
};
PythonLead python_lead(std::string_view prefix, std::string_view name, std::size_t following_bytes = 0);

// Physical statement groups from one complete Python tree. Names borrow
// the verified input. The first scope is the module, the rest are functions.
struct PythonStep {
    std::size_t first = 0, last = 0;
    std::uint64_t terms = 0;
    std::vector<std::string_view> direct_calls;
};
struct PythonScope {
    std::string_view name;
    std::size_t first = 0, header_end = 0, last = 0;
    std::vector<PythonStep> steps;
};

// One owner per immutable source inventory, used under the reader's request
// lock. Only complete syntax offsets survive a query, never a source view.
class PythonStepCache {
public:
    static constexpr std::size_t budget = 32 * 1024;
    using Identify = std::function<std::uint64_t(std::string_view)>;
    PythonStepCache();
    ~PythonStepCache();
    // The key is the address of a path in the reader's immutable source
    // map. Pass it only after checking the complete file against that map.
    struct Binding {
        PythonStepCache* cache = nullptr;
        const std::string* canonical = nullptr;
    };
    static std::vector<PythonScope> match(Binding file, std::string_view verified,
                                          std::size_t& records, const Identify& identify);
    std::size_t hits() const { return reused; }
private:
    struct Layout;
    std::array<std::unique_ptr<Layout>, 4> entries;
    std::size_t next = 0, reused = 0;
};
struct NativeLead {
    static constexpr std::size_t max_bytes = 16 * 1024;
    std::size_t open;
    int lines;
};
std::optional<NativeLead> native_definition_lead(std::string_view prefix, std::string_view path,
                                                  std::string_view name);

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
// On-demand transport declarations never enter the persisted symbol graph.
SyntaxFacts inspect_contract_syntax(std::string_view content, std::string_view path);

// Byte-exact, contiguous pieces; fallback and coverage are independent of syntax.
SyntaxChunking chunk_source_syntax(std::string_view content, std::string_view path,
                                  std::size_t max_bytes = SyntaxChunking::default_bytes,
                                  std::size_t max_chunks = SyntaxChunking::default_chunks,
                                  std::vector<JavaKeyWrite>* writes = nullptr);

}  // namespace shin::context
