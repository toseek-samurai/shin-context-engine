#include "source_implementation.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"
#include "source_syntax.h"
#include "source_terminology.h"

#include <algorithm>
#include <bit>
#include <compare>
#include <limits>
#include <re2/re2.h>
#include <set>
#include <tuple>

namespace shin::context {
namespace {
constexpr std::size_t prefix_bytes = 4096;
constexpr std::size_t detail_bytes = 640;
constexpr std::size_t detail_lines = 24;

int description_support(const SourcePassageQuery& query, std::string_view text) {
    const auto exact = std::popcount(query.terms(text).exact);
    return exact >= 3 && static_cast<std::size_t>(2 * exact) >= query.concepts().size() ? exact : 0;
}

struct Window {
    std::size_t begin, end;
    bool intersects(Window other) const { return begin < other.end && other.begin < end; }
};

Window range(const Json& row) {
    return {row.at("byte_start").get<std::size_t>(), row.at("byte_end").get<std::size_t>()};
}

bool verified_function(const FactRow& fact) {
    return fact.range_origin == "syntax" && fact.verification_level == "source-observed" &&
        fact.status == "active" && fact.source.starts_with("source-fact:") &&
        (fact.record_type.ends_with("-function") || fact.record_type.ends_with("-method")) &&
        fact.start_line >= 1 && fact.start_line <= fact.line && fact.line <= fact.end_line &&
        !fact.symbol_name.empty() && !fact.span_hash.empty();
}

std::optional<SourceTerminology::Declaration> function_at(const RuntimeOptions& options, const std::string& path,
        int line, std::string_view name, std::size_t& remaining) {
    if (!remaining) return {};
    const auto facts = probe_fact_lines(options, path, line, line, remaining);
    if (!facts.complete) { remaining = 0; return {}; }
    remaining -= facts.facts.size();
    if (facts.facts.empty() || facts.facts.size() > 2) return {};
    const auto owner = std::find_if(facts.facts.begin(), facts.facts.end(), verified_function);
    if (owner == facts.facts.end() || owner->symbol_name != name || owner->start_line != line) return {};
    const auto& fact = *owner;
    // A PascalCase function may also carry a component role. Both facts
    // consume budget. Only identical syntax evidence names one definition.
    if (facts.facts.size() == 2) {
        const auto& role = owner == facts.facts.begin() ? facts.facts.back() : facts.facts.front();
        if (!role.record_type.ends_with("-component") || role.source != fact.source ||
            role.status != fact.status || role.verification_level != fact.verification_level ||
            role.range_origin != fact.range_origin || role.symbol_name != fact.symbol_name ||
            role.start_line != fact.start_line || role.end_line != fact.end_line ||
            role.span_hash != fact.span_hash) return {};
    }
    return SourceTerminology::Declaration{fact.symbol_name, fact.span_hash, fact.start_line, fact.end_line};
}

// All views borrow one already verified source. The glossary is
// only a locator. Every emitted byte has a new, contiguous source binding.
struct Excerpts {
    const SourcePassageQuery& query;
    const Json& bodies;
    std::string_view text;
    const std::vector<std::size_t>& offsets;
    const Json& lead;
    bool focused, secondary;
    const std::string& path = lead.at("path").get_ref<const std::string&>();
    Window selected = range(lead);

    std::size_t line(std::size_t at) const {
        return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), at) - offsets.begin());
    }
    std::size_t stop(std::size_t n) const { return n < offsets.size() ? offsets[n] : text.size(); }
    bool occupied(Window span) const {
        return std::any_of(bodies.begin(), bodies.end(), [&](const Json& row) {
            return row.at("path") == path && span.intersects(range(row));
        });
    }
    std::optional<Json> excerpt(std::string_view name, std::size_t first, std::size_t last) const {
        if (!first || last < first || last > offsets.size()) return {};
        const auto start = offsets[first - 1], end = stop(last);
        if (end - start > 1024 || occupied({start, end})) return {};
        const auto bytes = text.substr(start, end - start);
        if (bytes.find_first_not_of(" \t\r\n") == bytes.npos) return {};
        return Json{{"path", path}, {"source_content_hash", lead.at("source_content_hash")},
                    {"span_hash", fnv1a64(bytes)}, {"byte_start", start}, {"byte_end", end},
                    {"start_line", first}, {"end_line", last}, {"target_symbol", name},
                    {"range_origin", "implementation-detail"}};
    }

    std::optional<Json> portion(std::size_t base, std::string_view name, const PythonLead& info, bool header) const {
        const auto at = base + (header ? info.header : info.statement);
        const auto finish = base + (header ? info.doc_begin : info.statement_end);
        const auto first = line(at);
        auto last = first - 1;
        while (last < offsets.size() && last < first + detail_lines - 1 && stop(last) < finish &&
               stop(last + 1) - offsets[first - 1] <= detail_bytes && !occupied({stop(last), stop(last + 1)}))
            ++last;
        if (stop(last) <= at || (header && stop(last) < base + info.name_end)) return {};
        return excerpt(name, first, last);
    }

    // Only text actually present in the selected excerpt can identify a
    // docstring. Never fill the gap between two noncontiguous excerpts.
    ImplementationDetails described(std::size_t base, std::string_view name, const PythonLead& info) const {
        if (!info.doc_end || !info.statement) return {};
        const auto left = std::max(selected.begin, base + info.doc_begin);
        const auto right = std::min(selected.end, base + info.doc_end);
        if (left >= right) return {};
        const auto description = text.substr(left, right - left);
        if (!query.matches_description(description)) return {};
        const bool strong = focused && description_support(query, description);
        if (secondary && !strong) return {};
        const bool header = !occupied({base + info.header, base + info.name_end});
        ImplementationDetails result{portion(base, name, info, header), {}};
        if (header && result.primary && strong) result.companion = portion(base, name, info, false);
        return result;
    }

    // Fast path for an opening quote in view. Only the immediately
    // enclosing declaration can own this literal.
    ImplementationDetails at_docstring(const SourceTerminology& glossary) const {
        const auto hit = text.substr(selected.begin, selected.end - selected.begin);
        for (std::size_t pos = 0; pos < hit.size();) {
            pos = hit.find_first_not_of(" \t\r\n", pos);
            if (pos == hit.npos) break;
            const auto marker = pos + (std::string_view("uUrR").find(hit[pos]) != hit.npos);
            if (marker < hit.size() && (hit[marker] == '\'' || hit[marker] == '"')) {
                const auto at = static_cast<int>(line(selected.begin + pos));
                const auto owners = glossary.overlapping(path, std::max(1, at - 24), at, true);
                if (owners.empty() || (owners.size() > 1 && owners[owners.size()-2].first == owners.back().first))
                    return {};
                const auto& owner = owners.back();
                const auto base = offsets.at(static_cast<std::size_t>(owner.first - 1));
                const auto info = python_lead(text.substr(base, prefix_bytes), owner.name, detail_bytes);
                if (base + info.doc_begin != selected.begin + pos) return {};
                return described(base, owner.name, info);
            }
            const auto next = hit.find('\n', pos);
            if (next == hit.npos) break;
            pos = next + 1;
        }
        return {};
    }

    // A single missing part must fit in full. Require a name and direct
    // evidence inside the intersection, or a corroborated Python description.
    std::optional<Json> completion(const SourceTerminology::Declaration& fact, Window span,
                                   const PythonLead& info) const {
        const auto owner = text.substr(span.begin, span.end - span.begin);
        if (owner.size() > prefix_bytes) return {};
        auto first = static_cast<std::size_t>(fact.start_line);
        auto last = static_cast<std::size_t>(fact.end_line);
        if (info.statement) first = line(span.begin + info.statement);
        const auto all = query.terms(owner);
        if (!all.anchored()) return {};
        const bool named = query.terms(fact.symbol_name).exact != 0;
        if (info.doc_end && query.matches_description(owner.substr(info.doc_begin, info.doc_end - info.doc_begin))) {
            const auto start = offsets[first - 1];
            if (!named && !query.terms(source_code_only(text.substr(start, span.end - start))).exact) return {};
        } else {
            const auto left = std::max(span.begin, selected.begin), right = std::min(span.end, selected.end);
            if (!named || 2u * std::popcount(all.exact) < query.concepts().size() ||
                !query.terms(text.substr(left, right - left)).exact) return {};
        }
        if (span.end > selected.end) {
            const auto start = offsets[first - 1];
            if (start < selected.begin || (start < selected.end && text[selected.end - 1] != '\n')) return {};
            first = std::max(first, lead.at("end_line").get<std::size_t>() + 1);
        } else {
            if (!selected.begin || text[selected.begin - 1] != '\n') return {};
            last = lead.at("start_line").get<std::size_t>() - 1;
        }
        return excerpt(fact.symbol_name, first, last);
    }
};

