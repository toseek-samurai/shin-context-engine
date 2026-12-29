#include "source_passage.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_query_terms.h"
#include "source_syntax.h"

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
    static const re2::RE2 condition(
        R"((?i:\b(?:(?:check|compar|validat|enforc|filter|skip|exceed|bound|limit|budget|quota|threshold|maximum)\w*|mark(?:s|ed|ing)?|cap(?:s|ped|ping)?)\b))");
    static const re2::RE2 when(R"((?i)^\s*(?:please\s+)?when\b)");
    predicate_question = guard_question || re2::RE2::PartialMatch(question, condition) ||
        re2::RE2::PartialMatch(question, when);
    if (predicate_question) limit_terms = terms("limit maximum cap budget quota threshold bound").groups;
    static const re2::RE2 bounded(R"((?i)\b(?:too many|(?:enforc\w*|exceed\w*)\b[^?]{0,96}\b(?:budget|limit|cap|threshold))\b)");
    static const re2::RE2 absent(R"((?i)\b(?:no|zero|none|empty|last|final)\b)");
    static const re2::RE2 cleanup(R"((?i)\b(?:clean\w* up|tear\w* down)\b)");
    static const re2::RE2 duplicate(R"((?i)\b(?:already exists|repeated)\b)");
    static const re2::RE2 counted(R"((?i)\b(?:counted|counting)\b)");
    static const re2::RE2 clause(R"((?i)^(.+?)\s+(?:(after|before|during|while)|unless|when|once)\s+)");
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
    re2::StringPiece lead, connector;
    const bool split = re2::RE2::PartialMatch(question, clause, &lead, &connector);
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
    // A temporal clause describes context. In "when" and "unless"
    // clauses the condition itself can be the object of the question.
    main_terms = !connector.empty() ? head : ~std::uint32_t{0};
    // A request for a check can describe the successful operation even
    // when that verb never occurs in the code. Do not expand file search.
    static const re2::RE2 refusal(R"((?i)\b(?:guard|prevent|reject|invalid|refus)\w*\b)");
    static const re2::RE2 contrast(R"((?i)\b(?:without|instead|rather|except|versus|after|once)\b)");
    // Normalize once, including noun forms whose Porter stems differ.
    enum Action { create, reset, change, existing, count };
    static const auto effects = [this] {
        std::map<std::string, Action, std::less<>> table;
        const auto add = [&](Action action, std::string_view text) {
            for (const auto& word : tokenize(text)) table.emplace(word.stem, action);
        };
        add(create, "create creation construct instantiate");
        add(reset, "reset reinitialize reinitialise");
        add(change, "modify change update");
        add(existing, "existing same");
        return table;
    }();
    std::array<std::uint64_t, count> mentions{};
    for (const auto& [word, bit] : words)
        if (const auto it = effects.find(word); it != effects.end()) mentions[it->second] |= std::uint64_t{1} << bit;
    const auto update = mentions[reset] | (mentions[existing] ? mentions[change] : 0);
    if (bool(mentions[create]) != bool(update) &&
        (!selected || selected->form == Form::reset || selected->form == Form::comparison) &&
        (predicate_question || re2::RE2::PartialMatch(question, refusal)) &&
        !re2::RE2::PartialMatch(question, negated) && !re2::RE2::PartialMatch(question, contrast)) {
        goal.effect = update ? GuardEffect::write_input : GuardEffect::return_new;
        goal.actions = mentions[create] | update;
        if (goal.effect == GuardEffect::write_input) {
            // A modifier belongs to its adjacent noun. Do not give every
            // field a vote because the question mentions an existing object.
            static const re2::RE2 modifier(
                R"((?i)\b(?:(current|existing|same)|another|different|replacement)\s+([a-z]{2,48})\b)");
            std::string_view rest = question, current, noun;
            if (re2::RE2::FindAndConsume(&rest, modifier, &current, &noun) &&
                !re2::RE2::PartialMatch(rest, modifier)) {
                goal.operand = word_bits(noun);
                goal.member = !current.empty();
            }
        }
    }
    remaining_limit = limit_terms && words.contains("remain");
    if (predicate_question) prepare_guard_lookup(question);
    if (!selected) return;
    statement_cue = selected;
    // Generic equality evidence must never reverse an explicit comparison,
    // an absence check or a requested mutation.
    if (selected->form != Form::bound) predicate_question = false;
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

