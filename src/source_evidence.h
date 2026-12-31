#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace shin::context {
bool mentions_identifier(std::string_view text, std::string_view name);
bool named_owner_excerpt(std::string_view question, std::string_view path, std::string_view text);
std::string source_code_only(std::string_view text);
std::string behavior_code(std::string_view text);
struct TestSubject { std::string_view name, setup; };
enum class TestWindow { fragment, complete, asserted };
struct TestTitle { std::string_view invocation, text; };
// The remaining view starts immediately after the title's closing quote.
std::optional<TestTitle> next_test_title(std::string_view& remaining);
// Views borrow the masked code passed in by the caller.
TestSubject test_subject(std::string_view body, TestWindow window);
} // namespace shin::context