// The ordering is lexicographic. Repeating a word cannot buy a
// more specific match or outweigh an explicitly requested label.
struct DecisionRank {
    bool literal, sets_limit, bound;
    int condition;
    int new_terms, operands;
    bool equality, property;
    int effects;
    bool conditional, returns;
    auto operator<=>(const DecisionRank&) const = default;
    auto priority() const { return std::tie(literal, sets_limit, bound); }
};

struct DecisionLine {
    DecisionRank rank;
    std::size_t line;
    std::uint64_t terms;
    bool extra_property;
};

struct DecisionEvidence {
    const SourcePassageQuery& words;
    std::string_view question;
    std::uint64_t limits, shown;
    bool comparing, named, rejecting;

    std::optional<DecisionLine> rank(std::size_t line, std::string_view source, std::string_view part,
                                     std::string_view next, std::uint64_t subjects) const {
        static const re2::RE2 numeric(R"(\b(?:size|length|count)\b(?:\(\))?\s*(?:==|>=|>|<=|<)\s*[1-9][0-9]*\b)");
        static const re2::RE2 flag(R"(\b([a-zA-Z_]\w*)\s*=\s*(?:true|false)\b)");
        static const re2::RE2 decision(R"(\b(?:return|throw|if|unless|case)\b|==|!=|>=|<=|\?)");
        static const re2::RE2 member_call(R"((?:\.|->)[a-zA-Z_$]\w*\s*$)");
        static const re2::RE2 key(R"rx([({,]\s*"([a-zA-Z_][\w.-]{1,95})")rx");
        const bool branch = re2::RE2::PartialMatch(part, decision);
        const bool bound = named && limits && re2::RE2::PartialMatch(part, numeric);
        if (!branch && !bound && part.find(',') == part.npos) return {};
        auto terms = words.word_bits(part) & ~subjects;
        if (!named && (std::popcount(terms) < 3 ||
            (part.find("==") == part.npos && part.find("!=") == part.npos &&
             part.find(">=") == part.npos && part.find("<=") == part.npos))) return {};
        const auto operands = terms;
        const bool equality = comparing && (part.find("==") != part.npos || part.find("!=") != part.npos);
        // A quoted property can vote only when the opener belongs to
        // code. A comment or a string containing an example cannot vote.
        std::string_view rest = source, label;
        bool literal = false, property = false;
        while (re2::RE2::FindAndConsume(&rest, key, &label)) {
            const auto pos = source.find_last_of("({,", static_cast<std::size_t>(label.data() - source.data()));
            if (part[pos] != source[pos]) continue;
            // Ignore diagnostic sentences and codes passed to a free
            // function unless the question spells out that exact label.
            const bool quoted = mentions_identifier(question, label);
            if (!quoted && (part[pos] != '(' || !re2::RE2::PartialMatch(part.substr(0, pos), member_call))) continue;
            const auto bits = words.word_bits(label) & ~subjects;
            terms |= bits;
            property |= bits != 0;
            literal |= quoted && label.find_first_of("-_.") != label.npos;
        }
        if (!bound && !literal && (!branch || !terms)) return {};
        // Conditions often continue across a line break. Count the
        // consequence once, without treating it as a second anchor.
        const auto effect = words.word_bits(next) & ~subjects & ~terms;
        std::string_view assigned;
        const bool sets_limit = limits && branch &&
            (re2::RE2::PartialMatch(part, flag, &assigned) || re2::RE2::PartialMatch(next, flag, &assigned)) &&
            (words.word_bits(assigned) & limits);
        if (!terms && !literal && !sets_limit && !(effect & limits)) return {};
        return DecisionLine{{literal, sets_limit, bound, 0, std::popcount(terms & ~shown),
                            std::popcount(operands), equality, property, std::popcount(effect),
                            part.find('?') != part.npos, mentions_identifier(part, "return")},
                            line, terms, property && operands != terms};
    }

    // Only parse a competing set within a single verified owner. Never
    // charge a syntax tree to a single match or to an ordinary name lookup.
    void distinguish(std::vector<DecisionLine>& choices, const Excerpts& file, std::size_t base,
                     std::string_view span, std::string_view code, std::uint64_t subjects) const {
        static const re2::RE2 check(R"((?i:\b(?:check|reject|validat|prevent|enforc|guard|refus|den[yi]|filter|skip|condition|avoid)\w*\b))");
        if (!named || choices.size() < 2 ||
            (!limits && !comparing && !re2::RE2::PartialMatch(question, check))) return;
        const auto guards = declaration_guards(span, file.path);
        auto guard = guards.begin();
        for (auto& choice : choices) {
            const auto begin = file.offsets[choice.line - 1] - base;
            while (guard != guards.end() && guard->end <= begin) ++guard;
            if (guard == guards.end()) break;
            if (!choice.terms || guard->begin >= file.stop(choice.line) - base) continue;
            auto& score = choice.rank;
            score.condition = 1;
            if (comparing) {
                if (score.equality) score.condition += 1 + choice.extra_property;
            } else if (rejecting && guard->action_end - guard->begin <= detail_bytes) {
                // An exit controlled by multiple directly requested operands
                // outweighs one new word in a later helper invocation.
                const auto predicate = code.substr(guard->begin, guard->end - guard->begin);
                static const re2::RE2 refusal(R"(^\s*(?:return\s+(?:false|nullptr|null|NULL|None)\b|throw\b|raise\b))");
                const auto action = code.substr(guard->action_begin, guard->action_end - guard->action_begin);
                if (guard->comparisons && std::popcount(words.word_bits(predicate) & ~subjects) >= 2 &&
                    re2::RE2::PartialMatch(action, refusal))
                    ++score.condition;
                // Only a failure directly attached to this guard may lend
                // words from its diagnostic to a rejection question.
                static const re2::RE2 failure(R"(^\s*(?:throw\b|throw_\w+|raise\b))");
                if (!re2::RE2::PartialMatch(action, failure)) continue;
                auto diagnostic = span.substr(guard->action_begin, action.size());
                diagnostic = diagnostic.substr(0, std::min(diagnostic.find("//"), diagnostic.find("/*")));
                if (words.word_bits(diagnostic) & ~choice.terms & ~subjects) ++score.condition;
            }
        }
    }
};

} // namespace

// The leading window may end just after a second named method starts.
// Words only nominate a pair. Require a complete syntax tree and an exact,
// non-overlapping invocation within the visible declaration.
std::optional<Json> named_invocation(const SourcePassageQuery& words, std::string_view question,
        const Json& bodies, const Json& lead, const std::string& text, DecisionBudget& budget,
        JavaInvocations::Binding binding) {
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if (!path.ends_with(".java") || question.size() > 512 || text.size() > budget.bytes ||
        !budget.probes || lead.at("state") != "complete" || !source_implementation_candidate(path)) return {};
    const auto stem = std::string_view(path).substr(path.rfind('/') + 1);
    const auto type = stem.substr(0, stem.size() - 5);
    if (type.empty() || !mentions_identifier(question, type)) return {};
    const auto& shown = lead.at("text").get_ref<const std::string&>();
    static const re2::RE2 identifier(R"(\b([a-z]\w{1,78}[A-Z_]\w{0,78})\b)");
    re2::StringPiece rest(question), word;
    std::string_view callee;
    while (re2::RE2::FindAndConsume(&rest, identifier, &word)) {
        if (mentions_identifier(shown, word)) continue;
        if (!callee.empty() && callee != word) return {};
        callee = word;
    }
    if (callee.empty()) return {};
    --budget.probes;
    budget.bytes -= text.size();
    if (!mentions_identifier(text, callee)) return {};
    const int first = lead.at("start_line"), last = lead.at("end_line");
    const auto site = JavaInvocations::find(binding, text, type, first, last, callee);
    if (!site || site->first <= last || site->last - site->first >= static_cast<int>(detail_lines) ||
        !mentions_identifier(question, site->method) || !mentions_identifier(shown, site->method)) return {};
    const auto offsets = source_line_offsets(text);
    const Excerpts file{words, bodies, text, offsets, lead, false, false};
    return file.excerpt(site->method, site->first, site->last);
}

static bool named_python_script(std::string_view path, std::string_view question) {
    const auto name = path.substr(path.rfind('/') + 1);
    const auto stem = name.substr(0, name.size() - 3);
    return stem.size() >= 4 && mentions_identifier(question, stem);
}

const std::string* python_operation_file(std::span<const std::string> seeds, std::string_view question,
                                        std::string_view target) {
    if (question.size() > 512) return nullptr;
    const std::string* named = nullptr;
    for (const auto& path : seeds) {
        if (!path.ends_with(".py") || (!target.empty() && path != target) ||
            !named_python_script(path, question)) continue;
        if (named) return nullptr;
        named = &path;
    }
    if (named) return named;
    if (seeds.empty() || !seeds.front().ends_with(".py") || (!target.empty() && target != seeds.front()))
        return nullptr;
    return &seeds.front();
}