void SourcePassageQuery::prepare_guard_lookup(std::string_view question) {
    // A quantified noun can be the suffix of a bound in code. Keep the
    // phrase narrow and require the subject to recur in the actual test.
    static const re2::RE2 quantity(
        R"((?i)\b(?:(?:number|count|quantity|amount)\s+of|(?:cap|limit|bound)\s+on)\s+([a-z]{3,40})(?:\s+([a-z]{3,40}))?\b)");
    std::string_view first, second;
    if (limit_terms && re2::RE2::PartialMatch(question, quantity, &first, &second)) {
        for (auto name : {first, second}) {
            if (name.empty()) continue;
            const auto subject = terms(name).exact & main_terms & ~limit_terms;
            if (!subject) continue;
            count_subject |= subject;
            if (!count_expression.empty()) count_expression += " OR ";
            count_expression += "\"max " + std::string(name) + "\" OR \"" + std::string(name) + " limit\"";
        }
    }
    // Endpoint words often appear as compact local names. Their suffix
    // has to come from the current source, not a guessed abbreviation.
    if (!count_subject) {
        for (const auto& [a, b] : {std::pair{"start", "end"}, {"begin", "end"}, {"lower", "upper"},
                                  {"first", "last"}, {"left", "right"}}) {
            if (!words.contains(a) || !words.contains(b)) continue;
            if (!range_start.empty()) { range_start = range_end = {}; break; }
            range_start = a;
            range_end = b;
        }
    }
}

// An empty expression means no evidence here. Conflicting suffixes
// invalidate the probe even if a different passage suggests one of them.
std::optional<std::string> SourcePassageQuery::guard_lookup(std::string_view inspected) const {
    if (!seeks_guard()) return {};
    if (count_subject) return "\"if\" AND (" + count_expression + ")";
    if (range_start.empty() || inspected.find(range_start) == inspected.npos ||
        inspected.find(range_end) == inspected.npos) return std::string{};
    static const re2::RE2 token(R"(\b([a-z]{5,48})\b)");
    const auto masked = source_code_only(inspected);
    std::string_view rest(masked), name;
    std::string_view first;
    while (re2::RE2::FindAndConsume(&rest, token, &name)) {
        if (!name.starts_with(range_start) || name.size() < range_start.size() + 2) continue;
        const auto other = std::string(range_end) + std::string(name.substr(range_start.size()));
        if (!mentions_identifier(masked, other)) continue;
        if (!first.empty() && first != name) return {};
        first = name;
    }
    if (first.empty()) return std::string{};
    return "\"if\" AND \"" + std::string(first) + "\" AND \"" + std::string(range_end) +
           std::string(first.substr(range_start.size())) + "\"";
}

bool SourcePassageQuery::count_comparison(std::string_view condition) const {
    static const re2::RE2 comparison(
        R"(^\s*if\s*\(\s*(\w+(?:\.(?:size|length|count)\(\))?)\s*>=?\s*(\w+)\s*\)$)");
    std::string_view value, bound;
    if (!re2::RE2::FullMatch(condition, comparison, &value, &bound)) return false;
    const auto units = terms(bound);
    const auto subject = units.exact & count_subject;
    if (!(units.groups & limit_terms) || !subject) return false;
    static const re2::RE2 measure(R"((?i)total|count|size|length|number)");
    return re2::RE2::FullMatch(value, measure) || (terms(value).exact & subject);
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
        R"([ \t]*(?:(?:const[ \t]+)?[a-zA-Z_][\w:]*&?[ \t]+)?([a-zA-Z_$][\w$]*)[ \t]*=[ \t]*([^=;{}\s][^;{}\n]*);?)");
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

