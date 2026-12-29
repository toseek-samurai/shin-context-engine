#include "source_implementation.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"
#include "source_routing.h"
#include "source_syntax.h"
#include "source_terminology.h"

#include <algorithm>
#include <bit>
#include <map>
#include <re2/re2.h>

namespace shin::context {
namespace {
using Declaration = SourceTerminology::Declaration;
constexpr auto edges_per_direction = CallPath::max_probes / 2;

bool direct_call(const GraphLink& edge) {
    return edge.kind == "source-call" && edge.status == "resolved" &&
           edge.resolution.call == CallResolution::direct && edge.resolution.range_origin == "syntax-declaration" &&
           edge.source_start_line > 0 && !edge.source_symbol.empty() && !test_source_path(edge.path) &&
           edge.target_start_line > 0 && edge.target_end_line >= edge.target_start_line;
}

// A dispatcher can rank above its implementations. Require two distinct
// handlers in one already selected file. The exact target checks still
// happen in the reverse direction before an excerpt can be promoted.
std::optional<std::size_t> dispatched_file(const SourceGraph& graph, const SourcePassageQuery& query,
                                           const Json& ranked, const std::string& path) {
    const auto found = graph.outgoing.find(path);
    if (found == graph.outgoing.end() || found->second.size() > edges_per_direction) return {};
    const auto& lead = ranked.front();
    const GraphLink* first = nullptr;
    bool pair = false, mentioned = false;
    for (const auto id : found->second) {
        const auto& edge = graph.links[id];
        if (edge.line < lead.at("start_line") || edge.line > lead.at("end_line") ||
            edge.resolved_path == path || !direct_call(edge)) continue;
        if (!first) first = &edge;
        if (edge.resolved_path != first->resolved_path) return {};
        mentioned |= query.word_bits(edge.source_symbol) != 0;
        pair |= edge.target_start_line != first->target_start_line &&
                edge.source_start_line != first->source_start_line;
    }
    if (!pair || !mentioned || !source_implementation_candidate(first->resolved_path)) return {};
    for (std::size_t i = 1; i < ranked.size(); ++i)
        if (ranked[i].at("path") == first->resolved_path && ranked[i].at("range_origin") == "syntax-partition")
            return i;
    return {};
}

// One hop of the existing graph. Only terms shared by every observed
// direct caller of this exact declaration can describe its role.
std::uint64_t caller_terms(const SourceGraph& graph, const SourcePassageQuery& query,
                           const std::string& path, const Declaration& owner, std::size_t& remaining) {
    const auto key = std::tie(owner.symbol_name, path, owner.start_line);
    const auto& ids = graph.named_callers;
    auto it = std::lower_bound(ids.begin(), ids.end(), key, [&](auto id, const auto& k) {
        const auto& edge = graph.links[id];
        return std::tie(edge.target, edge.resolved_path, edge.target_start_line) < k;
    });
    std::optional<std::uint64_t> common;
    for (; it != ids.end(); ++it) {
        const auto& edge = graph.links[*it];
        if (std::tie(edge.target, edge.resolved_path, edge.target_start_line) != key) break;
        if (!remaining) return 0;
        --remaining;
        if (!direct_call(edge) || edge.target_end_line != owner.end_line) return 0;
        common = common.value_or(~std::uint64_t{0}) & query.word_bits(edge.source_symbol);
        if (!*common) break;
    }
    return common.value_or(0);
}

enum Input : unsigned { keyboard = 1, mouse = 2 };

unsigned input_kind(std::string_view code) {
    static const re2::RE2 keys(
        R"((?i)\b(?:keyboard|key\s*(?:down|up|press|stroke)|arrow\s+(?:key|up|down|left|right)|backspace|tab)\b)");
    static const re2::RE2 pointer(R"((?i)\b(?:mouse|wheel)\b)");
    auto words = source_search_projection(code);
    std::replace(words.begin(), words.end(), '_', ' ');
    return (re2::RE2::PartialMatch(words, keys) ? keyboard : 0U) |
           (re2::RE2::PartialMatch(words, pointer) ? mouse : 0U);
}

// Do not infer an extra modifier from an unqualified cursor movement.
// Preserve combinations and never turn a modified key into a plain one.
unsigned modifiers(std::string_view text) {
    static const re2::RE2 modifier(R"((?i)\b(ctrl|control|alt|option|shift|cmd|command|meta)\b)");
    auto words = source_search_projection(text);
    std::replace(words.begin(), words.end(), '_', ' ');
    std::string_view rest(words), word;
    unsigned mask = 0;
    while (re2::RE2::FindAndConsume(&rest, modifier, &word)) {
        const auto name = to_lower(std::string(word));
        if (name == "ctrl" || name == "control") mask |= 1;
        else if (name == "alt" || name == "option") mask |= 2;
        else if (name == "shift") mask |= 4;
        else mask |= 8;
    }
    return mask;
}

// Bare writes cannot identify a separate object's property of the same name.
bool tests_local(std::string_view test, std::string_view variable) {
    static const re2::RE2 identifier(R"(([a-zA-Z_$][\w$]*))");
    std::string_view name, rest = test;
    while (re2::RE2::FindAndConsume(&rest, identifier, &name)) {
        if (name != variable) continue;
        const auto prefix = test.substr(0, static_cast<std::size_t>(name.data() - test.data()));
        const auto prev = prefix.find_last_not_of(" \t");
        const auto next = rest.find_first_not_of(" \t");
        if (prev != prefix.npos && (prefix[prev] == '.' || prefix[prev] == ':' ||
            (prev && prefix.substr(prev - 1, 2) == "->"))) continue;
        if (next == rest.npos || rest[next] != '(') return true;
    }
    return false;
}

// An earlier branch is evidence only if its first action writes an
// identifier tested here, in the same block. Do not borrow a nested
// callback's event or an adjacent check on an unrelated field.
unsigned preceding_input(std::string_view code, std::span<const SyntaxGuard> previous,
                         const SyntaxGuard& guard, std::string_view condition) {
    static const re2::RE2 update(
        R"(^\s*\(?\s*([a-zA-Z_$][\w$]*)\s*\)?\s*(?:\+\+|--|[+*/-]?=[^=>]))");
    unsigned kinds = 0;
    for (const auto& item : previous) {
        if (item.block != guard.block || item.action_end - item.action_begin > 512) continue;
        const auto action = code.substr(item.action_begin, item.action_end - item.action_begin);
        std::string_view name;
        if (re2::RE2::PartialMatch(action, update, &name) && tests_local(condition, name))
            kinds |= input_kind(code.substr(item.begin, item.end - item.begin));
    }
    return kinds;
}

struct Site {
    const Declaration* owner;
    std::size_t at;
    std::uint64_t terms;
    unsigned input;
};

// A basename may have lost its word boundaries. Require the complete
// spelling of two adjacent words, never a substring or a directory hint.
bool spoken_file(std::string_view question, const std::string& path) {
    auto base = std::string_view(path).substr(path.rfind('/') + 1);
    base = base.substr(0, base.rfind('.'));
    if (base.size() < 5 || base.size() > 80) return false;
    const auto name = to_lower(std::string(base));
    std::string_view prior;
    for (std::size_t at = 0; at < question.size();) {
        if (!is_ascii_alnum(question[at])) {
            if (question[at] != ' ') prior = {};
            ++at;
            continue;
        }
        const auto start = at++;
        while (at < question.size() && is_ascii_alnum(question[at])) ++at;
        const auto word = question.substr(start, at - start);
        if (word.size() >= 2 && prior.size() >= 2 && name.size() == prior.size() + word.size() &&
            name.starts_with(prior) && name.ends_with(word)) return true;
        prior = word;
    }
    return false;
}
}

std::optional<std::size_t> HandlerDecision::select(const SourcePreference& preference, const SourceGraph& graph,
                                                  std::string_view question, const Json& ranked) {
    if (ranked.empty() || question.size() > 512 || !preference.passages || !preference.owner_index ||
        !preference.declarations.empty() || !preference.target_file.empty() || preference.prefers_files()) return {};
    const auto& query = *preference.passages;
    static const re2::RE2 when(R"((?i)^\s*(?:please\s+)?when\b)");
    static const re2::RE2 excluded(R"((?i)\b(?:except|without|excluding|neither|nor|never|not|cannot)\b|n't)");
    if (!query.concepts().active() || (!query.seeks_guard() &&
        (query.seeks_statement() || !re2::RE2::PartialMatch(question, when))) ||
        re2::RE2::PartialMatch(question, excluded)) return {};
    const auto lower = to_lower(std::string(question));
    std::optional<std::size_t> spoken;
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        const auto& path = ranked[i].at("path").get_ref<const std::string&>();
        if (ranked[i].at("range_origin") != "syntax-partition" ||
            !source_program_path(path) || !source_implementation_candidate(path) || !spoken_file(lower, path)) continue;
        if (spoken && ranked[*spoken].at("path") != path) return {};
        if (!spoken) spoken = i;
    }
    if (spoken) return spoken;
    const auto& lead = ranked.front();
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if (lead.at("range_origin") != "syntax-partition" ||
        !source_program_path(path) || !source_implementation_candidate(path)) return {};
    if (auto target = dispatched_file(graph, query, ranked, path)) return target;
    return 0;
}

