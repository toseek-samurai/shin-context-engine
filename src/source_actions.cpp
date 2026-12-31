#include "source_actions.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "context_internal.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>

namespace shin::context {
// A declaration of a maximum is not the operation enforcing it. Require
// a size comparison in code, ignoring labels and commented examples.
std::string size_guard_operand(std::string_view text) {
    if (text.find_first_of("<>") == text.npos) return {};
    static const re2::RE2 guard(
        R"((?i)\b(?:size|length|count|bytes)\b(?:\s*\([^()\n]*\))?\s*(?:[<>]=?)\s*(\w+))");
    const auto code = source_code_only(text);
    std::string_view rest(code), bound, selected;
    while (re2::RE2::FindAndConsume(&rest, guard, &bound)) {
        if (bound.size() > 80) continue;
        const auto lower = to_lower(std::string(bound));
        if (lower != "limit" && !lower.ends_with("_limit") && !lower.starts_with("limit_") &&
            !bound.ends_with("Limit")) continue;
        if (!selected.empty() && selected != bound) return {};
        selected = bound;
    }
    return std::string(selected);
}

// An unresolved client family may appear as a package or a type on the
// same line as the requested invocation. This is an excerpt hint only.
bool family_call_site(std::string_view text, std::string_view prefix, std::string_view verb) {
    if (prefix.empty() || verb.empty() || text.find(verb) == text.npos) return false;
    static const re2::RE2 token(R"(\b([a-zA-Z_$][\w$]*))");
    static const re2::RE2 call(R"(\.[ \t]*([a-zA-Z_$][\w$]*)[ \t]*\()");
    const auto code = source_code_only(text);
    std::string_view rest(code);
    while (!rest.empty()) {
        const auto line = rest.substr(0, rest.find('\n'));
        rest.remove_prefix(std::min(rest.size(), line.size() + 1));
        auto calls = line;
        std::string_view name;
        while (re2::RE2::FindAndConsume(&calls, call, &name)) {
            if (name != verb) continue;
            auto words = line.substr(0, name.data() - line.data());
            std::string_view word;
            while (re2::RE2::FindAndConsume(&words, token, &word)) {
                if (word.size() < prefix.size()) continue;
                if (word.size() > prefix.size() && !is_ascii_upper(word[prefix.size()]) &&
                    !is_ascii_digit(word[prefix.size()])) continue;
                if (std::equal(prefix.begin(), prefix.end(), word.begin(),
                    [](char expected, unsigned char c) { return ascii_lower(c) == expected; })) return true;
            }
        }
    }
    return false;
}

// Keep the objects of coordinated verbs distinct. A trailing list of
// contexts still participates in lexical matching but is not another verb.
void SourceActions::prepare(const SourcePassageQuery& words, std::string_view question) {
    if (question.find_first_of("/\\_`#\"'") != question.npos) return;
    static const re2::RE2 qualified(R"(::|\w\.\w)");
    if (re2::RE2::PartialMatch(question, qualified)) {
        // A single Type.member may support a lexical result in that
        // file only. Never slide the result to a different method.
        static const re2::RE2 target(R"(\b([A-Z]\w{1,127})\.([A-Za-z]\w{0,127})\b)");
        auto suffix = question;
        std::string_view owner, name;
        if (!re2::RE2::FindAndConsume(&suffix, target, &owner, &name) ||
            re2::RE2::PartialMatch(suffix, qualified) || suffix.starts_with('.') ||
            re2::RE2::PartialMatch(question.substr(0, owner.data() - question.data()), qualified)) return;
        type = owner;
        member = name;
    }
    static const re2::RE2 verb(
        R"((?i)\b(?:(choose|select|pick|determine|resolve)s?|(preserve|retain|keep|seriali[sz]e|encode|export|write|store|persist|emit|send)s?)\b)");
    static const re2::RE2 end(R"((?i)\b(?:when|while|for|before|after|during|using|via|into|with)\b|[,;?])");
    static const re2::RE2 passive(R"((?i)\b(?:is|are)\s+(.+?)\s+(?:seriali[sz]ed|encoded|exported|written|stored|persisted)\b)");
    auto rest = question;
    std::string_view decision, transfer, written;
    const auto operand_terms = [&words](std::string_view object) {
        return words.word_bits(object) & ~words.word_bits("its their these those this our they");
    };
    while (re2::RE2::FindAndConsume(&rest, verb, &decision, &transfer)) {
        auto object = rest;
        re2::StringPiece stop;
        // A conjunction may join two operands of the same action.
        for (const auto* delimiter : {&end, &verb})
            if (delimiter->Match(object, 0, object.size(), re2::RE2::UNANCHORED, &stop, 1))
                object = object.substr(0, stop.data() - object.data());
        if (!decision.empty() && !select) select = operand_terms(object);
        if (!transfer.empty() && !write) {
            written = object;
            write = operand_terms(object);
        }
    }
    if (!write && re2::RE2::PartialMatch(question, passive, &written)) write = operand_terms(written);
    if (!active()) return;
    // Keep an original mixed-case spelling as one exact key as well as
    // its split stems. Protocol constants often use uniform case.
    static const re2::RE2 compound(R"(\b([A-Z][A-Za-z0-9]*[a-z][A-Z][A-Za-z0-9]*)\b)");
    std::string_view token;
    while (re2::RE2::FindAndConsume(&question, compound, &token)) {
        const auto terms = words.word_bits(token) & (select | write);
        if (terms) compounds.emplace_back(to_lower(std::string(token)), terms);
    }
    if (scoped() || !write || !select) return;
    // A serialization clause can be buried by a long list of use cases.
    // Search for the requested operands together with field setters. Use
    // the original qualifier only for a reference back to the first object.
    static const re2::RE2 identifier(R"(\b([a-zA-Z][a-zA-Z0-9]{1,47})\b)");
    auto input = written;
    std::vector<std::string> names;
    while (re2::RE2::FindAndConsume(&input, identifier, &token)) {
        if (words.word_bits(token) & write) append_unique_string(names, to_lower(std::string(token)));
    }
    if (names.empty() || names.size() > SourceConcepts::max_groups) return;
    for (const auto& name : names) {
        if (!lookup.empty()) lookup += " OR ";
        lookup += "\"" + name + "\"";
    }
    lookup = "(" + lookup + ") AND (\"put\" OR \"set\" OR \"emplace\" OR \"insert\")";
    if (compounds.size() == 1 && (compounds[0].second & select) &&
        (mentions_identifier(written, "its") || mentions_identifier(written, "their")))
        lookup += " AND \"" + compounds[0].first + "\"";
}

ActionEvidence SourceActions::inspect(const SourcePassageQuery& words, std::string_view text,
                                      std::string_view code, std::uint64_t terms) const {
    ActionEvidence result{terms};
    const auto key_bits = [&](std::string_view key) {
        for (const auto& [lower, bits] : compounds)
            if (key.size() == lower.size() && std::equal(key.begin(), key.end(), lower.begin(),
                [](unsigned char c, char expected) { return ascii_lower(c) == expected; })) return bits;
        const auto bits = words.word_bits(key);
        // A single shared suffix in a longer property name cannot
        // independently identify a requested field.
        if (std::has_single_bit(bits) && (key.find_first_of("_.-") != key.npos ||
            std::adjacent_find(key.begin(), key.end(), [](auto a, auto b) {
                return is_ascii_lower(a) && is_ascii_upper(b);
            }) != key.end())) return std::uint64_t{0};
        return bits;
    };
    // Only use a literal next to real code at the same byte offsets.
    // A label in prose, a read or a comparison cannot satisfy a write.
    const auto original = text;
    const auto visible = [&](std::string_view part) {
        return code.substr(part.data() - original.data(), part.size()) == part;
    };
    if (select && (terms & select)) {
        static const re2::RE2 selector(R"(\b(?:switch|when|match)\b\s*[(\w]|\bcase\s|\s\?\s+[^?:;]+\s:\s)");
        if (re2::RE2::PartialMatch(code, selector)) result.choices |= terms & select;
    }
    if (text.find_first_of("\"'") == text.npos) return result;
    std::string_view key, marker, value;
    if (select) {
        static const re2::RE2 branch(R"rx((^|\bcase)\s*["']([\w.-]{1,96})["']\s*(->|=>|:)\s*([\w$]+))rx");
        std::string_view prefix;
        if (re2::RE2::PartialMatch(text, branch, &prefix, &key, &marker, &value) &&
            (prefix.empty() ? marker != ":" : visible(prefix)) && visible(marker) && visible(value))
            result.choices |= (key_bits(key) | terms) & select;
    }
    if (write) {
        static const re2::RE2 field(
            R"rx((\b(?:put|set|add|emplace|insert)\s*\(|[\w$]+\s*\[)\s*["']([\w.-]{1,96})["']\s*(,|\]\s*=)\s*([A-Za-z_$][\w$]*))rx");
        std::string_view target;
        while (re2::RE2::FindAndConsume(&text, field, &target, &key, &marker, &value)) {
            if (!visible(target) || !visible(marker) || !visible(value)) continue;
            const auto field_terms = key_bits(key) & (select | write);
            result.fields |= field_terms;
            result.operands |= field_terms & terms;
        }
    }
    return result;
}