// Updating a recorded extreme and clamping a value compare the same
// operands. The assignment in the first statement tells them apart.
struct BoundUpdate {
    std::string_view clamped;
    bool tracks_extreme = false;
};
BoundUpdate bound_update(std::string_view code) {
    static const re2::RE2 assignment(
        R"(^\s*if\s*\(\s*(?:\(\w+\)\s*)?([\w.]+(?:->[\w.]+)*)\s*[<>]=?\s*([\w:]+)\s*\)\s*\{?)"
        R"(\s*([\w.]+(?:->[\w.]+)*)\s*=\s*(?:\(\w+\)\s*)?([\w.:]+(?:->[\w.]+)*)\s*;)");
    std::string_view value, bound, target, assigned;
    if (!re2::RE2::PartialMatch(code, assignment, &value, &bound, &target, &assigned) || value == bound) return {};
    if (value == target && bound == assigned) return {value, false};
    return {{}, bound == target && value == assigned};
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
        bool clamp = false;
        if (statement_cue->form == Form::comparison && (operands & limit_terms)) {
            const auto value = bound_update(code.substr(begin, 512)).clamped;
            // A count such as nitems needs independent nearby evidence
            // for "items". An unrelated maximum in the same scope cannot win.
            clamp = !value.empty() && (objects ||
                (value.starts_with('n') && value.size() >= 5 &&
                 (terms(value.substr(1)).exact & local.exact & statement_arguments)));
        }
        const unsigned score = 2 * (std::popcount(left.exact & objects) + std::popcount(right.exact & objects)) +
                               std::popcount(objects) + std::popcount(support) +
                               3 * std::popcount(owner.exact & statement_arguments) + 3 * guarded + 4 * clamp;
        best = std::max(best, score);
    }
    return best;
}

bool SourcePassageQuery::seeks_guard() const {
    if (!main_terms) return false;
    if (!statement_cue) return predicate_question;
    using Form = StatementCue::Form;
    return statement_cue->form == Form::comparison ||
           (statement_cue->form == Form::bound && predicate_question);
}

bool SourcePassageQuery::allows_comparison(std::string_view condition) const {
    if (!statement_cue || statement_cue->form != StatementCue::Form::comparison) return true;
    // An operator in another clause cannot establish the requested direction.
    return condition.find("||") == condition.npos && condition.find("&&") == condition.npos &&
           re2::RE2::PartialMatch(condition, statement_cue->code);
}

// Keep the operands inside the condition. A one-line action after the
// closing parenthesis can refer to a completely different object.
std::string_view source_if_header(std::string_view line) {
    static const re2::RE2 start(R"(^\s*(?:}\s*)?(?:else\s+)?if\s*\()");
    auto rest = line;
    if (!re2::RE2::Consume(&rest, start)) return {};
    int depth = 1;
    for (std::size_t i = line.size() - rest.size(); i < line.size(); ++i) {
        if (line[i] == '(') ++depth;
        if (line[i] == ')' && --depth == 0) return line.substr(0, i + 1);
    }
    return {};
}

namespace {
// Lowercase compounds have no tokenizer boundary. Only infer a split
// when opposite operands share a suffix and both prefixes are question
// words. A third, literal word in the condition must corroborate them.
std::uint32_t paired_operands(const SourceConcepts& plan, std::string_view line) {
    static const re2::RE2 pair(R"(\b([a-z]{5,48})\s*(?:[<>]=?|[=!]=)\s*([a-z]{5,48})\b)");
    std::string_view lhs, rhs;
    if (!re2::RE2::PartialMatch(line, pair, &lhs, &rhs) || lhs == rhs) return 0;
    std::uint32_t match = 0;
    for (int suffix = 1; lhs.size() > 3 && rhs.size() > 3 && lhs.back() == rhs.back(); ++suffix) {
        lhs.remove_suffix(1);
        rhs.remove_suffix(1);
        if (suffix < 2) continue;
        SourceConcepts::Support prefixes;
        plan.count(lhs, prefixes);
        plan.count(rhs, prefixes);
        if (std::popcount(prefixes.exact) != 2) continue;
        if (match) return 0;
        match = prefixes.exact;
    }
    return match;
}
}

void BranchProbes::consider(std::string_view path, std::size_t offset, int strength) {
    if (strength <= 0 || strength < best) return;
    if (strength > best) {
        best = strength;
        sites.clear();
        overflow = false;
    }
    if (overflow) return;
    if (sites.size() == limit) {
        overflow = true;
        sites.clear();
        return;
    }
    sites.push_back({std::string(path), offset});
}

