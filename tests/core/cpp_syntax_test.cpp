#include "source_syntax.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>

using shin::context::inspect_source_syntax;
using shin::context::SyntaxFacts;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool has(const SyntaxFacts& facts, const char* name, const char* kind = "function") {
    return std::any_of(facts.declarations.begin(), facts.declarations.end(), [&](const auto& row) {
        return row.name == name && row.kind == kind;
    });
}

void declarations() {
    const auto facts = inspect_source_syntax(R"cpp(namespace outer {
class Sample {
public:
  Sample(int value) : member_(value) {}
  ~Sample() = default;
  int inlineCall(int value) const { return value + member_; }
  int overloaded(); int overloaded(int value);
  int operator()(int value) const { return value; }
  explicit operator bool() const { return true; }
  int member_;
};
int Sample::overloaded() { return 1; }
template<class T>
[[nodiscard]] auto multiline(
    T value) noexcept -> T {
  return value;
}
struct Record { int value; };
enum class Kind { first, second };
}
)cpp", ".cpp");
    require(facts.supported && facts.complete, "C++ grammar did not parse declarations");
    for (const auto* name : {"Sample", "~Sample", "inlineCall", "overloaded", "operator()", "operator bool", "multiline"})
        require(has(facts, name), name);
    require(has(facts, "Sample", "class") && has(facts, "Record", "struct") &&
            has(facts, "Kind", "enum") && has(facts, "outer", "namespace"), "missing named owner");
    require(!has(facts, "member_"), "initializer mistaken for function");
    const auto count = std::count_if(facts.declarations.begin(), facts.declarations.end(), [](const auto& row) {
        return row.name == "overloaded";
    });
    require(count == 3, "overloads or declaration/definition collapsed");
    const auto multi = std::find_if(facts.declarations.begin(), facts.declarations.end(), [](const auto& row) {
        return row.name == "multiline";
    });
    require(multi != facts.declarations.end() && multi->start_line == 13 && multi->end_line == 17 &&
            multi->qualified_name == "outer::multiline" && multi->header.find("noexcept") != std::string::npos,
            "template header, ownership or multiline range lost");
    const auto method = std::find_if(facts.declarations.begin(), facts.declarations.end(), [](const auto& row) {
        return row.name == "inlineCall";
    });
    require(method->qualified_name == "outer::Sample::inlineCall", "inline method owner lost");
}

void false_positives() {
    const auto facts = inspect_source_syntax(R"cpp(struct Forward;
void consume(const struct stat& info) { invoke(info); }
int (*callback)(int);
int *pointerResult(int value);
int (*factory())(int);
int &referenceResult();
void withCallback(void (*handler)(int));
using Function = void(int);
auto closure = [](int value) { return value; };
const char *text = "void invented() { }";
// int commented() { return 1; }
)cpp", ".cpp");
    require(facts.complete, "valid C++ fixture incomplete");
    for (const auto* name : {"consume", "pointerResult", "factory", "referenceResult", "withCallback"})
        require(has(facts, name), name);
    for (const auto* name : {"callback", "handler", "invoke", "invented", "commented", "closure"})
        require(!has(facts, name), name);
    require(!has(facts, "stat", "struct") && !has(facts, "Forward", "struct"), "type use claimed as definition");
}

void recovery_and_bounds() {
    const auto broken = inspect_source_syntax("int good() { return 1; }\nint broken( {\n", ".cpp");
    require(broken.supported && !broken.complete && has(broken, "good") && !has(broken, "broken"),
            "malformed declaration gained a syntax range");
    const auto large = inspect_source_syntax(std::string(1024 * 1024 + 1, ' '), ".cpp");
    require(large.supported && !large.complete && large.declarations.empty(), "source cap not retained");
    const auto macros = inspect_source_syntax("#if FIRST\nint first() {}\n#else\nint second() {}\n#endif\n", ".cpp");
    require(macros.complete && has(macros, "first") && has(macros, "second"), "conditional source observations lost");
    const auto c = inspect_source_syntax("static int plain(\n    int value\n) {\n    return value;\n}\n", ".c");
    require(c.supported && c.complete && c.language == "c" && has(c, "plain"),
            "C source must use its own grammar and publish a named function");
    std::string many;
    for (int i = 0; i < 50000; ++i) many += "int value;\n";
    const auto capped = inspect_source_syntax(many, ".cpp");
    require(capped.supported && !capped.complete, "bounded traversal claimed completeness");
    for (const auto* extension : {".h", ".hh", ".hpp", ".hxx", ".cc", ".cxx", ".inl", ".ipp"})
        require(has(inspect_source_syntax("int headerCall();", extension), "headerCall"), extension);
}

