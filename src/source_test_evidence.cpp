#include "source_implementation.h"
#include "context_internal.h"
#include "source_glossary.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"

#include <bit>
#include <re2/re2.h>

namespace shin::context {
namespace {
struct TestSite {
    const FactRow* fact = nullptr;
    int strength = 0;
    int assertion = 0;
};

bool test_method(const FactRow& fact, std::string_view header) {
    static const re2::RE2 marker(
        R"((?:@(?:[\w.]+\.)?(?:Test|ParameterizedTest|RepeatedTest|TestFactory)|\[(?:Fact|Theory|Test|TestCase))\b|(?m:^\s*#\[test\]))");
    return fact.symbol_name.starts_with("test_") || fact.symbol_name.starts_with("Test") ||
           fact.symbol_name.ends_with("Test") || re2::RE2::PartialMatch(header, marker);
}
} // namespace

ImplementationDetails test_evidence(const RuntimeOptions& options, const SourcePassageQuery& words,
        std::string_view query, const Json& row, const std::string& text, DecisionBudget& budget) {
    if (!budget.probes || !budget.records || text.size() > budget.bytes || text.empty()) return {};
    const auto& path = row.at("path").get_ref<const std::string&>();
    if (!source_program_path(path)) return {};
    --budget.probes;
    budget.bytes -= text.size();
    auto offsets = source_line_offsets(text);
    if (offsets.back() == text.size()) offsets.pop_back();
    const auto count = static_cast<int>(offsets.size());
    const auto span = [&](int first, int last) { return source_physical_view(text, offsets, first, last); };
    const auto window = [&](int first, int last, std::string_view origin) {
        const auto bytes = span(first, last);
        const auto start = offsets.at(static_cast<std::size_t>(first - 1));
        return Json{{"start_line", first}, {"end_line", last}, {"byte_start", start},
                    {"byte_end", start + bytes.size()}, {"span_hash", fnv1a64(bytes)}, {"range_origin", origin}};
    };
    const auto ignored = words.word_bits("test tests spec suite integration unit regression cover verify check");
    const auto support = [&](std::string_view value) { return words.word_bits(value) & ~ignored; };
    // Test titles are lexical excerpts. They do not create a symbol or an
    // edge. Reject apparent calls in strings and comments.
    if (source_script_path(path)) {
        static const re2::RE2 title(R"rx((?m)^\s*((?:it|test)(?:\.(?:only|skip))?\()\s*["']([^"'\n]{4,200})["'])rx");
        const auto code = source_code_only(text);
        std::string_view rest(text), call, label;
        std::size_t at = 0;
        int best = 1;
        while (re2::RE2::FindAndConsume(&rest, title, &call, &label)) {
            const auto pos = static_cast<std::size_t>(call.data() - text.data());
            if (std::string_view(code).substr(pos, call.size()) != call) continue;
            const auto strength = std::popcount(support(label));
            if (strength > best) { at = pos; best = strength; }
        }
        if (best <= 1) return {};
        const auto first = static_cast<int>(std::upper_bound(offsets.begin(), offsets.end(), at) - offsets.begin());
        auto last = std::min(count, first + 4);
        while (last > first && span(first, last).size() > 512) --last;
        if (span(first, last).size() > 512) return {};
        return {window(first, last, "test-declaration-window"), {}};
    }

    const auto probe = probe_fact_lines(options, path, 1, count, budget.records);
    budget.records -= probe.facts.size();
    if (!probe.complete) return {};
    // A named constant can be hundreds of lines from the test signature.
    // Retain the containing method only for unique, non-overlapping ranges.
    static const re2::RE2 literal(R"(\b([A-Za-z][A-Za-z0-9]*_[A-Za-z0-9_]{2,100})\b)");
    std::string_view name;
    const bool named = re2::RE2::PartialMatch(query, literal, &name);
    static const re2::RE2 assertion_call(
        R"((?i)\b(?:assert\w*|(?:and)?expect\w*|should\w*|verify|require|check|value|equal\w*)\s*[\s(])");
    const auto masked = named ? source_code_only(text) : std::string{};
    TestSite best, next;
    int previous = 0;
    for (const auto& fact : probe.facts) {
        if (!glossary_declaration(fact) || fact.path != path || !fact.source.starts_with("source-fact:") ||
            fact.span_hash.empty() || fact.start_line < 1 || fact.line < fact.start_line ||
            fact.line > fact.end_line || fact.end_line > count) continue;
        if (fact.start_line <= previous) return {};
        previous = fact.end_line;
        if (!test_method(fact, span(fact.start_line, fact.line)) ||
            !mentions_identifier(span(fact.line, fact.line), fact.symbol_name)) continue;
        const auto body = span(fact.start_line, fact.end_line);
        if (fnv1a64(body) != fact.span_hash)
            throw_index_error("source-read-span-mismatch", "Test declaration does not match its source bytes.", false);
        int assertion = 0;
        if (named) {
            for (int i = fact.line; i <= fact.end_line; ++i) {
                const auto line = span(i, i);
                if (!mentions_identifier(line, name)) continue;
                const auto pos = static_cast<std::size_t>(line.data() - text.data());
                const auto code = std::string_view(masked).substr(pos, line.size());
                if (!re2::RE2::PartialMatch(code, assertion_call)) continue;
                if (!mentions_identifier(code, name)) {
                    // An exact string argument is evidence. A quoted example
                    // in a comment or in an assertion message is not.
                    const auto at = line.find(name);
                    const auto end = at + name.size();
                    if (at < 2 || end >= line.size() || (line[at - 1] != '"' && line[at - 1] != '\'') ||
                        line[end] != line[at - 1]) continue;
                    const auto op = line.find_last_not_of(" \t", at - 2);
                    if (op == line.npos || (code[op] != '(' && code[op] != ',')) continue;
                }
                if (assertion) return {};
                assertion = i;
            }
            if (!assertion) continue;
        }
        const int score = named ? 1 : std::popcount(support(fact.symbol_name));
        if (!score) continue;
        if (named && best.fact) return {};
        TestSite candidate{&fact, score, assertion};
        if (score > best.strength) { next = best; best = candidate; }
        else if (score > next.strength) next = candidate;
    }
    if (!best.fact) return {};
    const auto header = [&](const FactRow& fact) -> std::optional<Json> {
        const auto first = fact.start_line;
        int last = fact.line;
        if (span(first, last).size() > 512) return {};
        while (last < fact.end_line && last < fact.line + 4 && span(first, last + 1).size() <= 512) ++last;
        auto result = window(first, last, "test-declaration-window");
        result["target_symbol"] = fact.symbol_name;
        return result;
    };
    auto main = header(*best.fact);
    if (!main) return {};
    if (best.assertion && best.assertion > main->at("end_line")) {
        auto first = std::max(best.assertion - 2, main->at("end_line").get<int>() + 1);
        auto last = std::min(best.assertion + 1, best.fact->end_line);
        while (first < best.assertion && span(first, last).size() > 512) ++first;
        if (span(first, last).size() > 512) last = best.assertion;
        if (span(first, last).size() > 512) return {};
        return {window(first, last, "test-assertion-window"), std::move(main)};
    }
    return {std::move(main), next.strength >= 2 ? header(*next.fact) : std::nullopt};
}
} // namespace shin::context