// A shortened identifier can support one original stem, never vote for
// multiple alternatives. Keep these votes out of BM25 and exact names.
SourcePassageQuery::BranchTerms SourcePassageQuery::branch_terms(std::string_view code) const {
    BranchTerms result;
    tokenizer.each(split_case(code), [&](std::string_view stem, auto, auto) {
        if (const auto word = words.find(stem); word != words.end()) {
            result.direct |= std::uint64_t{1} << word->second;
            return;
        }
        result.complete = false;
        if (stem.size() < 4 || stem.find_first_not_of("abcdefghijklmnopqrstuvwxyz") != stem.npos) return;
        const auto match = words.lower_bound(stem);
        if (match == words.end() || !match->first.starts_with(stem)) return;
        const auto next = std::next(match);
        if (next == words.end() || !next->first.starts_with(stem))
            result.short_names |= std::uint64_t{1} << match->second;
    });
    return result;
}

int SourcePassageQuery::BranchEvidence::strength() const {
    // An abbreviation needs corroboration in a declaration. It cannot
    // displace a literal operand on its own.
    if (!operands.direct && (!clamp || std::popcount(operands.all()) < 2)) return 0;
    const auto score = std::popcount(operands.direct) + bound + clamp + updates_operand + uses_operand;
    return score >= 2 ? score : 0;
}

SourcePassageQuery::BranchEvidence SourcePassageQuery::branch_evidence(std::string_view statement) const {
    const auto header = source_if_header(statement);
    if (header.empty() || header.size() > 512 || !allows_comparison(header)) return {};
    const auto test = header.substr(header.find('('));
    const auto operands = branch_terms(test);
    if (!operands.all()) return {};
    // Recording a new maximum is the reverse of enforcing a limit.
    const auto update = bound_update(statement);
    if (update.tracks_extreme) return {};
    const bool limits = limit_terms || words.contains("overflow");
    static const re2::RE2 boundary(
        R"([^->]>=?\s*(?:[1-9]\d*\b|[A-Z_]+_MAX\b|(?:\w+::)*k?Max[A-Z]\w*|MAX_\w+))");
    static const re2::RE2 below_zero(R"(\b\w+\s*<\s*0\b)");
    const bool bound = (limits && re2::RE2::PartialMatch(test, boundary)) ||
        (re2::RE2::PartialMatch(test, below_zero) && word_bits("negative"));
    // An ordinary presence or nonempty test on the right object does
    // not explain a requested limit. Require evidence on the comparison.
    const bool clamp = limits && !update.clamped.empty() && test.find('<') == test.npos;
    if (limit_terms && !bound && !clamp && !(terms(test).groups & limit_terms)) return {};
    // A matching suffix on another receiver or in a call argument
    // cannot identify the variable modified by the branch.
    static const re2::RE2 operand(R"(^\(\s*([a-zA-Z_]\w*)\s*(?:<=?|>=?|==|!=))");
    static const re2::RE2 mutation(R"(^\s*\{?\s*([a-zA-Z_]\w*)\s*[-+*/%]=)");
    std::string_view target, left;
    const auto action = statement.substr(header.size());
    const bool local = re2::RE2::PartialMatch(test, operand, &left);
    const bool updates = local && re2::RE2::PartialMatch(action, mutation, &target) && left == target;
    // A guarded operation can use the checked count without changing it.
    // Require a direct assignment and the same local as the first input.
    // Only the callee can supply the operation, never a nested expression.
    static const re2::RE2 call(
        R"(^\s*\{?\s*[\w.]+(?:->[\w.]+)*\s*=\s*([a-zA-Z_]\w*\s*\()\s*(\w+)\s*(?:[,)*/]|[+-]\s*[\w(]))");
    std::string_view callee;
    const bool uses = local && behavior && re2::RE2::PartialMatch(action, call, &callee, &target) &&
        left == target && specific_behaviors(behavior & call_behavior(callee));
    return {operands, bound, clamp, updates, uses};
}