std::vector<Json> python_operation_details(const SourcePassageQuery& words, std::string_view question,
        const Json& bodies, const Json& lead, const std::string& text, DecisionBudget& budget, std::size_t slots,
        PythonStepCache::Binding binding) {
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if (!slots || !budget.probes || text.size() > budget.bytes || question.size() > 512 ||
        !path.ends_with(".py") || !source_implementation_candidate(path) || lead.at("state") != "complete" ||
        !(mentions_identifier(question, "and") || mentions_identifier(question, "or") ||
          mentions_identifier(question, "before") || mentions_identifier(question, "then"))) return {};
    --budget.probes;
    budget.bytes -= text.size();
    const auto scopes = PythonStepCache::match(binding, text, budget.records,
        [&](auto code) { return words.word_bits(code); });
    if (scopes.empty()) return {};
    const bool script = named_python_script(path, question);
    const auto first = lead.at("start_line").get<std::size_t>(), last = lead.at("end_line").get<std::size_t>();
    const auto& module = scopes.front();
    const PythonScope* owner = nullptr;
    for (const auto& fn : scopes) {
        if (fn.name.empty()) continue;
        const bool named = mentions_identifier(question, fn.name);
        if (!script && !named) continue;
        const bool visible = fn.first <= last && first <= fn.last;
        const bool called = named && std::any_of(module.steps.begin(), module.steps.end(), [&](const auto& step) {
            return first <= step.first && step.last <= last &&
                std::find(step.direct_calls.begin(), step.direct_calls.end(), fn.name) != step.direct_calls.end();
        });
        if (!visible && !called) continue;
        if (owner) return {};
        owner = &fn;
    }
    if (!owner && !script) return {};
    if (!owner) owner = &module;
    else if (std::count_if(scopes.begin(), scopes.end(), [&](const auto& fn) {
        return fn.name == owner->name;
    }) != 1) return {};

    const auto offsets = source_line_offsets(text);
    const Excerpts file{words, bodies, text, offsets, lead, false, false};
    struct Group { std::size_t first, last; std::uint64_t terms; std::string_view symbol; };
    std::vector<Group> groups;
    std::vector<std::uint64_t> shown;
    std::uint64_t covered = 0;
    const auto observe = [&](const PythonStep& step, std::string_view symbol) {
        const Window span{offsets.at(step.first - 1), file.stop(step.last)};
        if (file.occupied(span)) {
            if (first <= step.first && step.last <= last) {
                shown.push_back(step.terms);
                covered |= step.terms;
            }
            return;
        }
        if (span.end - span.begin > detail_bytes || step.last - step.first >= detail_lines) return;
        if (!groups.empty() && groups.back().symbol == symbol && step.first <= groups.back().last + 1 &&
            step.last - groups.back().first < detail_lines &&
            span.end - offsets[groups.back().first - 1] <= detail_bytes) {
            groups.back().last = step.last;
            groups.back().terms |= step.terms;
        } else groups.push_back({step.first, step.last, step.terms, symbol});
    };
    for (const auto& step : owner->steps) observe(step, owner->name);
    // Several module statements may call the same helper. Locate a distinct
    // requested operation in one interval between calls. It is module evidence
    // only, never part of the helper or proof of a data dependency.
    if (owner != &module && mentions_identifier(question, owner->name)) {
        const PythonStep* best = nullptr;
        int strength = 1;
        bool after_call = false;
        const auto subject = words.word_bits(owner->name);
        for (const auto& step : module.steps) {
            const auto count = std::count(step.direct_calls.begin(), step.direct_calls.end(), owner->name);
            if (count) {
                after_call = count == 1 && step.first > owner->last;
                continue;
            }
            if (!after_call) continue;
            // Reusing the helper's name as an argument cannot distinguish
            // two otherwise identical output operations.
            const int score = std::popcount(step.terms & ~subject);
            if (score == strength) best = nullptr;
            if (score > strength) { strength = score; best = &step; }
        }
        if (best) observe(*best, {});
    }
    // Select new evidence, not every use of a repeated identifier. Never
    // infer a graph edge or combine noncontiguous bytes into a single range.
    std::vector<Json> result;
    while (result.size() < slots) {
        const Group* best = nullptr;
        int score = 0;
        for (const auto& group : groups) {
            if (std::popcount(group.terms) < 2) continue;
            const bool combined = std::popcount(group.terms) >= 3 && std::none_of(shown.begin(), shown.end(),
                [&](auto prior) { return (group.terms & ~prior) == 0; });
            const int gain = 2 * std::popcount(group.terms & ~covered) + combined;
            if (gain > score) { best = &group; score = gain; }
        }
        if (!best) break;
        covered |= best->terms;
        shown.push_back(best->terms);
        auto part = file.excerpt(best->symbol, best->first, best->last);
        if (!part) continue;
        if (best->symbol.empty()) part->erase("target_symbol");
        result.push_back(std::move(*part));
    }
    if (!result.empty() && owner != &module && result.size() < slots &&
        mentions_identifier(question, owner->name) && owner->header_end < owner->last) {
        if (auto header = file.excerpt(owner->name, owner->first, owner->header_end))
            result.push_back(std::move(*header));
    }
    return result;
}

std::optional<DecisionSite> DecisionSite::select(const SourcePreference& preference, std::string_view question,
        const Json& bodies, std::span<const RelatedLink> relations, std::size_t selected) {
    if (!selected || question.size() > 512 || !preference.passages || !preference.owner_index) return {};
    static const re2::RE2 subject(
        R"((?i:\b(?:does|did|can|should|could|would|is)\s+)(?:([A-Za-z_]\w{0,79})(?:::|[.#]))?([A-Za-z_]\w{1,79})\b)");
    static const re2::RE2 prefix(R"(^\s*(?:([A-Za-z_]\w{0,79})(?:::|[.#]))?([A-Za-z_]\w{1,79}):\s+)");
    DecisionSite site;
    if (!re2::RE2::PartialMatch(question, prefix, &site.qualifier, &site.method)) {
        const bool match = re2::RE2::PartialMatch(question, subject, &site.qualifier, &site.method);
        const bool identifier = match && (!site.qualifier.empty() || (is_ascii_lower(site.method.front()) &&
            site.method.find_first_of("_ABCDEFGHIJKLMNOPQRSTUVWXYZ") != site.method.npos));
        if (!identifier) {
            site = {};
            const auto& lead = bodies.front();
            if (!preference.passages->seeks_predicate() || lead.at("range_origin") != "implementation-window")
                return site;
            const auto& path = lead.at("path").get_ref<const std::string&>();
            const int header = lead.at("start_line");
            // A compound name in the leading signature can identify a
            // declaration even when the question uses ordinary words.
            for (const auto& owner : preference.owner_index->overlapping(path, header, header, true)) {
                if (owner.first != header || std::popcount(preference.passages->word_bits(owner.name)) < 2) continue;
                if (site.owner_line) return {};
                site.method = owner.name;
                site.owner_line = header;
                site.inferred = true;
            }
            return site;
        }
    }

    // Only already selected files are eligible. A graph observation must
    // agree on both the target path and declaration start across call sites.
    std::string_view target;
    for (const auto& [edge, incoming] : relations) {
        if (incoming || edge->kind != "source-call" || edge->target != site.method) continue;
        if (edge->status != "resolved" || edge->resolution.range_origin != "syntax-declaration" ||
            edge->target_start_line < 1 || edge->target_end_line < edge->target_start_line ||
            edge->resolved_path.empty()) return {};
        if (!target.empty() && (target != edge->resolved_path || site.owner_line != edge->target_start_line ||
                               site.owner_end != edge->target_end_line)) return {};
        target = edge->resolved_path;
        site.owner_line = edge->target_start_line;
        site.owner_end = edge->target_end_line;
    }
    if (!target.empty() && !preference.target_file.empty() && target != preference.target_file) return {};
    if (target.empty()) target = preference.target_file;
    bool ambiguous = false;
    int best = 0;
    for (std::size_t i = 0; i < selected; ++i) {
        const auto& path = bodies[i].at("path").get_ref<const std::string&>();
        if ((!target.empty() && path != target) || !source_implementation_candidate(path) ||
            !source_program_path(path) || path.ends_with(".py")) continue;
        if (site.owner_line) {
            site.index = i;
            return site;
        }
        // A start without a range can be a prototype. Prefer a known body.
        auto owners = preference.owner_index->overlapping(path, 1, std::numeric_limits<int>::max(), true);
        // A long file can exceed the name-only window through prototypes
        // alone. The smaller range inventory has its own completeness check.
        if (owners.empty())
            owners = preference.owner_index->overlapping(path, 1, std::numeric_limits<int>::max(), false);
        for (const auto& owner : owners) {
            if (owner.name != site.method) continue;
            const int strength = owner.last > owner.first ? 2 : 1;
            if (strength > best) {
                site.index = i;
                ambiguous = false;
                best = strength;
            } else if (strength == best && bodies[site.index].at("path") != path) ambiguous = true;
        }
    }
    if (!best) return {};
    // A qualified member in the original lead can still be verified by
    // its enclosing class. Never choose a tied alternative by file order.
    if (ambiguous) {
        if (site.qualifier.empty()) return {};
        site.index = 0;
    }
    return site;
}

