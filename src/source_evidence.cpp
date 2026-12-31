#include "source_evidence.h"
#include "context_internal.h"
#include <re2/re2.h>

namespace shin::context {
bool mentions_identifier(std::string_view text, std::string_view name) {
    if (name.empty()) return false;
    const auto part = [](unsigned char c) { return is_ascii_alnum(c) || c == '_' || c == '$' || c >= 128; };
    for (auto at = text.find(name); at != std::string_view::npos; at = text.find(name, at + name.size())) {
        const auto end = at + name.size();
        if ((at == 0 || !part(text[at - 1])) && (end == text.size() || !part(text[end]))) return true;
    }
    return false;
}

static std::string mask_prose(std::string_view text, bool classify) {
    static const re2::RE2 prose(R"rx(//[^\n]*|/\*(?s:.*?)\*/|"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*'|`(?:[^`\\]|\\(?s:.))*`|(?m:^[ \t]*#[^\n]*))rx");
    std::string masked(text);
    // Preserve line starts for passage selection, including block comments.
    if (classify) {
        for (auto& c : masked) if (static_cast<unsigned char>(c) <= 5) c = ' ';
    }
    re2::StringPiece input(text), match;
    // Request just the complete match. Advance the slice as FindAndConsume
    // does so line anchors still see the start of the unconsumed input.
    while (prose.Match(input, 0, input.size(), re2::RE2::UNANCHORED, &match, 1)) {
        const auto begin = static_cast<std::size_t>(match.data() - text.data());
        input = text.substr(begin + match.size());
        for (auto i = begin; i != begin + match.size(); ++i) if (masked[i] != '\n') masked[i] = ' ';
        if (!classify) continue;
        // Mark only the class of a single character in a comparison or
        // the first argument of a prefix/suffix predicate. Keep all literal
        // bytes masked, including examples inside comments or strings.
        if (match.size() == 3 && begin && (match.front() == '\'' || match.front() == '"')) {
            const auto op = text.find_last_not_of(" \t", begin - 1);
            const bool comparison = match.front() == '\'' && op != text.npos &&
                (text[op] == '=' || text[op] == '>' || text[op] == '<');
            bool argument = false;
            if (op != text.npos && text[op] == '(') {
                static const re2::RE2 predicate(R"((?i:\b(?:starts_?with|ends_?with|hasprefix|hassuffix))[ \t]{0,16}\($)");
                const auto next = text.find_first_not_of(" \t", begin + match.size());
                const auto start = op > 32 ? op - 32 : 0;
                argument = next != text.npos && (text[next] == ',' || text[next] == ')') &&
                    re2::RE2::PartialMatch(std::string_view(masked).substr(start, op - start + 1), predicate);
            }
            if (comparison || argument) {
                const auto c = match[1];
                if (c == '0' || c == '9') masked[begin] = 1;
                if (c == '"') masked[begin] = 2;
                if (c == '/') masked[begin] = 3;
                if (c == '_' || c == '.' || c == '-') masked[begin] = 5;
            }
        }
        const auto start = match.find_first_not_of(" \t");
        if (start != match.npos && match[start] == '#') {
            const auto directive = match.substr(start);
            if (directive.starts_with("#if") && (directive.find("_WIN32") != directive.npos ||
                directive.find("__APPLE__") != directive.npos || directive.find("__linux__") != directive.npos))
                masked[begin] = 4;
        }
    }
    return masked;
}

std::string source_code_only(std::string_view text) { return mask_prose(text, false); }
std::string behavior_code(std::string_view text) { return mask_prose(text, true); }

// A presentation signal only. Require both a distinctive owner in the
// question and a second exact identifier at a call or declarative ID.
bool named_owner_excerpt(std::string_view question, std::string_view path, std::string_view text) {
    const auto slash = path.rfind('/');
    const auto file = path.substr(slash == path.npos ? 0 : slash + 1);
    const auto stem = file.substr(0, file.rfind('.'));
    const auto directory = slash == path.npos ? std::string_view{} : path.substr(0, slash);
    const auto folder = directory.substr(directory.rfind('/') + 1);
    const auto named = [&](std::string_view word) {
        return word.size() >= 4 && word.size() <= 128 &&
            word.find_first_of("_ABCDEFGHIJKLMNOPQRSTUVWXYZ", 1) != word.npos &&
            word.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$") == word.npos &&
            mentions_identifier(question, word);
    };
    const bool rsx = file.ends_with(".rsx");
    if (!named(stem) && !(rsx && named(folder))) return false;
    if (rsx) {
        if (text.find("<!--") != text.npos || text.find("-->") != text.npos) return false;
        static const re2::RE2 attribute(R"rx((?m)^[ \t]*id[ \t]*=[ \t]*"([A-Za-z_$][A-Za-z0-9_$]{2,127})")rx");
        re2::StringPiece input(text), id;
        while (re2::RE2::FindAndConsume(&input, attribute, &id))
            if (id != folder && id != stem && mentions_identifier(question, id)) return true;
        return false;
    }
    static const re2::RE2 call(R"(\b([a-zA-Z_$][a-zA-Z0-9_$]{3,127})[ \t]*\()");
    const auto code = source_code_only(text);
    re2::StringPiece input(code), name;
    while (re2::RE2::FindAndConsume(&input, call, &name))
        if (name != stem && mentions_identifier(question, name)) return true;
    return false;
}

namespace {
// A test may capture an output through a callback instead of returning it.
// Follow only a single write to the asserted local, in the first statement
// of an inline callback. Never follow a parameter that shadows the local.
std::string_view callback_producer(std::string_view before, std::string_view local) {
    static const re2::RE2 binding(R"(\blet\s+([A-Za-z_$]\w*)\s*;)");
    static const re2::RE2 write(R"(\b([A-Za-z_$]\w*)\s*=[^=>])");
    static const re2::RE2 callback(
        R"(\b([A-Za-z_$]\w{4,79})\s*\(\s*(?:async\s*)?\(([^()]*)\)\s*=>\s*\{\s*([A-Za-z_$]\w*)\s*=[^=>])");
    re2::StringPiece input(before), name;
    while (re2::RE2::FindAndConsume(&input, binding, &name)) {
        if (name != local) continue;
        auto writes = input;
        unsigned count = 0;
        while (re2::RE2::FindAndConsume(&writes, write, &name))
            if (name == local && ++count > 1) return {};
        if (!count) return {};
        re2::StringPiece callee, arguments;
        while (re2::RE2::FindAndConsume(&input, callback, &callee, &arguments, &name))
            if (name == local && !mentions_identifier(arguments, local)) return callee;
        break;
    }
    return {};
}

} // namespace

// Test adapters and comparison methods may outnumber calls to the subject.
// A direct assertion argument (or its single local producer) is stronger
// evidence than an unrelated setup expression in the same example.
TestSubject test_subject(std::string_view body, TestWindow window) {
    static const re2::RE2 start(R"(^\s*,\s*(?:async\s*)?(?:function\s*)?\([^()]*\)\s*(?:=>\s*)?\{)");
    if (!re2::RE2::Consume(&body, start)) return {};
    body = body.substr(0, window == TestWindow::fragment ? 640 : 4096);
    unsigned depth = 1;
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '{') ++depth;
        if (body[i] == '}' && !--depth) { body = body.substr(0, i); break; }
    }
    if (window != TestWindow::fragment && depth) return {};
    static const re2::RE2 actual(
        R"(\b(?:expect|assert(?:\.(?:equal|strictEqual|deepEqual|deepStrictEqual))?)\s*\(\s*(?:\(\)\s*=>\s*)?(?:await\s+)?(?:new\s+)?([a-zA-Z_$]\w{0,79})\s*([(.),\[?]))");
    static const re2::RE2 assignment(
        R"(\bconst\s+([a-zA-Z_$]\w{0,79})\s*=\s*(?:await\s+)?(?:new\s+)?([a-zA-Z_$]\w{4,79})\s*\()");
    static const re2::RE2 invocation(R"(\b([a-zA-Z_$]\w{4,79})\s*\()");
    const auto compound = [](std::string_view name) {
        return name.find('_') != name.npos || name.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != name.npos;
    };
    std::string_view choice;
    re2::StringPiece input(body), name, suffix;
    bool assertion = false;
    std::map<std::string_view, unsigned> subjects;
    while (re2::RE2::FindAndConsume(&input, actual, &name, &suffix)) {
        assertion = true;
        std::string_view subject;
        if (suffix == "(") subject = name;
        else {
            const auto prefix = body.substr(0, static_cast<std::size_t>(name.data() - body.data()));
            re2::StringPiece before(prefix);
            re2::StringPiece local, producer;
            while (re2::RE2::FindAndConsume(&before, assignment, &local, &producer)) {
                if (local != name) continue;
                if (!subject.empty()) return {};
                subject = producer;
            }
            if (subject.empty()) subject = callback_producer(prefix, name);
        }
        // A directly asserted short call still has a graph location.
        // A generic setup producer (e.g. storage()) is not a competing
        // subject merely because the test also inspects that fixture.
        if (compound(subject) || (suffix == "(" && subject.size() >= 3)) ++subjects[subject];
    }
    if (window == TestWindow::asserted && subjects.size() != 1) return {};
    if (assertion) {
        // Multiple independent assertions can describe the same operation.
        // Do not let the order of a tied pair of subjects decide a winner.
        unsigned best = 0;
        for (const auto& [symbol, count] : subjects) {
            if (count == best) choice = {};
            if (count > best) { best = count; choice = symbol; }
        }
        if (choice.empty()) return {};
        // Preserve a single named input producer if it is defined next to
        // the subject. It is never a separate lookup or inferred graph edge.
        std::string_view setup;
        const auto args = body.substr(static_cast<std::size_t>(choice.data() - body.data()) + choice.size());
        const auto arguments = args.substr(0, args.find_first_of(");"));
        re2::StringPiece before(body.substr(0, static_cast<std::size_t>(choice.data() - body.data())));
        re2::StringPiece local, producer;
        while (re2::RE2::FindAndConsume(&before, assignment, &local, &producer)) {
            if (!compound(producer) || producer == choice || !mentions_identifier(arguments, local)) continue;
            if (!setup.empty() && setup != producer) return {choice, {}};
            setup = producer;
        }
        return {choice, setup};
    }
    if (depth) return {}; // A truncated example is not evidence of a unique bare call.
    if (window == TestWindow::complete) {
        // A setup call must not stand in for a method or other assertion
        // that has no resolved graph edge. Only accept a standalone call.
        static const re2::RE2 only(
            R"(^\s*(?:return\s+)?(?:await\s+)?([a-zA-Z_$]\w{4,79})\s*\([^(){};]*\)\s*;?\s*$)");
        if (re2::RE2::FullMatch(body, only, &name) && compound(name)) return {name, {}};
        return {};
    }
    // A single bare call can also identify the subject. Never promote a
    // chained matcher, a member, or a second competing function.
    input = body;
    while (re2::RE2::FindAndConsume(&input, invocation, &name)) {
        if (!compound(name)) continue;
        const auto at = static_cast<std::size_t>(name.data() - body.data());
        if (at && body[at - 1] == '.') continue;
        if (!choice.empty() && choice != name) return {};
        choice = name;
    }
    return {choice, {}};
}

std::optional<TestTitle> next_test_title(std::string_view& remaining) {
    static const re2::RE2 label(
        R"rx((?m)^[ \t]*((?:it|test|scenario|specify)\s*\()[ \t]*(?:"([^"\n]+)"|'([^'\n]+)'))rx");
    re2::StringPiece call, quoted, single;
    if (!re2::RE2::FindAndConsume(&remaining, label, &call, &quoted, &single)) return {};
    return TestTitle{call, quoted.empty() ? single : quoted};
}

} // namespace shin::context
