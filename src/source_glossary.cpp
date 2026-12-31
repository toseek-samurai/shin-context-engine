#include "source_glossary.h"
#include "source_evidence.h"
#include "source_behavior.h"
#include "context_internal.h"
#include <algorithm>
#include <bit>
#include <re2/re2.h>

namespace shin::context {
bool glossary_declaration(const FactRow& fact) {
    const auto& kind = fact.record_type;
    return fact.range_origin == "syntax" && fact.status == "active" &&
        fact.verification_level == "source-observed" &&
        (kind.ends_with("-function") || kind.ends_with("-method") || kind.ends_with("-component"));
}

namespace {
using Phrases = std::map<std::string, std::string, std::less<>>;
constexpr std::size_t max_definitions = 4096;

bool is_ascii_alpha(unsigned char c) { return is_ascii_upper(c) || is_ascii_lower(c); }

std::string normalized(std::string_view text) {
    std::string terms;
    for (std::size_t at = 0; at < text.size();) {
        if (!is_ascii_alpha(text[at])) { ++at; continue; }
        const auto start = at++;
        while (at < text.size() && is_ascii_alpha(text[at])) ++at;
        if (at - start < 2 || at - start > 40) continue;
        auto word = to_lower(std::string(text.substr(start, at - start)));
        if (is_query_stop_word(word)) continue;
        if (!terms.empty()) terms += ' ';
        terms += word;
        if (terms.size() > kDescriptionBytes) return {};
    }
    return terms;
}

bool current(std::string_view status) {
    return status == "active" || status == "current" || status == "accepted" ||
           status == "approved" || status == "implemented" || status == "reference";
}

bool explanation(std::string_view line) {
    static const re2::RE2 retired(R"((?i:\b(?:deprecated|obsolete|superseded|retired|formerly|historical|no longer|do not|example|legacy|replaced|todo|fixme)\b))");
    return line.size() >= 10 && line.size() <= 320 && !re2::RE2::PartialMatch(line, retired);
}

struct Glossary {
    Phrases names, abbreviations;
    static void add(Phrases& phrases, const std::string& name, const std::string& words) {
        if (words.empty()) return;
        const auto [it, inserted] = phrases.try_emplace(name, words);
        // Conflicts are sticky, even if an earlier definition is repeated.
        if (!inserted && it->second != words) it->second.clear();
    }
    bool full() const { return names.size() + abbreviations.size() > max_definitions; }