// Keep a declaration at the front. A question about a decision in that
// declaration can have stronger evidence well beyond its opening lines.
std::optional<Json> DecisionSite::excerpt(const RuntimeOptions& options, const SourcePreference& preference,
        std::string_view question, const Json& bodies, const std::string& content, DecisionBudget* shared) const {
    const auto& lead = bodies.at(index);
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if ((!preference.target_file.empty() && preference.target_file != path) ||
        !source_program_path(path) || path.ends_with(".py") || !source_implementation_candidate(path)) return {};
    const auto& origin = lead.at("range_origin");
    const bool partition = origin == "syntax-partition";
    const bool explicit_name = !method.empty();
    if (!explicit_name && origin != "implementation-window" && origin != "named-declaration-window" &&
        !(partition && content.size() <= 24 * 1024)) return {};
    if (std::count_if(bodies.begin(), bodies.end(), [&](const auto& row) { return row.at("path") == path; }) != 1)
        return {};
    const std::string_view text = content;
    const auto offsets = source_line_offsets(content);
    const Excerpts file{*preference.passages, bodies, text, offsets, lead, false, false};
    const auto header = file.lead.at("start_line").get<int>();
    const auto last = file.lead.at("end_line").get<int>();
    static const re2::RE2 limit(R"((?i:\b(?:cap|caps|capped|limits?|bounds?|maximum|threshold|budget|quota)\b))");
    static const re2::RE2 compare(R"((?i:\b(?:compare\w*|match\w*|equal\w*)\b))");
    static const re2::RE2 reject(R"((?i:\b(?:reject|fail|throw|refus|den[yi]|invalid|error)\w*\b))");
    const auto limits = re2::RE2::PartialMatch(question, limit) ?
        file.query.word_bits("cap limit bound maximum threshold budget quota") : 0;
    const bool comparing = re2::RE2::PartialMatch(question, compare);
    // A strong comparison can also locate a helper in an already selected
    // file. Report the helper's own name and never infer a call edge.
    if (partition && !explicit_name && !comparing && !limits) return {};
    DecisionBudget local;
    auto& budget = shared ? *shared : local;
    auto& records = budget.records;
    const bool whole = partition || explicit_name;
    const int from = comparing ? std::max(1, header - 80) : header;
    const auto first_line = owner_line ? owner_line : (whole ? 1 : from);
    const auto last_line = owner_line ? owner_line : (whole ? static_cast<int>(offsets.size()) : last);
    auto declarations = preference.owner_index->declarations(options, file.path, first_line, last_line, records);
    const auto named = [&](const auto& item) {
        if (explicit_name) return method == item.symbol_name && (!owner_line || owner_line == item.start_line) &&
                                  (!owner_end || owner_end == item.end_line);
        return item.start_line == header && mentions_identifier(question, item.symbol_name);
    };
    // The compact glossary may have only a name for a function without
    // behavior flags. The complete, bounded fact probe can supply its span.
    std::optional<GeneratedPathProbe> facts;
    if (inferred && owner_line && qualifier.empty() && declarations.empty()) {
        // An inferred method already has a published start. A whole-file
        // probe could spend the entire budget on unrelated names.
        if (auto verified = function_at(options, file.path, owner_line, method, records))
            declarations.push_back(std::move(*verified));
    } else if (explicit_name && records && std::none_of(declarations.begin(), declarations.end(), named)) {
        facts = probe_generated_path(options, file.path, records);
        records = 0;
        if (!facts->complete) return {};
        for (const auto& fact : facts->facts) {
            if (!named(fact) || !verified_function(fact) || fact.end_line <= fact.start_line) continue;
            declarations.push_back({fact.symbol_name, fact.span_hash, fact.start_line, fact.end_line});
        }
    }
    const auto owners = std::count_if(declarations.begin(), declarations.end(), named);
    if (owners > 1 || (!owners && (explicit_name || (!comparing && !partition)))) return {};
    auto& remaining = budget.bytes;
    std::optional<DecisionRank> best;
    bool tied = false;
    std::size_t anchor = 0, first = 0, through = 0;
    std::string_view owner;
    const DecisionEvidence evidence{file.query, question, limits,
        file.query.word_bits(file.lead.at("text").get_ref<const std::string&>()), comparing, owners != 0,
        re2::RE2::PartialMatch(question, reject)};
    for (const auto& item : declarations) {
        if (owners && !named(item)) continue;
        const auto start = static_cast<std::size_t>(item.start_line);
        const auto stop = static_cast<std::size_t>(item.end_line);
        if (stop > offsets.size() || (item.start_line >= header && item.end_line <= last)) continue;
        const auto base = offsets[start - 1];
        const auto span = text.substr(base, file.stop(stop) - base);
        if (span.size() > remaining) return {};
        remaining -= span.size();
        if (fnv1a64(span) != item.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        const auto code = source_code_only(span);
        if (explicit_name && !qualifier.empty()) {
            const auto name = std::string(qualifier) + "::" + item.symbol_name;
            if (!mentions_identifier(std::string_view(code).substr(0, code.find('{')), name)) {
                if (!facts) {
                    if (!records) return {};
                    facts = probe_generated_path(options, file.path, records);
                    records = 0;
                }
                if (!facts->complete || std::count_if(facts->facts.begin(), facts->facts.end(), [&](const auto& fact) {
                    return fact.symbol_name == qualifier && fact.range_origin == "syntax" &&
                        (fact.record_type.ends_with("-class") || fact.record_type.ends_with("-struct")) &&
                        fact.start_line < item.start_line && item.end_line <= fact.end_line;
                }) != 1) return {};
            }
        }
        const auto subjects = owners ? file.query.word_bits(item.symbol_name) : 0;
        std::vector<DecisionLine> choices;
        for (auto line = start + 1; line <= std::min(stop, start + 159); ++line) {
            const auto begin = offsets[line - 1], end = file.stop(line);
            if (end - begin > detail_bytes || file.selected.intersects({begin, end})) continue;
            const auto part = std::string_view(code).substr(begin - base, end - begin);
            const auto next = line < stop && part.find(';') == part.npos ? std::string_view(code).substr(end - base,
                std::min(detail_bytes, file.stop(line + 1) - end)) : std::string_view{};
            const auto candidate = evidence.rank(line, text.substr(begin, end - begin), part, next, subjects);
            if (!candidate) continue;
            if (!choices.empty()) {
                const auto order = candidate->rank.priority() <=> choices.front().rank.priority();
                if (order < 0) continue;
                if (order > 0) choices.clear();
            }
            choices.push_back(*candidate);
        }
        if (stop - start < 160) evidence.distinguish(choices, file, base, span, code, subjects);
        for (const auto& candidate : choices) {
            const auto& rank = candidate.rank;
            if (best && rank < *best) continue;
            if (best && rank == *best) { tied = true; continue; }
            best = rank;
            tied = false;
            anchor = candidate.line;
            first = start;
            through = stop;
            owner = item.symbol_name;
        }
    }
    if (tied || !anchor || file.occupied({offsets[anchor-1], file.stop(anchor)})) return {};
    // Reserve context on both sides of a multiline condition, without
    // clipping a line or duplicating the selected header.
    auto a = anchor, b = anchor;
    while (a > first && anchor - a < 4 && file.stop(b) - offsets[a - 2] <= detail_bytes / 2 &&
           !file.occupied({offsets[a - 2], offsets[a - 1]})) --a;
    while (b < through && b - a + 1 < detail_lines && file.stop(b + 1) - offsets[a - 1] <= detail_bytes &&
           !file.occupied({file.stop(b), file.stop(b + 1)})) ++b;
    // If the declaration header did not fit, prioritize a whole tail
    // over starting in the middle of its parameter list.
    if (evidence.rejecting && best->condition > 1 && a > first && b < through && through - anchor < detail_lines &&
        file.stop(through) - offsets[anchor - 1] <= detail_bytes &&
        !file.occupied({file.stop(b), file.stop(through)})) {
        b = through;
        while (b - a >= detail_lines || file.stop(b) - offsets[a - 1] > detail_bytes) ++a;
        const auto prefix = source_code_only(file.text.substr(offsets[first - 1],
                                                              offsets[anchor - 1] - offsets[first - 1]));
        const auto open = prefix.find('{');
        if (open != prefix.npos && open >= offsets[a - 1] - offsets[first - 1])
            a = file.line(offsets[first - 1] + open) + 1;
    }
    return file.excerpt(owner, a, b);
}

namespace {
// Cheap vocabulary filter for the syntax probes. It can rule out
// candidates or protect a visible answer, never establish control flow.
int exit_coverage(const SourcePassageQuery& query, std::string_view code, std::uint64_t name) {
    static const re2::RE2 action(R"(^\s*\{?\s*(?:return|throw|raise|continue|break)\b)");
    int result = 0;
    for (auto pos = code.find("if"); pos != code.npos; pos = code.find("if", pos + 2)) {
        const auto window = code.substr(pos, detail_bytes);
        const auto header = source_if_header(window);
        if (header.empty() || !re2::RE2::PartialMatch(window.substr(header.size()), action)) continue;
        const auto operands = query.word_bits(header.substr(header.find('(')));
        if (!operands || !(name & ~operands)) continue;
        result = std::max(result, std::popcount(name | operands));
    }
    return result;
}

struct DeclarationCursor {
    std::size_t previous = std::numeric_limits<std::size_t>::max();
    std::size_t at = 0;
    int line = 1;
    std::optional<std::string_view> read(std::size_t file, std::string_view content,
            const SourceTerminology::Declaration& decl, std::size_t& remaining) {
        // Stop at the relevant lines. Avoid a file-sized line table for
        // the common case of a few candidates deep in a large source.
        if (previous != file) { previous = file; line = 1; at = 0; }
        if (line > decl.start_line) return std::nullopt;
        while (line < decl.start_line) {
            const auto next = content.find('\n', at);
            if (next == content.npos) throw_index_error("source-read-invalid-range", "Declaration outside source.", false);
            at = next + 1;
            ++line;
        }
        const auto window = content.substr(at, remaining);
        std::size_t end = 0;
        for (int n = line; n <= decl.end_line; ++n) {
            const auto next = window.find('\n', end);
            if (next == window.npos) {
                if (at + window.size() < content.size()) return std::nullopt;
                if (n != decl.end_line) throw_index_error("source-read-invalid-range", "Declaration outside source.", false);
                end = window.size();
                break;
            }
            end = next + 1;
        }
        const auto span = window.substr(0, end);
        remaining -= span.size();
        if (fnv1a64(span) != decl.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        return span;
    }
};

struct DecisionSpan {
    std::size_t base;
    int line;
    std::string_view name, span;
};

std::string_view trim_line_ending(std::string_view span) {
    if (span.ends_with('\n')) span.remove_suffix(1);
    if (span.ends_with('\r')) span.remove_suffix(1);
    return span;
}

bool matches_operand(const SourcePassageQuery& query, const SyntaxGuard& guard, std::string_view code) {
    const auto& goal = query.guard_goal();
    bool found = false;
    for (const auto& source : guard.operands) {
        if (!source.end || !(query.word_bits(code.substr(source.begin, source.end - source.begin)) & goal.operand))
            continue;
        if (source.member != goal.member) return false;
        found = true;
    }
    return found;
}

std::optional<Json> decision_excerpt(const DecisionSpan& candidate, const std::string& path,
                                     const Json& bodies, std::size_t begin, std::size_t action_end) {
    const auto lead = std::find_if(bodies.begin(), bodies.end(), [&](const auto& row) {
        return row.at("path") == path && row.at("role") == "selected";
    });
    if (lead == bodies.end()) return {};
    const auto span = candidate.span;
    auto first = span.rfind('\n', begin) + 1;
    auto last = span.find('\n', action_end - 1);
    last = last == span.npos ? span.size() : last + 1;
    const auto overlaps = [&](std::size_t start) {
        const Window window{candidate.base + start, candidate.base + last};
        return std::any_of(bodies.begin(), bodies.end(), [&](const auto& row) {
            return row.at("path") == path && window.intersects(range(row));
        });
    };
    if (last - first > detail_bytes || overlaps(first)) return {};
    if (last <= detail_bytes && !overlaps(0)) first = 0;
    const auto bytes = span.substr(first, last - first);
    const auto start = candidate.line + std::count(span.begin(), span.begin() + first, '\n');
    return Json{{"path", path}, {"source_content_hash", lead->at("source_content_hash")},
        {"byte_start", candidate.base + first}, {"byte_end", candidate.base + last},
        {"start_line", start}, {"end_line", start + std::count(bytes.begin(), bytes.end() - 1, '\n')},
        {"span_hash", fnv1a64(bytes)}, {"target_symbol", candidate.name},
        {"range_origin", "implementation-detail"}};
}

// A complete small function can show what a local like "n" measures.
// A glossary name alone cannot supply its bytes or prove a comparison.
std::optional<Json> short_condition_owner(const RuntimeOptions& options, const SourcePassageQuery& query,
        const Json& bodies, std::span<const DecisionSource> files, const SourceVocabulary::Target& target,
        DecisionBudget& budget) {
    const auto found = std::find_if(files.begin(), files.end(), [&](const auto& file) {
        return file.path == target.path;
    });
    if (found == files.end() || !source_program_path(target.path) || !source_implementation_candidate(target.path) ||
        !budget.records || !budget.probes || !budget.bytes) return {};
    const auto fact = function_at(options, target.path, target.line, target.name, budget.records);
    if (!fact || fact->end_line - fact->start_line >= static_cast<int>(detail_lines)) return {};
    DeclarationCursor cursor;
    const auto span = cursor.read(0, found->text, *fact, budget.bytes);
    if (!span || span->size() > detail_bytes) return {};
    // The next partition can start at the trailing newline of this one.
    // Verify the published range first, then deliver whole lines without
    // the shared separator.
    const auto text = trim_line_ending(*span);
    if (text.empty()) return {};
    const DecisionSpan declaration{cursor.at, fact->start_line, target.name, text};
    auto result = decision_excerpt(declaration, target.path, bodies, 0, text.size());
    if (!result) return {};
    --budget.probes;
    const auto code = source_code_only(text);
    for (const auto& guard : declaration_guards(text, target.path)) {
        if (guard.controls_comparison && query.allows_comparison(
                std::string_view(code).substr(guard.begin, guard.end - guard.begin))) return result;
    }
    return {};
}

// A wrapper may mention a field during setup and return the result of a
// different function. Treat that spelling as a hint, never a call edge.
bool covered_terms(const SourcePassageQuery& query, const Json& bodies, const std::string& path,
                   std::string_view owner, std::uint64_t operands) {
    static const re2::RE2 call(R"(\breturn\s+([a-zA-Z_]\w{0,79})\s*\()");
    std::uint64_t shown = 0;
    for (const auto& body : bodies) {
        if (body.at("path") != path || body.at("role") != "selected") continue;
        const auto visible = source_code_only(body.at("text").get_ref<const std::string&>());
        shown |= query.word_bits(visible);
        std::string_view rest(visible), callee;
        while (re2::RE2::FindAndConsume(&rest, call, &callee))
            if (callee == owner) return false;
    }
    return !(operands & ~shown);
}

// Every eligible function fits within 160 lines. Merge overlapping lookbacks
// before probing so a block of nearby branches pays for each fact just once.
std::optional<std::vector<SourceTerminology::Declaration>> branch_owners(
        const RuntimeOptions& options, const DecisionSource& file,
        std::span<const std::size_t> offsets, std::size_t& remaining) {
    constexpr int max_lines = 160;
    std::vector<int> lines;
    int line = 1;
    std::size_t prior = 0;
    for (const auto offset : offsets) {
        if (offset >= file.text.size()) return {};
        line += static_cast<int>(std::count(file.text.begin() + prior, file.text.begin() + offset, '\n'));
        prior = offset;
        lines.push_back(line);
    }
    std::vector<SourceTerminology::Declaration> owners;
    for (auto first = lines.begin(); first != lines.end();) {
        auto last = first;
        while (last + 1 != lines.end() && last[1] - *last <= max_lines) ++last;
        const auto facts = probe_fact_lines(options, file.path, std::max(1, *first - max_lines + 1), *last, remaining);
        if (!facts.complete) { remaining = 0; return {}; }
        remaining -= facts.facts.size();
        for (const auto& fact : facts.facts) {
            if (!verified_function(fact) || fact.end_line - fact.start_line >= max_lines) continue;
            const auto site = std::lower_bound(first, last + 1, fact.line);
            if (site == last + 1 || *site > fact.end_line) continue;
            if (!owners.empty() && fact.start_line <= owners.back().end_line) return {};
            owners.push_back({fact.symbol_name, fact.span_hash, fact.start_line, fact.end_line});
        }
        first = last + 1;
    }
    return owners;
}
} // namespace

namespace {
// A matching key in an excerpt is just a reason to inspect its owner.
// Recheck the spelling and surrounding code in the complete declaration.
const re2::RE2& quoted_field() {
    static const re2::RE2 key(R"rx([\[{][ \t]*["']([a-zA-Z_$][\w$.-]{2,95})["'][ \t]*[,\]])rx");
    return key;
}

std::optional<Window> missing_field(const SourcePassageQuery& words, const Json& bodies,
                                    const std::string& path, const DecisionSpan& owner) {
    const auto span = owner.span;
    const auto code = source_code_only(span);
    std::uint64_t shown = 0, missing = 0;
    std::size_t anchor = span.npos, assignment = span.npos;
    Window target{};
    for (std::size_t begin = 0, stop; begin < span.size(); begin = stop) {
        const auto end = span.find('\n', begin);
        stop = end == span.npos ? span.size() : end + 1;
        const auto line = span.substr(begin, stop - begin);
        if (line.size() > detail_bytes || line.find_first_of("[{") == line.npos) continue;
        const auto masked = std::string_view(code).substr(begin, line.size());
        const bool visible = std::any_of(bodies.begin(), bodies.end(), [&](const auto& row) {
            return row.at("path") == path && row.at("byte_start") <= owner.base + begin &&
                   row.at("byte_end") >= owner.base + stop;
        });
        const auto write = requested_field_write(words, 0, line, masked);
        if (write) {
            const auto op = begin + masked.rfind('=');
            if (visible) {
                shown |= write;
                anchor = op;
            } else {
                if (missing) return {}; // competing writes
                missing = write;
                assignment = op;
                target = {begin, stop};
            }
        }
        // A literal map initializer can anchor a field already in view.
        // Only an actual assignment can supply the missing statement.
        if (!visible || masked.find('{') == masked.npos) continue;
        std::string_view rest = line, label;
        while (re2::RE2::FindAndConsume(&rest, quoted_field(), &label)) {
            const auto pos = line.find_last_of("[{", static_cast<std::size_t>(label.data() - line.data()));
            if (pos == line.npos || masked[pos] != '{') continue;
            const auto terms = words.word_bits(label);
            if (std::popcount(terms) < 2) continue;
            shown |= terms;
            anchor = begin + pos;
        }
    }
    if (!shown || std::popcount(missing & ~shown) < 2 ||
        !same_field_owner(span, path, anchor, assignment)) return {};
    return target;
}
} // namespace

