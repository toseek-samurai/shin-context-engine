#include "source_passage.h"
#include "source_evidence.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>

namespace shin::context {

// Verbs can be expressed by punctuation in source. The capture identifies
// the operation. Rank its operands independently of the name of the API.
struct StatementCue {
    std::string_view verbs;
    re2::RE2 code;
    enum class Form { operand, counter, space, comparison, guard, cleanup, reset, absence, bound };
    Form form = Form::operand;
    const re2::RE2* phrase = nullptr;
};

void SourcePassageQuery::prepare_statement(std::string_view question,
                                            const std::vector<SourceConcepts::Word>& vocabulary) {
    using Form = StatementCue::Form;
    static const re2::RE2 bounded(R"((?i)\b(?:too many|(?:enforc\w*|exceed\w*)\b[^?]{0,96}\b(?:budget|limit|cap|threshold))\b)");
    static const re2::RE2 absent(R"((?i)\b(?:no|zero|none|empty|last|final)\b)");
    static const re2::RE2 cleanup(R"((?i)\b(?:clean\w* up|tear\w* down)\b)");
    static const re2::RE2 duplicate(R"((?i)\b(?:already exists|repeated)\b)");
    static const re2::RE2 counted(R"((?i)\b(?:counted|counting)\b)");
    static const re2::RE2 clause(R"((?i)^(.+?)\s+(?:after|before|during|while|unless|when|once)\s+)");
    // These are conditions, not actions. A stated primary operation
    // always takes precedence over a secondary condition.
    static const re2::RE2 empty_case(R"((?i)\b(?:empty|zero)\b)");
    static const re2::RE2 negated(R"((?i)\b(?:not|non|never|isn[’']?t|nonzero|nonempty)\b)");
    static const re2::RE2 limit_binding(R"((?i)\b(?:limit|cap|quota|budget|bound)\b)");
    static const StatementCue absence{
        "", R"((?:\w|\)|\])[ \t]*(={2,3}[ \t]*0\b|\.(?:empty|isEmpty)\([ \t]*\)))", Form::absence};
    static const StatementCue bound{
        "", R"((?:\w|\])[ \t]*(=)[ \t]*[a-zA-Z_$])", Form::bound};
    static const StatementCue cues[] = {
        {"increment increase bump tally advance",
         R"((?m)(?:^|[;{}])[ \t]*(?:[\w.>\-]+(?:\(\))?[ \t]*)?(\+\+|\+=|fetch_add\(|incrementAndGet\(|getAndIncrement\())", Form::counter, &counted},
        {"decrement decrease",
         R"((?m)(?:^|[;{}])[ \t]*(?:[\w.>\-]+(?:\(\))?[ \t]*)?(--|-=|fetch_sub\(|decrementAndGet\(|getAndDecrement\())", Form::counter},
        {"blank mask redact", R"((?:\]|\w)[ \t]*(=))", Form::space},
        {"duplicate uniqueness", R"(\b((?:insert|emplace|try_emplace)[ \t]*\([^\n;]*\)[ \t]*\.second|putIfAbsent|tryAdd)\b)", Form::guard, &duplicate},
        {"cleanup teardown dispose destroy", R"((?i)\b(cleanup|teardown|dispose|release|close|destroy)[ \t]*(?:\?\.)?\()", Form::cleanup, &cleanup},
        {"remove delete erase unregister", R"((?i)\b(delete|remove|erase|discard|unregister|removeListener|removeEventListener)[ \t]*\()"},
        {"exceed greater larger newer later longer maximum", R"((?:\w|\)|\])[ \t]*(>=?)[ \t]*[\w(])", Form::comparison, &bounded},
        {"less smaller older earlier shorter minimum", R"((?:\w|\)|\])[ \t]*(<=?)[ \t]*[\w(])", Form::comparison},
        {"clamp", R"(\b(clamp|clampToRange)[ \t]*\()"},
        {"swap exchange", R"(\b(swap|exchange)[ \t]*\()"},
        {"clear reset", R"((?i)(\b(?:clear|reset)[ \t]*\(|=[ \t]*(?:0|false|null|nullptr|undefined)\b))", Form::reset}
    };
    // Classify the stems already computed by the passage tokenizer. Inflected
    // forms of a single action vote together. Keep noun uses of "count" out
    // of the verb lexicon, especially for questions about a count limit.
    static const auto actions = [this] {
        std::map<std::string, const StatementCue*, std::less<>> table;
        for (const auto& cue : cues)
            for (const auto& word : tokenize(cue.verbs)) table.emplace(word.stem, &cue);
        return table;
    }();
    // A subordinate clause may explain when to act. Its verb cannot by
    // itself nominate a different operation. Keep its terms for local support.
    re2::StringPiece lead;
    const bool split = re2::RE2::PartialMatch(question, clause, &lead);
    const auto main = split ? lead : question;
    const auto head = split ? terms(main).groups : ~std::uint32_t{0};
    const StatementCue* selected = nullptr;
    std::uint32_t arguments = 0;
    for (const auto& word : vocabulary) {
        SourceConcepts::Support role;
        plan.count(word.stem, role);
        if (!(role.groups & head)) continue;
        const auto found = actions.find(word.stem);
        if (found == actions.end()) {
            arguments |= role.groups;
            continue;
        }
        if (selected && selected != found->second) return;
        selected = found->second;
    }
    for (const auto& cue : cues) {
        if (!cue.phrase) continue;
        // A threshold can itself be the requested condition, including
        // after "when". A later cleanup or mutation cannot take over.
        const auto phrase = !selected && cue.form == Form::comparison ? question : main;
        if (!re2::RE2::PartialMatch(phrase, *cue.phrase)) continue;
        if (selected && selected != &cue) return;
        selected = &cue;
    }
    if (!selected && !re2::RE2::PartialMatch(question, negated)) {
        if (re2::RE2::PartialMatch(question, empty_case)) selected = &absence;
        else if (re2::RE2::PartialMatch(question, limit_binding)) selected = &bound;
        if (selected) arguments = terms(question).groups;
    }
    if (!selected) return;
    statement_cue = selected;
    if (selected == &bound)
        bound_names = terms("limit cap quota budget bound").exact;
    if (statement_cue->form == Form::counter) {
        // The unit being counted is more discriminating than "total" or
        // "count". The latter still contribute to ordinary lexical support.
        const auto measure = terms("number count counter total amount quantity");
        arguments &= ~measure.groups;
    }
    statement_arguments = arguments;
    if (split && selected->form == Form::comparison)
        statement_arguments |= terms(question).groups & ~head;
    absence_condition = re2::RE2::PartialMatch(question, absent);
}

namespace {
// An adjacent initializer can explain an argument. Only consider a bare
// local name in the same block. This does not add an alias or a graph edge.
std::string_view argument_initializer(std::string_view prefix, std::string_view operands) {
    const auto last = prefix.find_last_not_of(" \t\r\n");
    if (last == prefix.npos) return {};
    const auto start = prefix.rfind('\n', last) + 1;
    const auto line = prefix.substr(start, last + 1 - start);
    if (line.find('=') == line.npos) return {};
    static const re2::RE2 binding(
        R"([ \t]*(?:(?:const[ \t]+)?[a-zA-Z_][\w:]*[ \t]+)?([a-zA-Z_$][\w$]*)[ \t]*=[ \t]*([^=;{}\s][^;{}\n]*);?)");
    re2::StringPiece name, value;
    if (!re2::RE2::FullMatch(line, binding, &name, &value)) return {};
    static const re2::RE2 identifier(R"(([a-zA-Z_$][\w$]*))");
    re2::StringPiece tail = operands, token;
    while (re2::RE2::FindAndConsume(&tail, identifier, &token)) {
        if (token != name) continue;
        const auto at = static_cast<std::size_t>(token.data() - operands.data());
        const auto prev = operands.substr(0, at).find_last_not_of(" \t");
        const auto next = tail.find_first_not_of(" \t");
        if (prev != operands.npos && std::string_view(".:>#").find(operands[prev]) != operands.npos) continue;
        if (next == tail.npos || tail[next] != '(') return value;
    }
    return {};
}

// Look at the immediately enclosing guard, never at an unrelated earlier
// branch. Test for an absence predicate only if the question asks for one.
bool guarded_by_absence(std::string_view prefix) {
    static const re2::RE2 guard(R"(\bif\s*\(\s*([^{};!&|]+|!\s*[^{};!&|]+)\)\s*\{?\s*$)");
    static const re2::RE2 absence(
        R"((?i)(?:[\w.>\-]+(?:\(\))?\s*={2,3}\s*(?:0|null|nullptr|false|undefined)|(?:[\w.>\-]+\.)?(?:empty|isEmpty)\(\)|!\s*(?:[\w.>\-]+\.)?(?:has\w+|any|size|length)\(\))\s*)");
    re2::StringPiece condition;
    return re2::RE2::PartialMatch(prefix, guard, &condition) && re2::RE2::FullMatch(condition, absence);
}
}

bool SourcePassageQuery::local_condition() const {
    using Form = StatementCue::Form;
    return statement_cue && (statement_cue->form == Form::absence || statement_cue->form == Form::bound);
}

unsigned SourcePassageQuery::statement_score(
        std::string_view text, std::string_view path, std::string_view preceding) const {
    using Form = StatementCue::Form;
    if (!statement_cue) return 0;
    if (statement_cue->form == Form::space && text.find("' '") == text.npos && text.find("\" \"") == text.npos)
        return 0;
    if (!re2::RE2::PartialMatch(text, statement_cue->code)) return 0;
    const auto masked = source_code_only(text);
    const auto code = std::string_view(masked);
    // A partition can begin or end inside a block comment. Matched
    // comment delimiters were already masked by source_code_only.
    const auto comment_end = code.find("*/");
    const auto comment_start = code.find("/*");
    const auto owner = terms(path.substr(path.rfind('/') + 1));
    unsigned best = 0;
    re2::StringPiece rest = code, op;
    while (re2::RE2::FindAndConsume(&rest, statement_cue->code, &op)) {
        if (op.empty()) continue;
        const auto pos = static_cast<std::size_t>(op.data() - code.data());
        const auto end = pos + op.size();
        if (pos >= comment_start || (comment_end != code.npos && pos < comment_end)) continue;
        if (statement_cue->form == Form::reset && op.front() == '=') {
            if (!pos || std::string_view("!=<>+-*/%&|^").find(code[pos-1]) != code.npos) continue;
            const auto next = code.find_first_not_of(" \t", end);
            if (next != code.npos && std::string_view(";\r\n}").find(code[next]) == code.npos) continue;
        }
        if (statement_cue->form == Form::space) {
            const auto value = text.find_first_not_of(" \t", end);
            if (value == text.npos || (text.substr(value, 3) != "' '" && text.substr(value, 3) != "\" \"")) continue;
        }
        // A neighbouring statement or the loop condition in a for header
        // must not supply operands for an unrelated update.
        const auto begin = code.find_last_of("\n;{}", pos) + 1;
        const auto stop = std::min(code.size(), code.find_first_of("\n;{}", end));
        // Score a statement at most once, even on dense generated lines.
        rest = code.substr(stop);
        const auto head = code.find_first_not_of(" \t", begin);
        if (head > pos || code[head] == '*') continue;
        // Template arguments and casts can also contain a pair of angle
        // brackets. Keep them out of comparison evidence.
        if (statement_cue->form == Form::comparison &&
            ((op == "<" && code.substr(end, stop - end).find('>') != code.npos) ||
             (op == ">" && code.substr(begin, pos - begin).find('<') != code.npos))) continue;
        if (statement_cue->form == Form::absence) {
            // A negated guard or a comparison with an expression
            // cannot establish an empty case.
            if (code.substr(begin, pos - begin).find('!') != code.npos) continue;
            const auto suffix = code.find_first_not_of(" \t", end);
            if (suffix < stop && std::string_view(")&|?:,").find(code[suffix]) == code.npos) continue;
        }
        const auto left = terms(code.substr(begin, pos - begin));
        const auto right = terms(code.substr(end, stop - end));
        auto operands = left.groups | right.groups;
        if (statement_cue->form == Form::bound) {
            // Initializers that call a constructor or helper do not by
            // themselves show a limit being passed to a setting.
            static const re2::RE2 binding(R"([ \t]*[a-zA-Z_$][\w$]*(?:(?:\.|->)[a-zA-Z_$][\w$]*)*[ \t]*)");
            if (!left.exact || !right.exact || std::popcount(operands & statement_arguments) < 2 ||
                !re2::RE2::FullMatch(code.substr(end, stop - end), binding) ||
                !(right.exact & bound_names)) continue;
        }
        std::uint32_t adjacent = 0;
        if (statement_cue->form == Form::absence) {
            operands = left.groups;
            if (!(operands & statement_arguments)) {
                // At a partition boundary the adjacent initializer may
                // be in the previously inspected source range.
                const auto prefix = code.substr(0, begin);
                const auto previous = !preceding.empty() && prefix.find_first_not_of(" \t\r\n") == prefix.npos
                    ? source_code_only(preceding) : std::string{};
                const auto value = argument_initializer(previous.empty() ? prefix : std::string_view(previous),
                                                        code.substr(begin, pos - begin));
                if (!value.empty()) {
                    operands |= terms(value).exact;
                    if (!previous.empty()) {
                        const auto width = std::min(previous.size(), std::size_t{384});
                        adjacent = terms(std::string_view(previous).substr(previous.size() - width)).exact;
                    }
                }
            }
            if (!(operands & statement_arguments)) continue;
        }
        if (!(operands & statement_arguments) && begin &&
            (statement_cue->form == Form::operand || statement_cue->form == Form::comparison)) {
            const auto args = statement_cue->form == Form::comparison ? begin : end;
            const auto value = argument_initializer(code.substr(0, begin), code.substr(args, stop - args));
            if (!value.empty()) operands |= terms(value).exact & statement_arguments;
        }
        if (!operands && (statement_cue->form == Form::operand || statement_cue->form == Form::counter ||
            statement_cue->form == Form::comparison || statement_cue->form == Form::reset))
            continue;
        const auto start = begin - std::min(begin, std::size_t{384});
        const auto local = terms(code.substr(start, std::min(code.size(), stop + 96) - start));
        const auto support = local.groups | owner.groups | adjacent;
        if (!(local.exact | adjacent) || std::popcount(support) < 2) continue;
        // Matching the receiver and the argument is stronger than a nearby
        // heading. Count each spelling family once per side of the operation.
        const bool guarded = absence_condition && guarded_by_absence(code.substr(start, begin - start));
        const auto objects = operands & statement_arguments;
        const unsigned score = 2 * (std::popcount(left.exact & objects) + std::popcount(right.exact & objects)) +
                               std::popcount(objects) + std::popcount(support) +
                               3 * std::popcount(owner.exact & statement_arguments) + 3 * guarded;
        best = std::max(best, score);
    }
    return best;
}
} // namespace shin::context