SourceActions::Scores SourceActions::score(const ActionEvidence& evidence, std::uint64_t owner) const {
    if (!evidence.choices && !evidence.fields) return {};
    const auto topics = evidence.terms | evidence.choices | evidence.fields;
    const auto anchors = topics | owner;
    // A field and its same-line operand can be the only requested word
    // inside a short serializer. Require a separate matching file topic.
    if (std::popcount(topics) < 2 || std::popcount(anchors) < 3) {
        if ((evidence.operands & write) && (owner & ~evidence.fields)) return {0, 1};
        return {};
    }
    const auto support = std::popcount(anchors & (select | write)) + std::popcount(owner);
    const auto fields = std::popcount(evidence.fields);
    const bool decision = evidence.choices && (std::popcount(anchors & select) >= 2 || std::has_single_bit(select));
    return {decision ? 4 * std::popcount(evidence.choices) + support : 0,
            fields && ((evidence.fields & write) || fields >= 2) ? 4 * fields + support : 0};
}

SourceActions::Scores SourceActions::passage(const SourcePassageQuery& words, std::string_view path,
                                            std::string_view text) const {
    if (scoped()) return {}; // A partition can start halfway through a signature.
    // Cheap negative filter only. The same spelling inside a comment is
    // still rejected by the masked line checks below.
    static const re2::RE2 possible(R"rx(\b(?:switch|when|match|case)\b|\s\?\s|["']\s*(?:->|=>)|[(\[]\s*["'])rx");
    if (!re2::RE2::PartialMatch(text, possible)) return {};
    const auto name = path.substr(path.rfind('/') + 1);
    const auto code = source_code_only(text);
    const auto owner = words.word_bits(name.substr(0, name.rfind('.')));
    ActionEvidence evidence;
    for (std::size_t begin = 0; begin < code.size();) {
        const auto newline = code.find('\n', begin);
        const auto end = newline == code.npos ? code.size() : newline + 1;
        const auto line = std::string_view(code).substr(begin, end - begin);
        if (line.size() <= 720)
            evidence.include(inspect(words, text.substr(begin, line.size()), line, words.word_bits(line)));
        begin = end;
    }
    return score(evidence, owner);
}
} // namespace shin::context