// Use a spare related slot only. A declaration without glossary behavior
// flags can still contain a write, so consult the bounded syntax records.
std::optional<Json> complementary_field_write(const RuntimeOptions& options, const SourcePreference& preference,
        const Json& bodies, std::span<const DecisionSource> files, DecisionBudget& budget) {
    if (!preference.passages) return {};
    const auto& words = *preference.passages;
    std::optional<Json> result;
    DeclarationCursor cursor;
    for (std::size_t file = 0; file < files.size(); ++file) {
        const auto& [path, text] = files[file];
        if (!source_program_path(path) || !source_implementation_candidate(path)) continue;
        int first = std::numeric_limits<int>::max(), last = 0;
        for (const auto& row : bodies) {
            if (row.at("path") != path) continue;
            first = std::min(first, row.at("start_line").get<int>());
            std::string_view part = row.at("text").get_ref<const std::string&>(), label;
            while (re2::RE2::FindAndConsume(&part, quoted_field(), &label)) {
                if (std::popcount(words.word_bits(label)) < 2) continue;
                last = std::max(last, row.at("end_line").get<int>());
                break;
            }
        }
        if (first > last) continue;
        if (!budget.records || !budget.probes) return {};
        const auto facts = probe_fact_lines(options, path, first, last, budget.records);
        if (!facts.complete) return {};
        budget.records -= facts.facts.size();
        for (const auto& fact : facts.facts) {
            if (!verified_function(fact)) continue;
            if (!budget.probes || !budget.bytes) return {};
            --budget.probes;
            const SourceTerminology::Declaration decl{fact.symbol_name, fact.span_hash, fact.start_line, fact.end_line};
            const auto span = cursor.read(file, text, decl, budget.bytes);
            if (!span) return {};
            const DecisionSpan owner{cursor.at, fact.start_line, fact.symbol_name, *span};
            const auto target = missing_field(words, bodies, path, owner);
            if (!target) continue;
            if (result) return {}; // competing functions
            result = decision_excerpt(owner, path, bodies, target->begin, target->end);
            if (result) (*result)["range_origin"] = "operation-window";
        }
    }
    return result;
}