// The same code must occur as an actual condition in distinct verified
// function bodies. Only this file can supply a replacement.
std::optional<HandlerDecision> HandlerDecision::find(const RuntimeOptions& options, const SourcePreference& preference,
        const SourceGraph& graph, std::string_view question, const Json& ranked, std::size_t slot,
        const std::string& text) {
    if (text.size() > 64 * 1024) return {};
    const auto& path = ranked.at(slot).at("path").get_ref<const std::string&>();
    const auto& query = *preference.passages;
    const auto requested = input_kind(question);
    if (requested == (keyboard | mouse)) return {};
    const auto generic = query.word_bits("if handle handler check guard validate prevent event detect");
    const auto direction = query.word_bits("left right up down");
    const bool navigation = query.word_bits("cursor caret arrow") && direction;
    const auto modifier = navigation ? modifiers(question) : 0U;
    // Prefilter repeated lines before probing the publication or parsing.
    // A collision here can only cost a probe. Syntax decides eligibility.
    static const re2::RE2 condition(R"((?m)^[ \t]*(if[ \t(][^\n]+))");
    std::string_view rest(text), line;
    struct Group {
        unsigned count = 0;
        bool relevant = false;
    };
    std::map<std::string_view, Group> repeated;
    unsigned scanned = 0;
    while (re2::RE2::FindAndConsume(&rest, condition, &line)) {
        if (++scanned > 160) return {};
        if (line.size() > 512) continue;
        // Different actions after the same test still form one group.
        // This lexical filter grants no authority over the final ranges.
        const auto header = source_if_header(line);
        if (!header.empty()) ++repeated[header].count;
        else if (path.ends_with(".py")) ++repeated[line.substr(0, line.find(':'))].count;
    }
    std::erase_if(repeated, [&](const auto& entry) {
        return entry.second.count < 2 || !(query.word_bits(entry.first) & ~generic);
    });
    if (repeated.empty()) return {};
    // The glossary can omit long methods without behavior flags. A partial
    // list of owners could hide a tied handler, so require the fact probe.
    const auto facts = probe_generated_path(options, path, 64);
    if (!facts.complete || facts.facts.size() > 64) return {};
    std::vector<Declaration> owners;
    for (const auto& fact : facts.facts) {
        if (fact.path != path || fact.range_origin != "syntax" || fact.status != "active" ||
            fact.verification_level != "source-observed" || !fact.source.starts_with("source-fact:") ||
            (!fact.record_type.ends_with("-function") && !fact.record_type.ends_with("-method")) ||
            fact.start_line < 1 || fact.end_line < fact.start_line || fact.span_hash.empty()) continue;
        owners.push_back({fact.symbol_name, fact.span_hash, fact.start_line, fact.end_line});
    }
    if (owners.size() < 2) return {};
    const auto offsets = source_line_offsets(text);
    std::size_t probes = 8, remaining = 64 * 1024, edges = edges_per_direction;
    // Select groups, not just owners. Every competing implementation
    // of a nominated check still has to pass the same syntax probe.
    std::vector<std::uint64_t> roles;
    for (const auto& owner : owners) {
        const auto names = query.word_bits(owner.symbol_name) | caller_terms(graph, query, path, owner, edges);
        if (!edges) return {};
        roles.push_back(names & ~generic);
        if (navigation && (!(names & direction) || modifiers(owner.symbol_name) != modifier)) continue;
        if (!requested && !roles.back()) continue;
        const auto span = source_physical_view(text, offsets, owner.start_line, owner.end_line);
        for (auto& [candidate, group] : repeated) {
            if (group.relevant || span.find(candidate) == span.npos) continue;
            group.relevant = requested || (roles.back() & ~query.word_bits(candidate));
        }
    }
    std::erase_if(repeated, [](const auto& entry) { return !entry.second.relevant; });
    if (repeated.empty()) return {};
    std::map<std::string_view, std::vector<Site>> groups;
    for (std::size_t index = 0; index < owners.size(); ++index) {
        const auto& owner = owners[index];
        const auto span = source_physical_view(text, offsets, owner.start_line, owner.end_line);
        if (std::none_of(repeated.begin(), repeated.end(), [&](const auto& r) {
                return span.find(r.first) != span.npos;
            })) continue;
        if (!probes || span.size() > remaining || owner.end_line - owner.start_line >= 160) return {};
        --probes;
        remaining -= span.size();
        if (fnv1a64(span) != owner.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        const auto guards = declaration_guards(span, path);
        if (guards.empty()) return {};
        const auto masked = source_code_only(span);
        const std::string_view code(masked);
        for (std::size_t i = 0; i < guards.size(); ++i) {
            const auto& guard = guards[i];
            const auto test = code.substr(guard.begin, guard.end - guard.begin);
            if (test.size() > 512 || test.find('\n') != test.npos || !query.allows_comparison(test)) continue;
            const auto terms = query.word_bits(test);
            if (!(terms & ~generic)) continue;
            const unsigned kind = requested ? input_kind(owner.symbol_name) |
                preceding_input(code, std::span(guards).first(i), guard, test) : 0;
            groups[span.substr(guard.begin, test.size())].push_back({
                &owner, offsets[owner.start_line - 1] + guard.begin, roles[index] & ~terms, kind});
        }
    }
    const Site* winner = nullptr;
    for (const auto& [test, sites] : groups) {
        if (sites.size() < 2 || std::all_of(sites.begin(), sites.end(), [&](const Site& site) {
                return site.owner == sites.front().owner;
            })) continue;
        auto common = sites.front().terms;
        for (const auto& site : sites) common &= site.terms;
        const Site* best = nullptr;
        int score = 0;
        bool tied = false;
        for (const auto& site : sites) {
            if (navigation && (!(site.terms & direction) || modifiers(site.owner->symbol_name) != modifier)) continue;
            if (requested && site.input != requested && (site.input ||
                !(site.terms & query.word_bits(requested == keyboard ? "keyboard" : "mouse wheel")))) continue;
            const auto rank = std::popcount(site.terms & ~common) + (requested != 0);
            if (rank > score) { best = &site; score = rank; tied = false; }
            else if (rank == score) tied = true;
        }
        if (!best || tied) continue;
        if (winner) return {};
        winner = best;
    }
    if (!winner) return {};
    const auto& owner = *winner->owner;
    const auto at = static_cast<int>(std::upper_bound(offsets.begin(), offsets.end(), winner->at) - offsets.begin());
    auto first = std::max(owner.start_line, at - 9), last = std::min(owner.end_line, at + 5);
    // If the signature was already found, keep it alongside the check.
    // Do not leave a competing lexical example in place of that signature.
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        const auto& row = ranked[i];
        if (row.at("path") != path) continue;
        const int begin = row.at("start_line"), end = row.at("end_line");
        if (begin <= at && at <= end) {
            // SOURCE numbers are stable, but the compact view delivers
            // implementation details ahead of lexical partitions. Keep
            // the exact bytes and promote the check, even when the other
            // handler has a later number but would be displayed first.
            if (!i || !slot || row.at("range_origin") != "syntax-partition") return {};
            return HandlerDecision{i, {{"range_origin", "implementation-detail"}}};
        }
        if (end < at) first = std::max(first, end + 1);
        if (begin > at) last = std::min(last, begin - 1);
        if (i != slot && row.at("range_origin") == "syntax-partition" &&
            ranked[slot].at("start_line") <= owner.start_line && ranked[slot].at("end_line") >= owner.start_line)
            slot = i;
    }
    while (first < at && source_physical_view(text, offsets, first, last).size() > 640) ++first;
    while (last > at && source_physical_view(text, offsets, first, last).size() > 640) --last;
    const auto body = source_physical_view(text, offsets, first, last);
    if (body.size() > 640) return {};
    const auto begin = offsets[first - 1];
    return HandlerDecision{slot, {{"byte_start", begin}, {"byte_end", begin + body.size()}, {"span_hash", fnv1a64(body)},
                {"start_line", first}, {"end_line", last}, {"range_origin", "implementation-detail"},
                {"target_symbol", owner.symbol_name}}};
}
namespace {
// A large file needs a verified syntactic restart point. Keep at most
// the previous 1024 line starts inside the remaining byte budget.
std::optional<std::size_t> check_base(const RuntimeOptions& options, const std::string& path,
        std::string_view text, const Json& lead, std::size_t earliest, std::size_t right, DecisionBudget& budget) {
    if (right <= budget.bytes) return 0;
    const auto lower = right - budget.bytes;
    const auto prefix = text.substr(lower, lead.at("byte_start").get<std::size_t>() - lower);
    const int focus = lead.at("start_line");
    std::vector<std::size_t> starts;
    for (auto at = prefix.size(); at && starts.size() <= 1024;) {
        at = prefix.rfind('\n', at - 1);
        if (at == prefix.npos) break;
        starts.push_back(lower + at + 1);
    }
    if (starts.size() < 2) return {};
    const int first = focus - static_cast<int>(starts.size()) + 1;
    const auto prior = probe_fact_lines(options, path, first, focus - 1, budget.records);
    if (!prior.complete) return {};
    budget.records -= prior.facts.size();
    for (auto it = prior.facts.rbegin(); it != prior.facts.rend(); ++it) {
        const auto& row = *it;
        if (row.range_origin != "syntax" || row.verification_level != "source-observed" ||
            !row.source.starts_with("source-fact:") || row.status != "active" ||
            !row.record_type.ends_with("-function") || row.start_line < first || row.end_line >= focus ||
            row.end_line < row.line || row.line < row.start_line || row.span_hash.empty()) continue;
        const auto start = starts[focus - row.start_line], end = starts[focus - row.end_line - 1];
        if (end > earliest) continue;
        if (fnv1a64(text.substr(start, end - start)) != row.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        return start;
    }
    return {};
}
}

// When the parser rejected a declaration, the nearby source may still
// contain a complete comparison. No name, declaration or call is inferred.
std::optional<Json> nearby_check(const RuntimeOptions& options, const SourcePassageQuery& query,
                                 const Json& bodies, const std::string& text, DecisionBudget& budget) {
    const auto& lead = bodies.front();
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if ((!query.seeks_guard() && !query.seeks_predicate()) || !budget.records ||
        lead.at("range_origin") != "bounded-text-fallback" || !source_implementation_candidate(path) ||
        !(path.ends_with(".cpp") || path.ends_with(".cc") || path.ends_with(".cxx") || path.ends_with(".c"))) return {};
    const auto first = lead.at("byte_start").get<std::size_t>(), last = lead.at("byte_end").get<std::size_t>();
    const std::string_view content(text);
    const auto left = first - std::min(first, std::size_t{2048});
    const auto right = std::min(text.size(), last + 2048);
    if (right - left > budget.bytes) return {};
    std::vector<LocalCheck> checks;
    bool outside = false;
    for (auto pos = left; pos < right;) {
        const auto end = std::min(content.find('\n', pos), right);
        auto line = content.substr(pos, end - pos);
        pos = end + 1;
        const auto begin = line.find_first_not_of(" \t");
        if (begin == line.npos || !line.substr(begin).starts_with("if") || line.size() > 512) continue;
        const auto header = source_if_header(line.substr(begin));
        if (header.empty()) continue;
        const auto condition = source_code_only(header);
        if (!query.allows_comparison(condition)) continue;
        const auto score = std::popcount(query.word_bits(condition));
        if (score < 2) continue;
        if (checks.size() == 8) return {};
        const auto at = static_cast<std::size_t>(header.data() - content.data());
        checks.push_back({at});
        outside |= at < first || at >= last;
    }
    if (!outside) return {};
    const auto bound = check_base(options, path, content, lead, std::min(first, checks.front().begin), right, budget);
    if (!bound) return {};
    const auto base = *bound;
    const auto source = content.substr(base, budget.bytes);
    budget.bytes -= source.size();
    for (auto& check : checks) check.begin -= base;
    verify_local_checks(source, path, first - base, last - base, checks);
    std::pair<int, unsigned> best{};
    const LocalCheck* winner = nullptr;
    for (const auto& check : checks) {
        if (!check.end || check.condition_end - check.begin > 512) continue;
        const auto condition = source_code_only(source.substr(check.begin, check.condition_end - check.begin));
        const auto score = std::popcount(query.word_bits(condition));
        if (score < 2 || !query.allows_comparison(condition)) continue;
        const std::pair rank{score, check.comparisons};
        if (rank == best) winner = nullptr;
        if (rank > best) { best = rank; winner = &check; }
    }
    if (!winner) return {};
    const auto start = content.rfind('\n', base + winner->begin) + 1;
    auto end = content.find('\n', base + winner->end - 1);
    end = end == content.npos ? content.size() : end + 1;
    if (end - start > 640 || content.substr(start, base + winner->begin - start).find_first_not_of(" \t") != content.npos ||
        std::any_of(bodies.begin(), bodies.end(), [&](const auto& row) {
        return row.at("path") == path && row.at("byte_start") < end && row.at("byte_end") > start;
    })) return {};
    const auto bytes = content.substr(start, end - start);
    const auto line = lead.at("start_line").get<int>() + (start < first ?
        -std::count(text.begin() + start, text.begin() + first, '\n') :
         std::count(text.begin() + first, text.begin() + start, '\n'));
    return Json{{"path", path}, {"source_content_hash", lead.at("source_content_hash")},
                {"span_hash", fnv1a64(bytes)}, {"byte_start", start}, {"byte_end", end},
                {"start_line", line}, {"end_line", line + std::count(bytes.begin(), bytes.end() - 1, '\n')},
                {"range_origin", "implementation-detail"}};
}

namespace {
struct NativeQuestion {
    // Two consecutive input bytes or one complete abbreviated operand.
    char first = 0, second = 0;
    std::string operand;
    bool trailing = false;
    bool active() const { return first || !operand.empty(); }