void annotated_bodies() {
    const std::string check = "if (units > max_units) return false;";
    const auto verify = [&](const char* path, const std::string& header, const std::string& name) {
        const std::string source = "// lead\r\n" + header + "\r\n{\r\n  " + check +
            "\r\n  return true;\r\n}\r\nint following() { return 0; }\r\n";
        const auto facts = inspect_source_syntax(source, path);
        require(!facts.complete && facts.error_nodes && facts.native_bodies.size() == 1 &&
                !has(facts, "checkUnits") && has(facts, "following") && facts.cpp.empty(),
                "a header gap must not become a definition or resolve calls");
        const auto& range = facts.native_bodies.front();
        const auto span = source.substr(range.begin, range.end - range.begin);
        require(range.valid() && source.substr(range.name, range.name_end - range.name) == name &&
                source[range.open] == '{' && span.ends_with("true;\r\n}") &&
                shin::context::declaration_guards(span, path).empty(), "incorrect native body evidence");
        const auto guards = shin::context::native_body_guards(span, path, range);
        require(guards && guards->size() == 1 && guards->front().comparisons == 1 &&
                guards->front().statement_begin == span.find(check) &&
                guards->front().effect == shin::context::GuardEffect::none,
                "only the rechecked comparison is available");
        auto shifted = range;
        ++shifted.name;
        require(!shin::context::native_body_guards(span, path, shifted), "accepted shifted name");
        shifted = range;
        ++shifted.open;
        require(!shin::context::native_body_guards(span, path, shifted), "accepted shifted brace");
        require(!shin::context::native_body_guards(span + "\n", path, range), "accepted extra bytes");
    };
    verify("limits.c", "LIB_EXPORT result_t checkUnits(int units)", "checkUnits");
    verify("limits.cpp", "RESTORE_OPTIONS\nbool Parcel::checkUnits(int units) const", "Parcel::checkUnits");
    verify("limits.cc", "bool checkUnits(int units, char* lib_nonnull buffer)", "checkUnits");
    verify("limits.c", "int API_CALL checkUnits(char* OUT buffer)", "checkUnits");
    verify("limits.hpp", "template<class T> PUBLIC_API bool checkUnits(T units)", "checkUnits");
    const std::string header = "LIB_EXPORT int checkUnits(int units) { ";
    for (const auto& source : {header + check, header + "if (units > ) return 0; }",
                               header + "foo( ; " + check + " }",
                               "int checkUnits(int units) { " + check + " }",
                               "int checkUnits(int a b) { " + check + " }",
                               "API int checkUnits(int value { " + check + " }",
                               "int outer() { " + header + check + " } }",
                               "auto callback = [] { " + header + check + " } };",
                               "/* " + header + check + " } */",
                               "const char* s = R\"(" + header + check + " })\";"}) {
        require(inspect_source_syntax(source, "limits.cpp").native_bodies.empty(),
                "unexpected native body in broken, nested or unrelated syntax");
    }
    const auto nested = header + "auto work = [&] { " + check + " }; return 1; }";
    const auto facts = inspect_source_syntax(nested, "limits.cpp");
    require(facts.native_bodies.size() == 1, "missing outer body");
    const auto body = shin::context::native_body_guards(nested, "limits.cpp", facts.native_bodies.front());
    require(body && body->empty(), "a deferred guard cannot supply a check in its parent");
    std::string repeated;
    for (unsigned i = 0; i < shin::context::NativeBody::per_file; ++i) repeated += header + check + " }\n";
    require(inspect_source_syntax(repeated, "limits.c").native_bodies.size() == shin::context::NativeBody::per_file &&
            inspect_source_syntax(repeated + header + check + " }", "limits.c").native_bodies.empty(),
            "over-budget files must not supply a partial native range set");
}

void conversion_operators() {
    const auto facts = inspect_source_syntax(
        "struct Conversion { operator const char*() const; };\n"
        "Conversion::operator const char*() const { return \"x\"; }\n", ".cpp");
    require(facts.complete, "conversion operators did not parse");
    require(std::count_if(facts.declarations.begin(), facts.declarations.end(), [](const auto& row) {
        return row.name == "operator const char*";
    }) == 2, "qualified conversion declaration/definition lost");
}
} // namespace

int main() {
    try {
        declarations();
        false_positives();
        recovery_and_bounds();
        annotated_bodies();
        conversion_operators();
        std::cout << "C++ syntax tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