// Name postings nominate declarations, never a result. A branch must
// explain additional terms inside a complete, verified function body.
// Include visible branches so a weaker hit cannot displace one in view.
DecisionMatch decision_in_functions(const RuntimeOptions& options, const SourcePreference& preference,
        const Json& bodies, std::span<const DecisionSource> files, const SourceTerminology::NameHints& hints,
        DecisionBudget& budget) {
    if (!preference.passages || !preference.owner_index || !preference.declarations.empty() ||
        !preference.target_file.empty() || preference.prefers_files()) return {};
    const auto& query = *preference.passages;
    const auto& goal = query.guard_goal();
    // A requested operation is mandatory for every contender. Keep its
    // words out of the lexical comparison even if the name repeats them.
    const bool focused = goal.actions != 0;
    auto owners = hints.owners;
    const auto key = [](const auto& owner) { return std::tie(owner.file, owner.line, owner.name); };
    std::sort(owners.begin(), owners.end(), [&](const auto& a, const auto& b) { return key(a) < key(b); });
    owners.erase(std::unique(owners.begin(), owners.end(), [&](const auto& a, const auto& b) {
        return key(a) == key(b);
    }), owners.end());

    // Bound the possible branch score using the entire declaration.
    // Parse only contenders, not the first few functions in source order.
    struct Candidate : DecisionSpan {
        std::size_t file;
        int upper;
        std::uint64_t subject;
        std::string code;
    };
    std::vector<Candidate> candidates;
    DeclarationCursor cursor;
    for (const auto& owner : owners) {
        if (owner.file >= files.size()) return {};
        const auto& [path, text] = files[owner.file];
        if (!source_program_path(path) || !source_implementation_candidate(path)) continue;
        if (!budget.records) return {};
        auto declarations = preference.owner_index->declarations(options, path, owner.line, owner.line, budget.records);
        if (declarations.empty() && (owner.file == 0 || focused)) {
            auto verified = function_at(options, path, owner.line, owner.name, budget.records);
            if (!verified || verified->end_line - verified->start_line >= static_cast<int>(detail_lines)) continue;
            declarations.push_back(std::move(*verified));
        }
        if (declarations.size() != 1) continue;
        const auto& decl = declarations.front();
        if (decl.symbol_name != owner.name || decl.end_line <= decl.start_line) continue;
        const auto span = cursor.read(owner.file, text, decl, budget.bytes);
        if (!span) return {};
        const auto body = focused ? trim_line_ending(*span) : *span;
        if (focused && (body.size() > detail_bytes ||
                        decl.end_line - decl.start_line >= static_cast<int>(detail_lines))) continue;
        if (body.find("if") == body.npos) continue;
        const auto subject = query.word_bits(owner.name) & ~goal.actions;
        if (focused && std::popcount(subject) < 2) continue;
        auto code = source_code_only(body);
        if (!mentions_identifier(code, decl.symbol_name)) continue;
        const int upper = std::popcount((query.word_bits(code) | subject) & ~goal.actions);
        if (upper < 3 || !exit_coverage(query, code, subject)) continue;
        candidates.push_back({{cursor.at, decl.start_line, owner.name, body}, owner.file, upper, subject, std::move(code)});
    }

    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.upper > b.upper; });
    std::array<int, 4> best{};
    DecisionMatch winner;
    bool tied = false;
    for (const auto& candidate : candidates) {
        if (candidate.upper < best.front()) break;
        if (!budget.probes) return {};
        --budget.probes;
        const auto& path = files[candidate.file].path;
        const auto name = candidate.subject;
        const std::string_view code(candidate.code);
        const auto guards = declaration_guards(candidate.span, path, focused);
        for (const auto& guard : guards) {
            if (!guard.comparisons || guard.action_end - guard.begin > detail_bytes) continue;
            if (guard.effect != goal.effect) continue;
            const auto test = code.substr(guard.begin, guard.end - guard.begin);
            if (!query.allows_comparison(test)) continue;
            const auto operands = query.word_bits(test) & ~goal.actions;
            if (!operands || !(name & ~operands)) continue;
            if ((operands & goal.operand) && !matches_operand(query, guard, code)) continue;
            const auto action = query.word_bits(code.substr(guard.action_begin, guard.action_end - guard.action_begin));
            auto begin = guard.begin;
            std::uint64_t inputs = 0;
            for (const auto& input : guard.inputs) {
                if (!input.end || guard.action_end - input.begin > detail_bytes) continue;
                const auto extra = query.word_bits(code.substr(input.begin, input.end - input.begin));
                if (!(extra & ~(name | operands | action))) continue;
                inputs |= extra;
                begin = std::min(begin, input.begin);
            }
            const auto coverage = std::popcount((name | operands | action | inputs) & ~goal.actions);
            if (coverage < 3) continue;
            // Repeating the topic from the declaration on a field does
            // not explain another part of the question.
            const std::array rank{coverage, std::popcount(operands & ~name),
                static_cast<int>(guard.comparisons), std::popcount(name)};
            if (rank < best) continue;
            if (rank == best) { tied = true; continue; }
            best = rank;
            tied = false;
            winner = {};
            if (!focused) {
                winner.detail = decision_excerpt(candidate, path, bodies, begin, guard.action_end);
                continue;
            }
            // A selected window may already show the branch but appear
            // too late for compact delivery. Keep its bytes and locator.
            const auto end = candidate.base + candidate.span.size();
            for (std::size_t i = 0; i < bodies.size(); ++i) {
                const auto& row = bodies[i];
                if (row.at("path") == path && row.at("byte_start") <= candidate.base + guard.statement_begin &&
                    row.at("byte_end") >= end) {
                    winner.covered = i;
                    break;
                }
            }
            if (!winner.covered)
                winner.detail = decision_excerpt(candidate, path, bodies, 0, candidate.span.size());
        }
    }
    if ((!winner.detail && !winner.covered) || tied) return {};
    // An already visible signature can lack a published range. Its words
    // normally veto a tie. A verified operation contributes one additional
    // concept and wins a tie with an unconfirmed lexical match.
    for (const auto& body : bodies) {
        if (body.at("range_origin") != "implementation-window") continue;
        const auto code = source_code_only(body.at("text").get_ref<const std::string&>());
        const auto open = code.find('(');
        if (open == code.npos) continue;
        const auto name = query.word_bits(std::string_view(code).substr(0, open));
        if (std::popcount(name) < 2) continue;
        const auto shown = exit_coverage(query, code, name);
        if (focused ? shown > best[0] + 1 : shown >= best[0]) return {};
    }
    return winner;
}