// The rank concerns a single predicate and its immediate context. Many
// weak mentions in one file cannot outvote two operands used together.
SourcePassageQuery::Predicate SourcePassageQuery::predicate_score(
        std::string_view text, std::string_view path, PredicateScope scope,
        BranchProbes* probes, std::size_t base) const {
    static const re2::RE2 comparison(R"((?:==|!=|>=|<=|[ \t][<>][ \t]))");
    static const re2::RE2 threshold(
        R"((?:\b(?:size|count|length)\b(?:\(\))?\s*[<>]=?\s*\d+\b|[<>]=?\s*(?:(?i:k?max|limit|cap)(?:_|\b|[A-Z])|\w+(?:Limit|Max|Cap|Budget)\b)))");
    static const re2::RE2 constant(R"([<>]=?\s*[A-Z_]+_MAX_\w+)");
    static const re2::RE2 remainder(R"([<>]=?\s*\w+\s*-\s*[a-zA-Z_])");
    static const re2::RE2 consequence(R"(^\s*(?:throw\b|throw_\w+|raise\b|return\b|[\w.]+\.(?:add|insert|emplace)\b))");
    static const re2::RE2 label(R"rx((?:[=!]==?\s*|\.(?:at|get|contains|value)\(\s*)"([a-zA-Z_][\w.-]{1,80})")rx");
    static const re2::RE2 property(R"rx(\w+\.(?:at|get|value)\(\s*"([a-zA-Z_][\w.-]{1,80})"\s*\))rx");
    const bool guard = scope != PredicateScope::passage;
    if (guard ? (!seeks_guard() || text.find("if") == text.npos) : !predicate_question) return {};
    if (!re2::RE2::PartialMatch(text, comparison)) return {};
    const auto masked = source_code_only(text);
    const std::string_view code = masked;
    const auto close = code.find("*/"), open = code.find("/*");
    const auto owner = terms(guard ? path : path.substr(path.rfind('/') + 1)).groups;
    Predicate best;
    for (std::size_t pos = 0; pos < code.size();) {
        const auto begin = pos;
        const auto end = std::min(code.find('\n', begin), code.size());
        pos = end + 1;
        const auto raw = code.substr(begin, end - begin);
        auto line = raw.substr(0, raw.find_first_of(";#"));
        if (end > open || (close != code.npos && begin <= close) ||
            line.size() > 512 || !re2::RE2::PartialMatch(line, comparison)) continue;
        if (guard) {
            line = source_if_header(line);
            if (!re2::RE2::PartialMatch(line, comparison)) continue;
            if (!allows_comparison(line)) continue;
            if (probes) {
                const auto at = begin + line.find("if");
                probes->consider(path, base + at, branch_evidence(code.substr(at, 640)).strength());
            }
            if (scope == PredicateScope::branches_only) continue;
        }
        auto support = terms(guard ? line.substr(line.find('(') + 1) : line);
        if (guard && !support.exact && !range_start.empty() &&
            (paired_operands(plan, line) & main_terms) && parameter_pair(code.substr(0, begin), line)) {
            const Predicate paired{{2, 0, 0, 0}, begin, false, true, true};
            if (paired.priority() > best.priority()) best = paired;
            else if (paired.priority() == best.priority()) best.tied = true;
            continue;
        }
        // A short unit on an operand can corroborate other literal
        // words. Never expand a query or a file name with these aliases.
        if (guard && support.exact && !(support.groups & main_terms)) {
            static const re2::RE2 unit(R"((?i)(?:^|[^a-z0-9])(mem|len|buf|idx|pos)(?:$|[^a-z0-9]))");
            std::string_view short_name;
            if (re2::RE2::PartialMatch(line, unit, &short_name)) {
                const auto name = to_lower(std::string(short_name));
                const auto full = name == "mem" ? "memory" : name == "len" ? "length" :
                                  name == "buf" ? "buffer" : name == "idx" ? "index" : "position";
                support.groups |= terms(full).exact;
            }
        }
        bool specific = false;
        if (guard && support.exact) {
            const auto pair = paired_operands(plan, line);
            if (support.exact & ~pair) {
                support.groups |= pair;
                specific = pair && !range_start.empty() && (pair & main_terms) &&
                           pair == (terms(range_start).exact | terms(range_end).exact);
            }
            if (support.exact & count_subject) specific = count_comparison(line);
        }
        if (!guard && support.groups && begin) {
            // A guarded local can carry the name of the field read directly
            // above it. Ignore unrelated locals, comments and string bodies.
            const auto init = argument_initializer(code.substr(0, begin), line);
            std::string_view field;
            if (!init.empty() && re2::RE2::FullMatch(text.substr(init.data() - code.data(), init.size()),
                                                    property, &field)) {
                const auto name = terms(field);
                support.groups |= name.groups;
                support.exact |= name.exact;
            }
        }
        // Admit literal operands of comparisons and property lookups only
        // when the corresponding operator is outside a string or comment.
        const auto source = text.substr(begin, line.size());
        std::string_view tail = source, key;
        std::uint32_t labels = 0;
        while (re2::RE2::FindAndConsume(&tail, label, &key)) {
            const auto op = source.find_last_of("=(", static_cast<std::size_t>(key.data() - source.data()));
            if (op == source.npos || line[op] != source[op]) continue;
            const auto field = terms(key);
            if (guard && !field.exact) continue;
            labels |= field.exact;
            support.groups |= field.groups;
            support.exact |= field.exact;
        }
        const bool limited = limit_terms && (re2::RE2::PartialMatch(line, threshold) ||
                                              ((guard || remaining_limit) && re2::RE2::PartialMatch(line, constant)));
        const bool remaining = remaining_limit && limited && re2::RE2::PartialMatch(line, remainder);
        const auto update = guard && limited ? bound_update(code.substr(begin, 512)) : BoundUpdate{};
        if (update.tracks_extreme && word_bits("reject refuse prevent deny stop enforce")) continue;
        if (!update.clamped.empty() && !(support.groups & ~limit_terms)) {
            // A compact count such as nitems is evidence only when the
            // assignment clamps that same counter and its subject is local.
            const auto value = update.clamped;
            if (value.size() >= 5 && value.starts_with('n')) {
                const auto left = begin - std::min(begin, std::size_t{160});
                const auto nearby = terms(code.substr(left, end - left + 160));
                const auto subject = terms(value.substr(1)).exact & nearby.exact & ~limit_terms;
                support.groups |= subject;
                support.exact |= subject;
            }
        }
        const auto operands = support.groups;
        if (!operands || (guard && !(operands & main_terms))) continue;
        if (limited) support.groups |= limit_terms;
        const int direct = std::popcount(support.exact);
        // The immediately guarded failure can explain what was compared.
        // It cannot nominate an unrelated condition or a later branch.
        const bool next_line = guard ? raw.find_first_not_of(" \t{\r", line.size()) == raw.npos :
                                      raw.size() == line.size();
        if (pos < code.size() && next_line && mentions_identifier(line, "if")) {
            const auto size = std::min(code.find('\n', pos) - pos, std::size_t{240});
            const auto action = code.substr(pos, size);
            if (re2::RE2::PartialMatch(action, consequence)) {
                auto diagnostic = text.substr(pos, action.size());
                diagnostic = diagnostic.substr(0, std::min(diagnostic.find("//"), diagnostic.find("/*")));
                const auto reason = terms(diagnostic);
                support.groups |= reason.groups;
                support.exact |= reason.exact;
            }
        }
        if (!support.anchored()) continue;
        const auto left = begin - std::min(begin, std::size_t{160});
        const auto nearby = terms(code.substr(left, end - left + 160)).groups;
        const bool named_value = labels && (operands & ~labels);
        // The failing action and numeric shape support the comparison at
        // half the weight of words found on the operands themselves.
        const int coverage = std::popcount(operands) + std::popcount(support.groups);
        Predicate rank{{remaining ? 2 : int(limited), coverage, std::popcount(support.groups),
                               direct + std::popcount(support.exact) +
                               std::popcount((nearby | owner) & ~operands) + named_value}, begin};
        if (guard) {
            // For a supplementary check, prefer a comparison that names
            // its operands together over a test of two unrelated facts.
            const bool single = line.find("||") == line.npos && line.find("&&") == line.npos;
            rank.strength = {std::popcount((operands | owner) & main_terms),
                             remaining ? 3 : limited && (operands & limit_terms) ? 2 :
                                 (limited || (operands & limit_terms)),
                             single, rank.strength.back()};
            rank.specific = specific;
        }
        if (rank.priority() > best.priority()) best = rank;
        else if (rank.priority() == best.priority()) best.tied = true;
    }
    return best;
}
} // namespace shin::context