    static NativeQuestion parse(std::string_view question) {
        static const re2::RE2 refuse(R"((?i)\b(?:reject\w*|refus\w*|invalid|disallow\w*)\b)");
        static const re2::RE2 write(R"((?i)\b(?:writ\w*|stor\w*|append\w*)\b)");
        static const re2::RE2 check(R"((?i)\b(?:guard|check|verif|validat|ensure)\w*\b)");
        NativeQuestion request;
        if (re2::RE2::PartialMatch(question, refuse)) {
            static const re2::RE2 token(R"((?i)(\b(?:plus|minus|slash|colon|comma|period|dot|dash|semicolon)\b|'[[:punct:]]'))");
            static const re2::RE2 reverse(R"((?i)\b(?:after|following|preceded by)\b)");
            static const re2::RE2 forward(R"((?i)\b(?:before|followed by|then)\b)");
            auto rest = question;
            std::string_view left, right;
            if (!re2::RE2::FindAndConsume(&rest, token, &left) ||
                !re2::RE2::FindAndConsume(&rest, token, &right) || re2::RE2::PartialMatch(rest, token)) return {};
            const auto between = question.substr(left.data() + left.size() - question.data(),
                                                 right.data() - left.data() - left.size());
            const bool flip = re2::RE2::PartialMatch(between, reverse);
            if (flip == re2::RE2::PartialMatch(between, forward)) return {};
            const auto symbol = [](std::string_view word) {
                if (word.front() == '\'') return word[1];
                const auto name = to_lower(std::string(word));
                if (name == "plus") return '+';
                if (name == "minus" || name == "dash") return '-';
                if (name == "slash") return '/';
                if (name == "colon") return ':';
                if (name == "semicolon") return ';';
                return name == "comma" ? ',' : '.';
            };
            request.first = symbol(flip ? right : left);
            request.second = symbol(flip ? left : right);
        } else if (re2::RE2::PartialMatch(question, write) && re2::RE2::PartialMatch(question, check)) {
            static const re2::RE2 quantity(R"((?i)\b(buffer|memory|position|index|length)\s+(size|length|count|capacity|limit|offset)\b)");
            static const re2::RE2 tail(R"((?i)\b(?:trailing|last|final)\b)");
            std::string_view noun, unit, rest = question;
            if (!re2::RE2::FindAndConsume(&rest, quantity, &noun, &unit) ||
                re2::RE2::PartialMatch(rest, quantity)) return {};
            const auto name = to_lower(std::string(noun));
            request.operand = name == "buffer" ? "buf" : name == "memory" ? "mem" : name == "length" ? "len" :
                              name == "position" ? "pos" : "idx";
            request.operand += to_lower(std::string(unit));
            request.trailing = re2::RE2::PartialMatch(question, tail);
        }
        return request;
    }
    bool possible(std::string_view span) const {
        if (!first) return mentions_identifier(span, operand);
        return span.find(std::string{'\'', first, '\''}) != span.npos &&
               span.find(std::string{'\'', second, '\''}) != span.npos;
    }
};

// Only exact, parser-delimited conditions count. Never scan arbitrary
// quoted source for punctuation. Both reads must consume the same input.
bool rejected_pair(std::string_view span, const SyntaxGuard& outer, const SyntaxGuard& inner,
                   const NativeQuestion& wanted) {
    if (!outer.controls_comparison || !inner.comparisons || !inner.ends_in_exit ||
        inner.statement_begin < outer.end || inner.consequence_end >= outer.consequence_end) return false;
    static const re2::RE2 first(R"(\(\s*(\w+)\s*\[\s*0\s*\]\s*==\s*'(.)'\s*\))");
    static const re2::RE2 second(R"(\(\s*(?:(\w+)\.empty\(\)\s*\|\|\s*)?(\w+)\s*\[\s*([01])\s*\]\s*==\s*'(.)'\s*\))");
    static const re2::RE2 advance(R"(\s*\{\s*(?:(\w+)\.remove_prefix\(\s*1\s*\)\s*;\s*)?)");
    static const re2::RE2 reject(R"(\s*(?:\{\s*return\s+false\s*;\s*\}|return\s+false\s*;)\s*\})");
    std::string_view a, b, tested, shifted, x, y, position;
    return re2::RE2::FullMatch(span.substr(outer.begin, outer.end - outer.begin), first, &a, &x) &&
        re2::RE2::FullMatch(span.substr(inner.begin, inner.end - inner.begin), second, &tested, &b, &position, &y) &&
        a == b && (tested.empty() || a == tested) && x.front() == wanted.first && y.front() == wanted.second &&
        re2::RE2::FullMatch(span.substr(outer.end, inner.statement_begin - outer.end), advance, &shifted) &&
        (position == "0" ? shifted == a : shifted.empty() && tested.empty()) &&
        re2::RE2::FullMatch(span.substr(inner.end, outer.consequence_end - inner.end), reject);
}

// A short name can support an indexed store only when its comparison
// admits exactly the destination slot and the RHS supplies another term.
// A requested tail also needs the matching immediate returned length.
void indexed_writes(const SourcePassageQuery& query, const NativeQuestion& wanted,
                    std::string_view span, const std::vector<SyntaxGuard>& guards, const auto& consider) {
    static const re2::RE2 bound(R"(\(\s*(\w+)\s*(>=?)\s*(0|[1-9]\d{0,5})\s*\))");
    static const re2::RE2 store(R"(\s*(\w+)\s*\[\s*(0|[1-9]\d{0,5})\s*\]\s*=\s*([a-zA-Z_]\w*(?:\s*[-+*/%|&^]\s*\w+)*)\s*;)");
    static const re2::RE2 length(R"(^\s*return\s+([1-9]\d{0,5})\s*;)");
    const auto generic = query.word_bits("buffer memory position index length size count capacity limit offset write store append check guard");
    for (const auto& guard : guards) {
        const auto test = span.substr(guard.begin, guard.end - guard.begin);
        std::string_view input, op, dest, value;
        int limit, index;
        if (!guard.controls_comparison || !re2::RE2::FullMatch(test, bound, &input, &op, &limit) ||
            input != wanted.operand || !query.allows_comparison(test)) continue;
        const auto action = span.substr(guard.action_begin, guard.action_end - guard.action_begin);
        if (!re2::RE2::FullMatch(action, store, &dest, &index, &value) ||
            limit != index + (op == ">=") || !(query.word_bits(value) & ~generic)) continue;
        if (wanted.trailing) {
            int count;
            if (index == 0 || guard.action_end != guard.consequence_end ||
                !re2::RE2::PartialMatch(span.substr(guard.consequence_end, 128), length, &count) ||
                count != index + 1) continue;
        }
        consider(guard, {1});
    }
}
} // namespace

// Ordinary name evidence is limited to the leading file. Ordered
// literals and bounded writes can also use another verified selection.
std::optional<Json> native_check(const RuntimeOptions& options, const SourcePreference& preference,
        std::string_view question, const Json& bodies, std::span<const DecisionSource> files, DecisionBudget& budget) {
    if (!preference.passages || !preference.owner_index || bodies.empty() || !preference.declarations.empty() ||
        !preference.target_file.empty() || preference.prefers_files()) return {};
    const auto& query = *preference.passages;
    const auto& subject = preference.unbound_name;
    if (!budget.bytes || !budget.records || !budget.probes || !preference.branches.requested_owner.empty() ||
        query.guard_goal().actions) return {};
    const auto& lead = bodies.front();
    static const re2::RE2 excluded(R"((?i)\b(?:except|without|excluding|neither|nor|never|not|cannot|instead|rather)\b|n't)");
    static const re2::RE2 condition(R"((?i)\b(?:check|prevent|guard|reject|limit|validat|compar|condition|when)\w*)");
    if (question.size() > 512 || re2::RE2::PartialMatch(question, excluded) ||
        question.find("::") != question.npos) return {};
    const auto wanted = NativeQuestion::parse(question);
    const bool remainder = !wanted.active() && query.word_bits("remainder modulo modulus") && query.word_bits("operator wrap");
    if (!query.seeks_guard() && !remainder && !wanted.first &&
        (subject.empty() || !re2::RE2::PartialMatch(question, condition))) return {};
    const bool want_float = wanted.first && query.word_bits("float");
    const bool want_double = wanted.first && query.word_bits("double");
    if (want_float && want_double) return {};
    std::array<int, 4> best{};
    bool tied = false, named = false;
    std::size_t start = 0, end = 0;
    const DecisionSource* winner = nullptr;
    for (const auto& file : files) {
        const auto& path = file.path;
        const std::string_view text(file.text);
        if (!wanted.active() && (lead.at("path") != path || (lead.at("range_origin") != "bounded-text-fallback" &&
            lead.at("range_origin") != "implementation-window"))) continue;
        const auto ranges = preference.owner_index->native_bodies(options, path, budget.records);
        if (!ranges) return {};
        if (ranges->empty() || !source_implementation_candidate(path)) continue;
        for (const auto& body : *ranges) {
            if (static_cast<std::size_t>(body.end) > text.size())
                throw_index_error("source-read-invalid-range", "Native body outside source.", false);
            const auto span = text.substr(body.begin, body.end - body.begin);
            const auto name = text.substr(body.name, body.name_end - body.name);
            if (span.size() > budget.bytes) return {};
            budget.bytes -= span.size();
            if (fnv1a64(span) != body.span_hash)
                throw_index_error("source-read-span-mismatch", "Native body does not match its source bytes.", false);
            if (!subject.empty()) {
                if (subject != name.substr(name.rfind(':') + 1)) continue;
                if (named) return {};
                named = true;
            }
            if (span.find("if") == span.npos || (wanted.active() && !wanted.possible(span))) continue;
            const auto names = query.word_bits(name);
            if (!names && !wanted.active()) continue;
            if (!budget.probes) return {};
            --budget.probes;
            NativeFloatTypes types;
            const auto guards = native_body_guards(span, path, body, wanted.first ? &types : nullptr);
            if (!guards) return {};
            const auto consider = [&](const SyntaxGuard& guard, std::array<int, 4> rank) {
                if (rank < best) return;
                if (rank == best) { tied = true; return; }
                best = rank;
                tied = false;
                winner = &file;
                start = body.begin + guard.statement_begin;
                end = body.begin + guard.consequence_end;
            };
            if (wanted.first) {
                if (want_float || want_double) {
                    if (types.has_float != want_float || types.has_double != want_double) continue;
                } else if (!names) continue;
                for (std::size_t i = 1; i < guards->size(); ++i) {
                    const auto& outer = (*guards)[i - 1];
                    if (query.allows_comparison(span.substr(outer.begin, outer.end - outer.begin)) &&
                        rejected_pair(span, outer, (*guards)[i], wanted)) consider(outer, {1});
                }
                continue;
            }
            if (!wanted.operand.empty()) {
                indexed_writes(query, wanted, span, *guards, consider);
                continue;
            }
            const auto masked = source_code_only(span);
            const std::string_view code(masked);
            for (const auto& guard : *guards) {
                if (!guard.controls_comparison || guard.consequence_end - guard.statement_begin > 640 ||
                    guard.action_end <= guard.end) continue;
                if (remainder && guard.update_operator != '%') continue;
                const auto test = code.substr(guard.begin, guard.end - guard.begin);
                if (!query.allows_comparison(test)) continue;
                const auto operands = query.word_bits(test);
                if (!(operands & ~names) || !(names & ~operands)) continue;
                const auto evidence = query.branch_evidence(
                    code.substr(guard.statement_begin, guard.action_end - guard.statement_begin));
                const auto action = query.word_bits(code.substr(guard.action_begin, guard.action_end - guard.action_begin));
                const int support = std::popcount(names | operands | action) + evidence.bound;
                if (support < 3 || (!guard.ends_in_exit && !evidence.strength() && !remainder)) continue;
                consider(guard, {support, std::popcount(operands),
                         int(guard.paired_bounds && evidence.bound), int(guard.ends_in_exit)});
            }
        }
    }
    if (!winner || tied) return {};
    const auto& path = winner->path;
    const std::string_view text(winner->text);
    const auto selected = std::find_if(bodies.begin(), bodies.end(), [&](const Json& row) { return row.at("path") == path; });
    if (selected == bodies.end()) return {};
    const auto first = text.rfind('\n', start) + 1;
    auto last = text.find('\n', end - 1);
    if (last == text.npos) last = text.size();
    if (text.substr(first, start - first).find_first_not_of(" \t") != text.npos ||
        text.substr(end, last - end).find_first_not_of(" \t\r") != text.npos) return {};
    if (last < text.size()) ++last;
    if (last - first > 640 || std::any_of(bodies.begin(), bodies.end(), [&](const auto& row) {
            return row.at("path") == path && row.at("byte_start") < last && row.at("byte_end") > first;
        })) return {};
    const auto bytes = text.substr(first, last - first);
    const auto lines = std::count(bytes.begin(), bytes.end() - 1, '\n');
    if (lines >= 24) return {};
    const auto line = 1 + std::count(text.begin(), text.begin() + first, '\n');
    return Json{{"path", path}, {"source_content_hash", selected->at("source_content_hash")},
                {"span_hash", fnv1a64(bytes)}, {"byte_start", first}, {"byte_end", last},
                {"start_line", line}, {"end_line", line + lines}, {"range_origin", "implementation-detail"}};
}
} // namespace shin::context