// Search the other way round when a predicate, rather than a function
// name, was in the lexical window. Use only complete published functions.
// A name hit in a neighboring function cannot corroborate this branch.
std::optional<Json> decision_from_branches(const RuntimeOptions& options, const SourcePassageQuery& query,
        const Json& bodies, std::span<const DecisionSource> files, const BranchProbes& hints, DecisionBudget& budget) {
    if (!query.seeks_guard() || hints.overflow || hints.sites.size() > BranchProbes::limit)
        return {};
    if (hints.exact_owner && hints.exact_owner->name == hints.requested_owner && !hints.requested_owner.empty()) {
        if (auto body = short_condition_owner(options, query, bodies, files, *hints.exact_owner, budget)) return body;
    }
    if (hints.sites.empty()) return {};
    // A visible branch competes with unseen alternatives, but if every
    // candidate overlaps existing evidence there is nothing left to add.
    if (std::all_of(hints.sites.begin(), hints.sites.end(), [&](const auto& site) {
        return std::any_of(bodies.begin(), bodies.end(), [&](const auto& body) {
            return body.at("path") == site.path && body.at("byte_start") <= site.offset &&
                   site.offset < body.at("byte_end");
        });
    })) return {};
    std::array<int, 4> best{};
    std::optional<Json> winner;
    bool tied = false;
    DeclarationCursor cursor;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto& [path, text] = files[i];
        std::vector<std::size_t> offsets;
        for (const auto& site : hints.sites)
            if (site.path == path) offsets.push_back(site.offset);
        if (offsets.empty()) continue;
        std::sort(offsets.begin(), offsets.end());
        const auto owners = branch_owners(options, files[i], offsets, budget.records);
        if (!owners) return {};
        for (const auto& owner : *owners) {
            if (!hints.requested_owner.empty() && hints.requested_owner != owner.symbol_name) continue;
            if (!budget.probes) return {};
            const auto span = cursor.read(i, text, owner, budget.bytes);
            if (!span) return {};
            const auto masked = source_code_only(*span);
            const std::string_view code(masked);
            auto header = code.substr(0, code.find_first_of("({"));
            header = header.substr(0, header.find_last_not_of(" \t\r\n") + 1);
            if (!header.ends_with(owner.symbol_name) || !mentions_identifier(header, owner.symbol_name)) continue;
            const auto qualified = header.substr(header.find_last_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:") + 1);
            const auto name = query.branch_terms(qualified);
            const bool whole_name = query.branch_terms(owner.symbol_name).complete;
            --budget.probes;
            for (const auto& guard : declaration_guards(*span, path)) {
                if (!guard.controls_comparison || guard.action_end <= guard.end ||
                    guard.consequence_end - guard.statement_begin > detail_bytes ||
                    !std::binary_search(offsets.begin(), offsets.end(), cursor.at + guard.statement_begin)) continue;
                const auto branch = query.branch_evidence(
                    code.substr(guard.statement_begin, guard.action_end - guard.statement_begin));
                if (branch.strength() != hints.best ||
                    !(guard.ends_in_exit || branch.clamp || branch.updates_operand || branch.uses_operand)) continue;
                const auto& terms = branch.operands;
                const auto direct = name.direct | terms.direct;
                const int coverage = std::popcount(terms.all() | name.all());
                if (!(name.direct & ~terms.all()) || coverage + branch.bound < 3 ||
                    (std::popcount(direct) < 2 && !branch.clamp)) continue;
                const std::array rank{coverage + branch.bound, std::popcount(direct) + whole_name,
                    std::popcount(terms.direct), int(guard.comparisons > 1)};
                if (rank < best) continue;
                if (rank == best) { tied = true; continue; }
                best = rank;
                tied = false;
                // A covered winner vetoes an unnecessary supplement.
                // Do not drop it from the competition and reveal a runner-up.
                if (hints.complement && !branch.bound && !branch.clamp && !branch.uses_operand &&
                    !branch.updates_operand && covered_terms(query, bodies, path, owner.symbol_name, terms.direct)) {
                    winner.reset();
                    continue;
                }
                const DecisionSpan candidate{cursor.at, owner.start_line, owner.symbol_name, *span};
                winner = decision_excerpt(candidate, path, bodies, guard.statement_begin, guard.consequence_end);
            }
        }
    }
    return tied ? std::nullopt : winner;
}

const GraphLink* asserted_implementation(const SourceGraph& graph, const Json& bodies, std::string_view query) {
    static const re2::RE2 explicit_request(R"rx((?i:\b(?:tests?|specs?|mocks?|fixtures?)\b)|[/"#_`])rx");
    if (re2::RE2::PartialMatch(query, explicit_request)) return nullptr;
    std::string question, name;
    const std::string* path = nullptr;
    int line = 0;
    for (const auto& body : bodies) {
        if (body.at("role") != "selected" || body.at("state") != "complete") continue;
        const auto& file = body.at("path").get_ref<const std::string&>();
        if (!test_source_path(file)) continue;
        const auto& text = body.at("text").get_ref<const std::string&>();
        std::string code;
        auto rest = std::string_view(text);
        while (const auto example = next_test_title(rest)) {
            if (example->text.size() < 12 || example->text.size() > 240) continue;
            if (question.empty()) question = to_lower(compact_whitespace(std::string(query)));
            const auto title = to_lower(compact_whitespace(std::string(example->text)));
            if (std::count(title.begin(), title.end(), ' ') < 2 || !mentions_identifier(question, title)) continue;
            if (code.empty()) code = source_code_only(text);
            const auto call = example->invocation;
            if (std::string_view(code).substr(call.data() - text.data(), call.size()) != call) continue;
            // A whole callback, exactly one asserted producer, and a unique
            // matching example. A bare setup call is never enough.
            const auto subject = test_subject(std::string_view(code).substr(text.size() - rest.size()),
                                              TestWindow::asserted);
            if (path || subject.name.empty()) return nullptr;
            path = &file;
            name = subject.name;
            line = body.at("start_line").get<int>() +
                   static_cast<int>(std::count(code.c_str(), subject.name.data(), '\n'));
        }
    }
    if (!path) return nullptr;
    const auto edges = graph.outgoing.find(*path);
    if (edges == graph.outgoing.end() || edges->second.size() > 512) return nullptr;
    const GraphLink* found = nullptr;
    for (const auto index : edges->second) {
        const auto& link = graph.links.at(index);
        if (link.line != line || link.target != name ||
            (link.kind != "source-call" && link.kind != "source-construct")) continue;
        if (link.status != "resolved" || link.resolution.range_origin != "syntax-declaration" ||
            link.target_start_line < 1 || link.target_end_line < link.target_start_line ||
            !source_implementation_candidate(link.resolved_path) || found) return nullptr;
        found = &link;
    }
    if (!found) return nullptr;
    for (const auto& body : bodies)
        if (body.at("path") == found->resolved_path && body.at("start_line") <= found->target_start_line &&
            body.at("end_line") >= found->target_start_line) return nullptr;
    return found;
}

std::optional<LocalFunction> LocalFunction::find(const SourceGraph& graph, const Json& bodies,
                                                  const SourcePreference& plan, std::string_view question) {
    if (plan.prefers_files() || plan.focus == SourceFocus::components) return {};
    std::optional<LocalFunction> best;
    std::pair<bool, int> strength{};
    bool tied = false;
    std::size_t remaining = 512;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& row = bodies[i];
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (row.at("state") != "complete" || !source_script_path(path) || !source_implementation_candidate(path) ||
            std::count_if(bodies.begin(), bodies.end(), [&](const auto& b) { return b.at("path") == path; }) != 1)
            continue;
        if (!plan.target_file.empty() && plan.target_file != path &&
            plan.target_file != std::string_view(path).substr(path.rfind('/') + 1)) continue;
        const auto edges = graph.outgoing.find(path);
        if (edges == graph.outgoing.end()) continue;
        if (edges->second.size() > remaining) return {};
        remaining -= edges->second.size();
        const auto first = row.at("start_line").get<int>(), last = row.at("end_line").get<int>();
        const auto& text = row.at("text").get_ref<const std::string&>();
        std::vector<std::size_t> lines;
        std::set<std::tuple<int, int, std::string_view>> checked;
        for (const auto id : edges->second) {
            const auto& edge = graph.links[id];
            if (edge.kind != "source-call" || edge.status != "resolved" || edge.resolved_path != path ||
                edge.resolution.range_origin != "syntax-declaration" || edge.target.empty() ||
                edge.target_start_line < 1 || edge.target_end_line < edge.target_start_line ||
                (edge.line >= edge.target_start_line && edge.line <= edge.target_end_line)) continue;
            const bool definition = first <= edge.target_start_line && edge.target_end_line <= last;
            const bool site = first <= edge.line && edge.line <= last;
            if (definition == site || !checked.emplace(edge.target_start_line, edge.target_end_line, edge.target).second)
                continue;
            // A call alone cannot nominate an unnamed helper. For a broad
            // question require support inside the declaration itself.
            const bool named = mentions_identifier(question, edge.target);
            int support = 0;
            if (!named) {
                if (!definition || !plan.passages) continue;
                if (lines.empty()) lines = source_line_offsets(text);
                const auto span = source_physical_view(text, lines, edge.target_start_line - first + 1,
                                                        edge.target_end_line - first + 1);
                support = std::popcount(plan.passages->word_bits(source_code_only(span)) &
                                        ~plan.passages->word_bits(edge.target));
                if (support < 3) continue;
            }
            const auto score = std::pair(named, support);
            if (score > strength) {
                strength = score;
                best = LocalFunction{&edge, i, definition};
                tied = false;
            } else if (score == strength && (best->selected != i || best->call->target != edge.target ||
                       best->call->target_start_line != edge.target_start_line ||
                       best->call->target_end_line != edge.target_end_line)) tied = true;
        }
    }
    return tied ? std::nullopt : best;
}