    void read(std::string_view line) {
        if (!explanation(line)) return;
        static const re2::RE2 mark(R"rx(`([a-zA-Z][a-zA-Z_0-9]{3,79})(?:\(\))?`)rx");
        re2::StringPiece name;
        if (std::count(line.begin(), line.end(), '`') == 2 && std::count(line.begin(), line.end(), '|') <= 3 &&
            re2::RE2::PartialMatch(line, mark, &name)) {
            auto prose = std::string(line.substr(0, line.find('`'))) + " " + std::string(line.substr(line.rfind('`') + 1));
            add(names, std::string(name), normalized(prose));
        }
        // Learn only spelled-out initialisms. A random nearby upper-case
        // identifier or a common prefix cannot create an alias.
        static const re2::RE2 acronym(R"((?:^|[^A-Za-z])([A-Za-z]{2,32}(?:[ -][A-Za-z]{2,32}){1,6})[ ]+\(([A-Z]{2,6})\))");
        re2::StringPiece words, key;
        if (line.find('(') == line.npos || !re2::RE2::PartialMatch(line, acronym, &words, &key)) return;
        std::string initials;
        std::size_t start = 0;
        for (std::size_t i = 0; i < words.size(); ++i)
            if (!i || words[i-1] == ' ' || words[i-1] == '-') initials += ascii_lower(words[i]);
        const auto short_name = to_lower(std::string(key));
        if (!initials.ends_with(short_name)) return;
        for (std::size_t n = 0; n < initials.size() - key.size(); ++n) start = words.find_first_of(" -", start) + 1;
        add(abbreviations, short_name, normalized(words.substr(start)));
    }
};

// Resolve ownership while the parser's complete file is still available.
// At lookup time a bounded probe of an arbitrary prefix of the facts could
// miss either a nested type or an overload later in the file.
bool direct_member(const std::vector<FactRow>& rows, const FactRow& method, std::string_view owner) {
    bool found = false;
    for (const auto& item : rows) {
        if (item.record_type.ends_with("-syntax-incomplete")) return false;
        if (&item == &method || item.range_origin != "syntax") continue;
        const auto& kind = item.record_type;
        const bool type = kind.ends_with("-class") || kind.ends_with("-struct") || kind.ends_with("-record") ||
                          kind.ends_with("-enum") || kind.ends_with("-interface");
        if (!type && !kind.ends_with("-method") && !kind.ends_with("-function")) continue;
        // An anonymous implementation inside this body may declare its
        // own same-named method. Only strict containment proves nesting.
        if (method.start_line < item.start_line && item.end_line < method.end_line) continue;
        if (!type && item.symbol_name == method.symbol_name) return false;
        const bool encloses = item.start_line < method.start_line && item.end_line >= method.end_line;
        if (type && item.symbol_name == owner) {
            if (found || !encloses || item.status != "active" || item.verification_level != "source-observed") return false;
            found = true;
        } else if (encloses || item.start_line == method.start_line) return false;
    }
    return found;
}

// Start with syntax ranges, then inspect at most one display window
// per callable. Keep the complete file's string/comment state while masking.
// Never assign one declaration's behavior to another on the same line.
void observe_bodies(SourceFactSource& source, std::string_view text, const std::vector<FactRow>& rows) {
    if (std::none_of(rows.begin(), rows.end(), glossary_declaration)) return;
    std::vector<std::size_t> starts{0};
    for (std::size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\n') starts.push_back(i + 1);
    starts.push_back(text.size());
    const auto code = behavior_code(text);
    auto& observations = source.behaviors;
    const auto owner = member_file_stem(source.path);
    std::size_t probes = 0;
    for (const auto& fact : rows) {
        if (!glossary_declaration(fact) || fact.start_line < 1 || fact.end_line < fact.start_line ||
            static_cast<std::size_t>(fact.end_line) >= starts.size()) continue;
        const auto begin = starts[fact.start_line-1];
        std::size_t length = starts[fact.end_line] - begin;
        if ((length > MethodOpening::member_bytes || fact.end_line - fact.start_line >= MethodOpening::member_lines) &&
            probes < kDescriptionsPerFile && !owner.empty() && is_ascii_upper(owner.front()) &&
            fact.source.starts_with("source-fact:") && !fact.record_type.ends_with("-component") &&
            !fact.symbol_name.empty() && fact.symbol_name.size() <= 80 &&
            fact.symbol_name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == fact.symbol_name.npos) {
            ++probes;
            int last = fact.start_line - 1;
            while (last < fact.end_line && last - fact.start_line + 1 < MethodOpening::member_lines &&
                   starts[last + 1] - begin <= MethodOpening::excerpt_bytes) ++last;
            if (fact.line >= fact.start_line && fact.line <= last &&
                mentions_identifier(std::string_view(code).substr(starts[fact.line - 1],
                    starts[fact.line] - starts[fact.line - 1]), fact.symbol_name) &&
                direct_member(rows, fact, owner)) {
                source.method_openings.push_back({fact.start_line, fact.line, last, fact.symbol_name,
                    fnv1a64(text.substr(begin, starts[last] - begin))});
            }
        }
        if (length > 1024) {
            const auto last = text.rfind('\n', begin + 1023);
            if (last == text.npos || last < begin) continue;
            length = last + 1 - begin;
        }
        const auto piece = std::string_view(code).substr(begin, length);
        if (!mentions_identifier(piece.substr(0, piece.find('\n')), fact.symbol_name)) continue;
        const auto flags = source_behavior(piece);
        if (std::popcount(flags) >= 2) observations.emplace_back(fact.start_line, flags);
    }
    std::sort(observations.begin(), observations.end());
}

std::uint64_t body_flags(const SourceFactSource& source, int line) {
    const auto& values = source.behaviors;
    const auto found = std::lower_bound(values.begin(), values.end(), line,
        [](const auto& entry, int at) { return entry.first < at; });
    if (found == values.end() || found->first != line ||
        (found + 1 != values.end() && (found + 1)->first == line)) return 0;
    return found->second;
}

using Location = std::tuple<std::string_view, int, std::string_view>;
// A distinct caller can disambiguate two implementations with the same
// behavior. Never transfer the caller's operations, or follow a second edge.
using Callers = std::map<Location, Location>;
Callers unique_callers(const GeneratedRows& rows) {
    Callers result;
    for (const auto& link : rows.links) {
        if (link.kind != "source-call" || link.status != "resolved" || link.source_start_line < 1 ||
            link.target_start_line < 1 || link.target_range_origin != "syntax-declaration" ||
            link.source_symbol.empty() || link.source_symbol == link.target || test_source_path(link.path)) continue;
        const Location loc{link.resolved_path, link.target_start_line, link.target};
        const Location caller{link.path, link.source_start_line, link.source_symbol};
        auto [it, added] = result.try_emplace(loc, caller);
        if (!added && it->second != caller) it->second = {};
        if (result.size() > kGlossaryNames) return {};
    }
    return result;
}

// Match the asserted producer to its own resolved call, including its
// line and target name. An unrelated setup call cannot stand in for it.
using Examples = std::map<Location, std::set<std::string_view>>;
Examples bind_test_descriptions(const GeneratedRows& rows) {
    Examples result;
    std::map<std::string_view, const SourceFactSource*> tests;
    for (const auto& file : rows.source_facts.sources)
        if (!file.descriptions.empty() && test_source_path(file.path)) tests.emplace(file.path, &file);
    if (tests.empty()) return result;
    std::map<const SourceDescription*, Location> targets;
    for (const auto& link : rows.links) {
        if (link.kind != "source-call" && link.kind != "source-construct") continue;
        const auto it = tests.find(link.path);
        if (it == tests.end()) continue;
        for (const auto& phrase : it->second->descriptions) {
            if (link.line != phrase.line || link.target != phrase.subject) continue;
            const Location target{link.resolved_path, link.target_start_line, link.target};
            const auto [entry, added] = targets.try_emplace(&phrase, target);
            if ((!added && entry->second != target) || link.status != "resolved" ||
                link.target_range_origin != "syntax-declaration" || link.target_start_line < 1 ||
                link.path == link.resolved_path) entry->second = {};
        }
    }
    for (const auto& [phrase, location] : targets) {
        if (std::get<0>(location).empty()) continue;
        auto& labels = result[location];
        // A frequently exercised helper is not identified by a single
        // behavior. Retain one overflow sentinel rather than a partial list.
        if (labels.size() <= 3) labels.insert(phrase->words);
    }
    return result;
}
}

void collect_source_descriptions(SourceFactSource& source, std::string_view masked,
                                 const std::vector<FactRow>& declarations) {
    constexpr auto per_file = kDescriptionsPerFile;
    if (test_source_path(source.path)) {
        if (masked.find("it(") == masked.npos && masked.find("test(") == masked.npos) return;
        static const re2::RE2 title(R"rx((?m)^[ \t]*((?:it|test)\()[ \t]*(?:"([^"\n]{10,200})"|'([^'\n]{10,200})'))rx");
        re2::StringPiece rest(masked), call, quoted, single;
        std::string code;
        std::size_t offset = 0;
        int line = 1;
        while (source.descriptions.size() < per_file && re2::RE2::FindAndConsume(&rest, title, &call, &quoted, &single)) {
            const auto text = quoted.empty() ? single : quoted;
            if (!explanation(text)) continue;
            if (code.empty()) code = source_code_only(masked);
            if (std::string_view(code).substr(call.data() - masked.data(), call.size()) != call) continue;
            const auto tail = std::string_view(code).substr(masked.size() - rest.size());
            const auto subject = test_subject(tail, TestWindow::complete);
            if (subject.name.empty()) continue;
            const auto at = static_cast<std::size_t>(subject.name.data() - code.data());
            if (at < offset) continue;
            line += static_cast<int>(std::count(code.begin() + offset, code.begin() + at, '\n'));
            offset = at;
            auto words = normalized(text);
            if (!words.empty()) source.descriptions.push_back({line, std::move(words), std::string(subject.name)});
        }
        return;
    }
    observe_bodies(source, masked, declarations);
    if (masked.find("//") == masked.npos && masked.find('#') == masked.npos) return;
    std::set<int> lines;
    for (const auto& fact : declarations) if (glossary_declaration(fact) && fact.start_line > 1) lines.insert(fact.start_line);
    if (lines.empty()) return;
    static const re2::RE2 comment(R"(^\s*(?://[/!]?|#)\s+(.+)$)");
    int number = 1;
    while (!masked.empty() && number < *lines.rbegin() && source.descriptions.size() < per_file) {
        const auto pos = masked.find('\n');
        const auto line = masked.substr(0, pos);
        masked.remove_prefix(pos == masked.npos ? masked.size() : pos + 1);
        re2::StringPiece text;
        if (lines.contains(++number) && line.size() <= 320 &&
            re2::RE2::FullMatch(line, comment, &text) && explanation(text)) {
            auto words = normalized(text);
            if (!words.empty()) source.descriptions.push_back({number, std::move(words), {}});
        }
    }
}

std::string source_glossary(const GeneratedRows& rows) {
    const auto& files = rows.source_facts.sources;
    if (files.empty() || static_cast<std::size_t>(rows.source_facts.scanned_file_count) != files.size()) return {};
    Glossary glossary;
    std::map<std::string_view, const SourceDoc*> documents;
    for (const auto& doc : rows.docs)
        if (doc.kind == "markdown" && current(doc.status))
            documents.emplace(doc.path, &doc);
    for (const auto& section : rows.sections) {
        if (!current(section.status) || section.authority_level == "history" || section.row_type != "section") continue;
        const auto doc = documents.find(section.path);
        if (doc == documents.end()) continue;
        const auto& lines = doc->second->lines;
        bool fenced = false;
        for (int i = section.start_line; i > 0 && i <= section.end_line && static_cast<std::size_t>(i) <= lines.size(); ++i) {
            const auto& line = lines[i-1];
            const auto start = line.find_first_not_of(" \t");
            if (start == line.npos) continue;
            const auto view = std::string_view(line).substr(start);
            if (view.starts_with("```") || view.starts_with("~~~")) { fenced = !fenced; continue; }
            if (fenced || view.starts_with('>') || view.find_first_of("`(") == view.npos) continue;
            glossary.read(view);
            if (glossary.full()) break;
        }
        if (glossary.full()) break;
    }
    const auto examples = bind_test_descriptions(rows);
    const auto callers = unique_callers(rows);
    if (glossary.full()) glossary = {};
    // A second package can have the same type and a shorter method.
    // Count it even when it needs no opening of its own.
    using MemberKey = std::pair<std::string_view, std::string_view>;
    std::map<MemberKey, std::string_view> owners;
    for (const auto& file : files)
        for (const auto& h : file.method_openings)
            owners.emplace(MemberKey{member_file_stem(file.path), h.name}, file.path);
    std::string result, locations;
    std::size_t count = 0, anchors = 0;
    for (const auto& fact : rows.facts) {
        if (!glossary_declaration(fact)) continue;
        const auto& name = fact.symbol_name;
        if (!owners.empty()) {
            const auto it = owners.find({member_file_stem(fact.path), name});
            if (it != owners.end() && it->second != fact.path) it->second = {};
        }
        if (name.empty() || name.size() > 80 ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != name.npos) continue;
        const auto file = std::lower_bound(files.begin(), files.end(), fact.path,
            [](const auto& source, const auto& path) { return source.path < path; });
        if (file == files.end() || file->path != fact.path || file->status != "scanned" || test_source_path(fact.path)) continue;
        const auto flags = body_flags(*file, fact.start_line);
        // Keep positions separate from searchable terms. A Python function
        // can own a long docstring even with a short name and no operations.
        // Other languages must already have a matching behavior range.
        if (fact.source.starts_with("source-fact:") && fact.start_line >= 1 && fact.end_line >= fact.start_line &&
            fact.line >= fact.start_line && fact.line <= fact.end_line && fact.span_hash.starts_with("fnv1a64:") &&
            (fact.path.ends_with(".py") || (flags && name.size() >= 4 && fact.end_line > fact.start_line)) &&
            anchors + count <= kGlossaryNames && locations.size() + result.size() <= kGlossaryBytes) {
            locations += "@" + std::to_string(file - files.begin()) + '\t' + std::to_string(fact.line) + '\t' +
                std::to_string(fact.start_line) + '\t' + std::to_string(fact.end_line) + '\t' +
                fact.span_hash.substr(8) + '\t' + name + '\n';
            ++anchors;
        }
        if (name.size() < 4) continue;
        std::string explanation;
        if (const auto match = glossary.names.find(name); match != glossary.names.end()) explanation = match->second;
        for (const auto& label : file->descriptions)
            if (label.line == fact.start_line && label.subject.empty()) explanation = label.words;
        const auto tests = examples.find({file->path, fact.start_line, name});
        std::string expansions;
        bool compound = false;
        std::size_t begin = 0;
        for (std::size_t i = 1; i <= name.size(); ++i) {
            if (i != name.size() && name[i] != '_' && !identifier_word_boundary(name, i)) continue;
            compound |= i != name.size();
            if (i >= begin + 2 && i <= begin + 6 && !glossary.abbreviations.empty()) {
                auto part = to_lower(name.substr(begin, i - begin));
                if (const auto it = glossary.abbreviations.find(part); it != glossary.abbreviations.end() && !it->second.empty()) {
                    if (!expansions.empty()) expansions += ' ';
                    expansions += it->second;
                }
            }
            if (i != name.size()) begin = i + (name[i] == '_');
        }
        std::string_view caller;
        if (flags) {
            const auto owner = callers.find({file->path, fact.start_line, name});
            if (owner != callers.end()) {
                const auto symbol = std::get<2>(owner->second);
                if (symbol.size() <= 64 && symbol.find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == symbol.npos)
                    caller = symbol;
            }
        }
        const auto emit = [&](std::string_view description) {
            result += std::to_string(file - files.begin()) + '\t' + std::to_string(fact.start_line) + '\t' +
                      std::to_string(flags ? fact.end_line : 0) + '\t' + std::to_string(flags) + '\t';
            result.append(caller);
            result += '\t' + name + '\t';
            result.append(description);
            if (!expansions.empty() && expansions.size() <= 160) {
                if (!description.empty()) result += ' ';
                result += expansions;
            }
            result += '\n';
            return ++count <= kGlossaryNames && result.size() <= kGlossaryBytes;
        };
        if (explanation.empty() && tests != examples.end() && tests->second.size() <= 3) {
            // Independent behaviors cannot jointly make a match.
            for (const auto text : tests->second) if (!emit(text)) return {};
        } else if ((flags || compound || !explanation.empty() || !expansions.empty()) && !emit(explanation)) return {};
    }
    if (anchors + count > kGlossaryNames || locations.size() + result.size() > kGlossaryBytes)
        return result;
    result += locations;
    // These rows cannot nominate a declaration, supply a searchable
    // spelling or displace vocabulary. Never retain a prefix on overflow.
    const auto before = result.size();
    for (const auto& file : files) {
        if (file.native_bodies.empty() || file.status != "scanned" || test_source_path(file.path)) continue;
        for (const auto& body : file.native_bodies) {
            result += "~" + std::to_string(&file - files.data()) + '\t' + std::to_string(body.begin) + '\t' +
                std::to_string(body.name) + '\t' + std::to_string(body.name_end) + '\t' +
                std::to_string(body.open) + '\t' + std::to_string(body.end) + '\t' + body.span_hash + '\n';
            if (++count + anchors > kGlossaryNames || result.size() > kGlossaryBytes) {
                result.resize(before);
                return result;
            }
        }
    }
    // Append openings last. Overflow drops only this entire optional group.
    const auto start = result.size();
    for (const auto& file : files) {
        for (const auto& h : file.method_openings) {
            if (owners.at({member_file_stem(file.path), h.name}) != file.path) continue;
            result += "^" + std::to_string(&file - files.data()) + '\t' + std::to_string(h.line) + '\t' +
                std::to_string(h.first) + '\t' + std::to_string(h.last) + '\t' +
                h.hash.substr(8) + '\t' + h.name + '\n';
            if (++count + anchors > kGlossaryNames || result.size() > kGlossaryBytes) {
                result.resize(start);
                return result;
            }
        }
    }
    return result;
}
} // namespace shin::context