std::optional<Json> LocalFunction::complement(const RuntimeOptions& options, const Json& body,
        const std::string& masked, const std::vector<std::size_t>& offsets) const {
    const auto& edge = *call;
    const auto probe = probe_generated_path(options, edge.path, 64);
    if (!probe.complete) return {};
    const FactRow* function = nullptr;
    for (const auto& fact : probe.facts) {
        if (fact.record_type != "ts-function" || fact.symbol_name != edge.target || fact.range_origin != "syntax" ||
            fact.status != "active" || fact.verification_level != "source-observed") continue;
        if (function || fact.start_line != edge.target_start_line || fact.end_line != edge.target_end_line) return {};
        function = &fact;
    }
    if (!function || edge.line < 1 || static_cast<std::size_t>(edge.line) > offsets.size() ||
        static_cast<std::size_t>(function->end_line) > offsets.size()) return {};
    const auto stop = [&](std::size_t n) { return n < offsets.size() ? offsets[n] : masked.size(); };
    const auto selected_span = range(body);
    const Window declaration{offsets[function->start_line - 1], stop(function->end_line)};
    if (declaration.end - declaration.begin > 1024) return {};
    const auto code = source_physical_view(masked, offsets, function->start_line, function->end_line);
    if (fnv1a64(code) != function->span_hash)
        throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
    if (!mentions_identifier(source_code_only(code), edge.target)) return {};
    const auto site = static_cast<std::size_t>(edge.line);
    const auto line = source_physical_view(masked, offsets, edge.line, edge.line);
    if (line.size() > detail_bytes || !mentions_identifier(source_code_only(line), edge.target)) return {};
    auto first = static_cast<std::size_t>(function->start_line), last = static_cast<std::size_t>(function->end_line);
    if (definition_shown) {
        if (declaration.begin < selected_span.begin || declaration.end > selected_span.end) return {};
        // Include the assignment before the call and its multiline arguments.
        first = last = site;
        while (first > 1 && site - first < 3 && stop(last) - offsets[first - 2] <= detail_bytes / 2 &&
               !selected_span.intersects({offsets[first - 2], stop(last)})) --first;
        while (last < offsets.size() && offsets[last] < masked.size() && last - first + 1 < detail_lines &&
               stop(last + 1) - offsets[first - 1] <= detail_bytes &&
               !selected_span.intersects({offsets[first - 1], stop(last + 1)})) ++last;
    } else if (offsets[site - 1] < selected_span.begin || stop(site) > selected_span.end) return {};
    const auto begin = offsets[first - 1], end = stop(last);
    if (selected_span.intersects({begin, end})) return {};
    return Json{{"path", edge.path}, {"source_content_hash", body.at("source_content_hash")},
        {"span_hash", fnv1a64(std::string_view(masked).substr(begin, end - begin))},
        {"byte_start", begin}, {"byte_end", end}, {"start_line", first}, {"end_line", last},
        {"range_origin", definition_shown ? "local-call-window" : "local-function-definition"},
        {"target_symbol", edge.target}};
}

ImplementationSearch::ImplementationSearch(const SourcePreference& plan, const Json& selected, std::size_t count)
    : preference(plan), bodies(selected) {
    if (!plan.passages || !plan.passages->concepts().active()) return;
    int best = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& row = bodies.at(i);
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!path.ends_with(".py") || row.at("state") != "complete" || !source_implementation_candidate(path))
            continue;
        const auto score = description_support(*plan.passages, row.at("text").get_ref<const std::string&>());
        if (score > best) { best = score; focus = i; }
        else if (score == best) focus.reset();
    }
}

ImplementationDetails ImplementationSearch::inspect(const RuntimeOptions& options, std::size_t index,
        std::string_view masked, const std::vector<std::size_t>& offsets) {
    const auto& lead = bodies.at(index);
    if (!preference.passages || !preference.owner_index || lead.at("state") != "complete" ||
        (index && focus != index)) return {};
    const Excerpts file{*preference.passages, bodies, masked, offsets, lead, focus == index, index != 0};
    const auto& query = file.query;
    const bool python = file.path.ends_with(".py");
    if (python) {
        if (auto direct = file.at_docstring(*preference.owner_index); direct.primary) return direct;
    }
    if (!query.concepts().active() || !source_program_path(file.path) || !source_implementation_candidate(file.path))
        return {};
    const auto start = file.lead.at("start_line").get<int>(), last = file.lead.at("end_line").get<int>();
    if (!python) {
        const auto owners = preference.owner_index->overlapping(file.path, start, last, false);
        if (std::none_of(owners.begin(), owners.end(), [&](const auto& owner) {
                return (owner.first < start || owner.last > last) && query.terms(owner.name).exact;
            })) return {};
    }

    // A local interval stays bounded even for a file with thousands of facts.
    const auto earliest = file.selected.begin - std::min(file.selected.begin, prefix_bytes);
    const auto first = static_cast<int>(std::lower_bound(offsets.begin(), offsets.end(), earliest) - offsets.begin()) + 1;
    ImplementationDetails documented;
    std::optional<Json> completion;
    bool same_owner = false;
    for (const auto& fact : preference.owner_index->declarations(options, file.path, first, last, remaining_records)) {
        if (static_cast<std::size_t>(fact.end_line) > offsets.size()) continue;
        const Window span{offsets[fact.start_line - 1], file.stop(fact.end_line)};
        if (!span.intersects(file.selected) || (span.begin >= file.selected.begin && span.end <= file.selected.end) ||
            span.end - span.begin > (python ? 4 * prefix_bytes : prefix_bytes)) continue;
        if (!remaining_owners) return {};
        --remaining_owners;
        const auto text = masked.substr(span.begin, span.end - span.begin);
        if (fnv1a64(text) != fact.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        if (!mentions_identifier(text, fact.symbol_name)) continue;
        PythonLead info;
        bool described_here = false;
        if (python) {
            info = python_lead(text.substr(0, prefix_bytes), fact.symbol_name, detail_bytes);
            if (!info.statement) continue;
            if (auto part = file.described(span.begin, fact.symbol_name, info); part.primary) {
                if (documented.primary) return {};
                documented = std::move(part);
                described_here = true;
            }
        }
        if (index) continue;
        if (auto part = file.completion(fact, span, info)) {
            if (completion) return {};
            completion = std::move(part);
            same_owner = described_here;
        }
    }
    if (!completion) return documented;
    // Nested functions can have the same spelling. Only two parts derived
    // from the very same verified syntax record may travel together.
    if (!file.focused || !same_owner || !documented.primary ||
        range(*completion).intersects(range(*documented.primary))) documented.primary.reset();
    return {std::move(completion), std::move(documented.primary)};
}
} // namespace shin::context
