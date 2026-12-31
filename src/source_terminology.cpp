#include "source_terminology.h"
#include "source_passage.h"
#include "context_internal.h"
#include "source_glossary.h"
#include "source_syntax.h"
#include "generated_snapshot.h"
#include "source_query_terms.h"
#include "source_relations.h"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <tuple>

namespace shin::context {
namespace {
constexpr unsigned description_bit = 1U << 31;
constexpr std::size_t max_postings = 240000;
constexpr std::size_t max_frequency = 512;

void require_glossary(bool ok) {
    if (!ok) throw_index_error("index-corrupt", "Invalid project terminology row.", false);
}

template<class Int = unsigned> Int number(std::string_view token) {
    Int result = 0;
    const auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), result);
    require_glossary(ec == std::errc{} && end == token.data() + token.size());
    return result;
}

std::string_view take_field(std::string_view& row) {
    const auto end = row.find('\t');
    require_glossary(end != row.npos);
    const auto field = row.substr(0, end);
    row.remove_prefix(end + 1);
    return field;
}

struct Location {
    unsigned file;
    int line, first, last;
    std::string_view digest, name;
};

Location location(std::string_view rest) {
    require_glossary(rest.starts_with('@') || rest.starts_with('^'));
    rest.remove_prefix(1);
    const auto file = number(take_field(rest));
    const int line = number<int>(take_field(rest)), first = number<int>(take_field(rest));
    const int last = number<int>(take_field(rest));
    const auto digest = take_field(rest);
    require_glossary(first > 0 && first <= line && line <= last && last <= 2097152 &&
                     digest.size() == 16 && digest.find_first_not_of("0123456789abcdef") == digest.npos &&
                     !rest.empty() && rest.size() <= 80 && rest.find_first_not_of(
                         "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == rest.npos);
    return {file, line, first, last, digest, rest};
}

std::pair<unsigned, NativeBody> body_location(std::string_view rest) {
    require_glossary(rest.starts_with('~'));
    rest.remove_prefix(1);
    const auto file = number(take_field(rest));
    const auto offset = [&] { return number<int>(take_field(rest)); };
    NativeBody body{offset(), offset(), offset(), offset(), offset()};
    require_glossary(body.valid() && rest.size() == 24 && rest.starts_with("fnv1a64:") &&
                     rest.substr(8).find_first_not_of("0123456789abcdef") == rest.npos);
    body.span_hash = rest;
    return {file, std::move(body)};
}
}

void SourceTerminology::build(sqlite3* db, const RuntimeOptions& options,
                              const std::map<std::string, std::string>& sources) {
    SourcePassageQuery tokenizer(db, "", false, false);
    std::vector<const std::string*> paths;
    paths.reserve(sources.size());
    for (const auto& [path, hash] : sources) paths.push_back(&path);
    std::size_t total = 0, bytes = 0, records = 0;
    GeneratedInput input(options, options.out_root / kSourceGlossaryFile);
    char row[514];
    int previous_end = 0;
    while (input.getline(row, sizeof(row))) {
        // gcount includes the delimiter. Reject partial rows and embedded NULs.
        require_glossary(!input.eof() && input.gcount() > 1);
        const auto offset = bytes;
        bytes += static_cast<std::size_t>(input.gcount());
        require_glossary(bytes <= kGlossaryBytes && ++records <= kGlossaryNames);
        auto rest = std::string_view(row, static_cast<std::size_t>(input.gcount()) - 1);
        if (rest.starts_with('^')) {
            const auto entry = location(rest);
            require_glossary(entry.file < paths.size() && entry.last - entry.first < MethodOpening::member_lines);
            const auto* path = paths[entry.file];
            const auto owner = member_file_stem(*path);
            require_glossary(!owner.empty() && is_ascii_upper(owner.front()));
            const auto key = std::string(owner) + "." + std::string(entry.name);
            const auto [at, unique] = openings.emplace(key, Opening{path, entry.first, entry.last,
                "fnv1a64:" + std::string(entry.digest)});
            if (!unique) at->second.path = nullptr;
            continue;
        }
        require_glossary(openings.empty());
        if (rest.starts_with('~')) {
            const auto [file, body] = body_location(rest);
            require_glossary(file < paths.size());
            if (body_files.empty() || body_files.back().ordinal != file) {
                require_glossary(body_files.empty() || body_files.back().ordinal < file);
                body_files.push_back({paths[file], file, static_cast<unsigned>(offset), 0});
                previous_end = 0;
            }
            require_glossary(body.begin >= previous_end && ++body_files.back().count <= NativeBody::per_file);
            previous_end = body.end;
            continue;
        }
        require_glossary(body_files.empty());
        if (rest.starts_with('@')) {
            const auto entry = location(rest);
            require_glossary(entry.file < paths.size());
            if (files.empty() || entry.file != files.back().ordinal) {
                require_glossary(files.empty() || files.back().ordinal < entry.file);
                files.push_back({paths[entry.file], entry.file, static_cast<unsigned>(positions.size())});
            } else require_glossary(positions.back().line <= entry.line);
            positions.push_back({entry.line, static_cast<unsigned>(offset)});
            continue;
        }
        require_glossary(files.empty());
        const auto take = [&] { return take_field(rest); };
        const auto path = number(take());
        const auto line = number(take());
        const auto end_line = number(take());
        const auto flags = number<BehaviorMask>(take());
        require_glossary(flags ? end_line >= line && end_line <= 2097152 : !end_line);
        const auto caller = take();
        require_glossary(caller.size() <= 64 && caller.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == caller.npos);
        const auto name = take();
        require_glossary(path < paths.size() && line > 0 && line <= 2097152 && name.size() >= 4 && name.size() <= 80 &&
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == name.npos &&
            rest.find_first_not_of("abcdefghijklmnopqrstuvwxyz ") == rest.npos);
        if (!source_implementation_candidate(*paths[path])) continue;
        auto spelling = tokenizer.split_case(name);
        const auto words = tokenizer.tokenize(spelling);
        if (words.size() > 12) continue;
        const auto id = static_cast<unsigned>(names.size());
        if (!names.empty() && std::tie(*names.back().path, names.back().line) > std::tie(*paths[path], line))
            ordered_names = false;
        names.push_back({paths[path], std::string(name), static_cast<int>(line),
                         static_cast<std::uint8_t>(words.size()), flags != 0});
        if (flags) {
            const auto repeated = [&] {
                if (behaviors.empty()) return false;
                const auto& previous = names[behaviors.back().id];
                return previous.path == paths[path] && previous.line == static_cast<int>(line) && previous.spelling == name;
            };
            if (!repeated()) {
                std::replace(spelling.begin(), spelling.end(), '_', ' ');
                const auto roles = words.size() > 1 && std::popcount(flags) >= 3 ?
                    behavior_subjects(behavior_word(spelling).all) : 0;
                behaviors.push_back({flags, roles, id, static_cast<int>(end_line)});
                if (!caller.empty()) callers.emplace(id, caller);
            }
        }
        const auto index = [&](const auto& tokens, unsigned flag) {
            for (const auto& token : tokens) {
                if (token.stem.size() < 2 || token.stem.size() > 48) continue;
                auto& list = postings[token.stem];
                if (!list.empty() && (list.back() & ~description_bit) == id) continue;
                if (list.size() <= max_frequency) { list.push_back(id | flag); ++total; }
            }
        };
        index(words, 0);
        if (!rest.empty()) index(tokenizer.tokenize(rest), description_bit);
        if (total > max_postings) {
            // No partial vocabulary: missing declarations can conceal ties.
            *this = {};
            return;
        }
    }
    require_glossary(input.eof() && !input.bad() && bytes);
    const auto order = [&](const Behavior& a, const Behavior& b) {
        const auto& l = names[a.id];
        const auto& r = names[b.id];
        return std::tie(*l.path, l.line) < std::tie(*r.path, r.line);
    };
    if (!std::is_sorted(behaviors.begin(), behaviors.end(), order))
        std::sort(behaviors.begin(), behaviors.end(), order);
}

const SourceTerminology::Opening* SourceTerminology::method_opening(std::string_view qualified) const {
    const auto found = openings.find(qualified);
    return found == openings.end() || !found->second.path ? nullptr : &found->second;
}

std::vector<SourceTerminology::Declaration> SourceTerminology::declarations(
        const RuntimeOptions& options, std::string_view path, int first, int last, std::size_t& remaining) const {
    if (first < 1 || first > last || !remaining) return {};
    const auto file = std::lower_bound(files.begin(), files.end(), path,
        [](const File& entry, std::string_view target) { return *entry.path < target; });
    if (file == files.end() || *file->path != path) return {};
    const auto end = file + 1 == files.end() ? positions.end() : positions.begin() + (file + 1)->first;
    const auto begin = std::lower_bound(positions.begin() + file->first, end, first,
        [](const Position& pos, int line) { return pos.line < line; });
    const auto stop = std::upper_bound(begin, end, last,
        [](int line, const Position& pos) { return line < pos.line; });
    const auto count = static_cast<std::size_t>(stop - begin);
    if (!count || count > remaining) return {};
    remaining -= count;

    // Read only the chosen interval. The offsets and file ordinals belong
    // to the same verified publication as the original vocabulary.
    GeneratedInput input(options, options.out_root / kSourceGlossaryFile);
    std::size_t offset = begin->offset;
    input.seekg(static_cast<std::streamoff>(offset));
    std::vector<Declaration> result;
    result.reserve(count);
    char row[514];
    for (auto at = begin; at != stop; ++at) {
        require_glossary(at->offset == offset && input.getline(row, sizeof(row)) && !input.eof());
        offset += static_cast<std::size_t>(input.gcount());
        const auto entry = location(std::string_view(row, static_cast<std::size_t>(input.gcount()) - 1));
        require_glossary(entry.file == file->ordinal && entry.line == at->line);
        result.push_back({std::string(entry.name), "fnv1a64:" + std::string(entry.digest), entry.first, entry.last});
    }
    return result;
}

std::optional<std::vector<NativeBody>> SourceTerminology::native_bodies(
        const RuntimeOptions& options, std::string_view path, std::size_t& remaining) const {
    const auto file = std::lower_bound(body_files.begin(), body_files.end(), path,
        [](const BodyFile& item, auto key) { return *item.path < key; });
    std::vector<NativeBody> bodies;
    if (file == body_files.end() || *file->path != path) return bodies;
    if (file->count > remaining) return {};
    remaining -= file->count;
    GeneratedInput input(options, options.out_root / kSourceGlossaryFile);
    input.seekg(file->offset);
    bodies.reserve(file->count);
    char row[514];
    for (unsigned i = 0; i < file->count; ++i) {
        require_glossary(input.getline(row, sizeof(row)) && !input.eof());
        auto [ordinal, body] = body_location(std::string_view(row, static_cast<std::size_t>(input.gcount()) - 1));
        require_glossary(ordinal == file->ordinal && (bodies.empty() || bodies.back().end <= body.begin));
        bodies.push_back(std::move(body));
    }
    return bodies;
}

// A typed script binding can have an exact syntax range in the graph
// without a separate callable fact. Probe only round-trippable spellings.
// Both a resolved site targeting that range and a unique owner at that
// same location are required. Never accept a partial glossary match.
static std::optional<SourceVocabulary::Target> graph_declaration(
        const SourceGraph& graph, const std::string& spelling) {
    std::string camel, snake = spelling;
    std::replace(snake.begin(), snake.end(), ' ', '_');
    bool upper = false;
    for (char ch : spelling) {
        if (ch == ' ') { upper = true; continue; }
        camel += upper && is_ascii_lower(ch) ? static_cast<char>(ch - 'a' + 'A') : ch;
        upper = false;
    }
    if (camel.empty() || !is_ascii_lower(camel.front())) return {};
    auto pascal = camel;
    pascal.front() = static_cast<char>(pascal.front() - 'a' + 'A');
    std::optional<SourceVocabulary::Target> result;
    const auto& ids = graph.calls_by_owner;
    for (const auto& name : {camel, pascal, snake}) {
        const auto it = std::lower_bound(ids.begin(), ids.end(), name,
            [&](auto id, const auto& token) { return graph.links[id].source_symbol < token; });
        if (it == ids.end() || graph.links[*it].source_symbol != name) continue;
        const auto& edge = graph.links[*it];
        if (result || edge.source_start_line <= 0 || !source_implementation_candidate(edge.path) ||
            !graph.unique_call_owner(name, edge.path, edge.source_start_line)) return {};
        const auto incoming = graph.incoming.find(edge.path);
        if (incoming == graph.incoming.end() || incoming->second.size() > 512 ||
            !std::any_of(incoming->second.begin(), incoming->second.end(), [&](auto id) {
                const auto& link = graph.links[id];
                return link.kind == "source-call" && link.status == "resolved" && link.target == name &&
                    link.resolution.range_origin == "syntax-declaration" && link.target_start_line == edge.source_start_line &&
                    link.target_end_line >= link.target_start_line && link.path != edge.path;
            })) return {};
        result = SourceVocabulary::Target{edge.path, name, edge.source_start_line};
    }
    return result;
}

// Definitions need not have any incoming calls. A selective posting is
// complete for the exact spelling even if other stems were too frequent.
const std::vector<unsigned>* SourceTerminology::selective_names(
        const SourcePassageQuery& parser, std::string_view subject) const {
    const std::vector<unsigned>* shortest = nullptr;
    for (const auto& word : parser.tokenize(parser.split_case(subject))) {
        const auto it = postings.find(word.stem);
        if (it == postings.end() || it->second.size() > max_frequency) continue;
        if (!shortest || it->second.size() < shortest->size()) shortest = &it->second;
    }
    return shortest;
}

std::optional<SourceVocabulary::Target> SourceTerminology::exact_declaration(
        sqlite3* db, std::string_view subject) const {
    if (names.empty() || subject.size() < 4 || subject.size() > 80) return {};
    SourcePassageQuery parser(db, "", false, false);
    const auto* shortest = selective_names(parser, subject);
    if (!shortest) return {};
    const Name* found = nullptr;
    for (const auto id : *shortest) {
        if (id & description_bit) continue;
        const auto& entry = names[id];
        if (entry.spelling != subject) continue;
        if (found && (found->path != entry.path || found->line != entry.line)) return {};
        found = &entry;
    }
    if (!found) return {};
    return SourceVocabulary::Target{*found->path, found->spelling, found->line};
}

std::vector<SourceVocabulary::Target> SourceTerminology::native_candidates(
        sqlite3* db, std::string_view subject, std::string_view file) const {
    if (names.empty() || subject.size() < 4 || subject.size() > 96) return {};
    SourcePassageQuery parser(db, "", false, false);
    const auto* shortest = selective_names(parser, subject);
    if (!shortest) return {};
    const bool spoken = subject.find(' ') != subject.npos;
    const auto phrase = spoken ? to_lower(compact_whitespace(std::string(subject))) : std::string{};
    std::vector<SourceVocabulary::Target> result;
    for (const auto id : *shortest) {
        if (id & description_bit) continue;
        const auto& entry = names[id];
        if (!file.empty() && file != *entry.path) continue;
        if (spoken) {
            auto words = to_lower(parser.split_case(entry.spelling));
            std::replace(words.begin(), words.end(), '_', ' ');
            if (words != phrase) continue;
        } else if (entry.spelling != subject) continue;
        // Never resolve a cross-language or spelling collision by insertion
        // order. Keep the lexical route when the bounded set cannot fit.
        if (!source_native_path(*entry.path) || (!result.empty() && result.front().name != entry.spelling)) return {};
        SourceVocabulary::Target hint{*entry.path, entry.spelling, entry.line};
        // A recorded range can bound the parse, never replace it. Other
        // declarations only carry a start and use the fixed prefix budget.
        if (entry.has_body) {
            for (const auto& range : overlapping(*entry.path, entry.line, entry.line, false))
                if (range.first == entry.line && range.name == entry.spelling)
                    hint.end_line = range.last;
        }
        if (std::find(result.begin(), result.end(), hint) != result.end()) continue;
        if (result.size() == 4) return {};
        result.push_back(hint);
    }
    return result;
}

std::optional<SourceVocabulary::Target> SourceTerminology::spoken_declaration(
        sqlite3* db, std::string_view phrase, const SourceGraph& graph) const {
    if (names.empty() || phrase.size() > 128) return {};
    SourcePassageQuery parser(db, "", false, false);
    const auto spelling = to_lower(compact_whitespace(std::string(phrase)));
    const auto words = parser.tokenize(spelling);
    if (words.size() < 3 || words.size() > 6) return {};
    const std::vector<unsigned>* shortest = nullptr;
    std::set<std::string> distinct;
    for (const auto& word : words) {
        if (word.stem.size() < 2) continue;
        distinct.insert(word.stem);
        const auto it = postings.find(word.stem);
        if (it == postings.end()) continue;
        if (!shortest || it->second.size() < shortest->size()) shortest = &it->second;
    }
    if (distinct.size() < 3 || (shortest && shortest->size() > max_frequency)) return {};
    const auto matches = [&](std::string_view name) {
        auto split = to_lower(parser.split_case(name));
        std::replace(split.begin(), split.end(), '_', ' ');
        return split == spelling;
    };
    // Postings nominate candidates only. Stemming, token reordering or an
    // abbreviation cannot establish a declaration's identity.
    std::optional<SourceVocabulary::Target> result;
    if (shortest) for (const auto id : *shortest) {
        if (id & description_bit) continue;
        const auto& entry = names[id];
        if (entry.words != words.size() || !matches(entry.spelling)) continue;
        SourceVocabulary::Target match{*entry.path, entry.spelling, entry.line};
        if (result && *result != match) return {};
        result = std::move(match);
    }
    if (result) return result;
    const auto target = graph_declaration(graph, spelling);
    return target && matches(target->name) ? target : std::nullopt;
}

bool SourceTerminology::has_competing_declaration(const SourcePassageQuery& query, std::string_view name,
                                                  std::string_view path, int line) const {
    // A second function can exist without a resolved outgoing edge. Every
    // indexed declaration with this spelling shares the same name postings.
    const std::vector<unsigned>* shortest = nullptr;
    for (const auto& token : query.tokenize(query.split_case(name))) {
        const auto it = postings.find(token.stem);
        if (it != postings.end() && (!shortest || it->second.size() < shortest->size())) shortest = &it->second;
    }
    if (!shortest) return false;
    if (shortest->size() > max_frequency) return true;
    for (auto id : *shortest) {
        if (id & description_bit) continue;
        const auto& entry = names[id];
        if (entry.spelling == name && (*entry.path != path || entry.line != line)) return true;
    }
    return false;
}

// A partition can begin in a declaration whose signature ended in the
// previous partition. Only consult the immediately preceding owner.
std::vector<SourceTerminology::Range> SourceTerminology::overlapping(
        std::string_view path, int first, int last, bool include_starts) const {
    auto it = std::lower_bound(behaviors.begin(), behaviors.end(), first, [&](const auto& entry, int line) {
        const auto& owner = names[entry.id];
        return *owner.path == path ? owner.line < line : *owner.path < path;
    });
    if (it != behaviors.begin()) {
        const auto prior = std::prev(it);
        if (*names[prior->id].path == path && prior->end_line >= first) it = prior;
    }
    std::vector<Range> ranges;
    for (; it != behaviors.end(); ++it) {
        const auto& name = names[it->id];
        if (*name.path != path || name.line > last) break;
        if (ranges.size() == 64) return {};
        ranges.push_back({name.spelling, name.line, it->end_line, it->traits});
    }
    if (include_starts && ordered_names) {
        // Reuse the immutable name order. An index of behavior flags alone
        // omits short converters and signatures preceded by a template.
        auto name = std::lower_bound(names.begin(), names.end(), first, [&](const Name& entry, int line) {
            return *entry.path == path ? entry.line < line : *entry.path < path;
        });
        std::size_t visited = 0;
        for (; name != names.end() && *name->path == path && name->line <= last; ++name) {
            if (++visited > 64) return {};
            if (std::any_of(ranges.begin(), ranges.end(), [&](const Range& range) {
                return range.first == name->line && range.name == name->spelling;
            })) continue;
            if (ranges.size() == 64) return {};
            ranges.push_back({name->spelling, name->line, 0});
        }
        std::sort(ranges.begin(), ranges.end(), [](auto& a, auto& b) { return a.first < b.first; });
    }
    return ranges;
}

std::optional<SourceVocabulary::Target> SourceTerminology::behavior_target(const SourcePassageQuery& query) const {
    if (!query.behavior || query.has_operation()) return {};
    const Behavior* winner = nullptr;
    int best = 0, runner_up = 0;
    // Select the best structural matches first. Unrelated common guards
    // do not consume a slot or crowd a more specific match out of the list.
    constexpr std::size_t max_candidates = 64;
    int strongest = 0;
    std::size_t eligible = 0;
    const Behavior* described = nullptr;
    bool ambiguous_description = false;
    for (const auto& entry : behaviors) {
        const auto matched = query.behavior & entry.traits;
        if (std::popcount(matched) < 2) continue;
        // A compound subject can identify a guard whose individual checks
        // are common. Keep the subject separate from the observed operations.
        const auto roles = entry.name_roles & query.behavior;
        if (std::popcount(roles) >= 2 && specific_behaviors(roles & ~matched) &&
            std::popcount(matched) >= 3 && std::popcount(matched & ~roles) >= 2) {
            ambiguous_description |= described != nullptr;
            described = &entry;
        }
        const auto score = behavior_score(query.behavior, entry.traits);
        if (score > 0) ++eligible;
        strongest = std::max(strongest, score);
    }
    if (described && !ambiguous_description) {
        const auto& name = names[described->id];
        return SourceVocabulary::Target{*name.path, name.spelling, name.line,
                                        query.behavior & described->traits, described->end_line, true};
    }
    // A single specific operation plus a guard is not enough by itself.
    // If no stronger shape exists, require *all* requested specific
    // operations in the body and independent evidence on its own declaration.
    const auto required = specific_behaviors(query.behavior);
    const bool corroborate = !strongest && std::popcount(required) == 1;
    if (!strongest && !corroborate) return {};
    // Compare every eligible owner when the entire set fits. Otherwise a
    // high-scoring utility without any subject can suppress the real owner.
    const auto minimum = eligible > max_candidates ? std::max(1, strongest - 4) : 1;
    std::size_t considered = 0;
    for (const auto& entry : behaviors) {
        const auto matched = query.behavior & entry.traits;
        if (std::popcount(matched) < 2) continue;
        const auto base = behavior_score(query.behavior, entry.traits);
        if (corroborate) {
            // Two nouns (for instance a file and a data format) do not
            // establish what the implementation actually does.
            if ((matched & required) != required || !(matched & ~required & ~behavior_subjects(matched))) continue;
        } else if (base < minimum) continue;
        if (++considered > max_candidates) return {};
        const auto& name = names[entry.id];
        // Names that restate the same operation cannot also count as
        // independent evidence for a subject. A caller can corroborate a
        // subject but cannot lend its own operations to the callee.
        const auto owner = callers.find(entry.id);
        auto file = std::string_view(*name.path);
        file.remove_prefix(file.rfind('/') + 1);
        file = file.substr(0, file.rfind('.'));
        std::uint32_t subject = 0;
        bool named = false, named_exactly = false, related = false;
        bool named_subject = false;
        const auto observe = [&](std::string_view value, bool method) {
            auto words = query.split_case(value);
            std::replace(words.begin(), words.end(), '_', ' ');
            for (const auto& token : query.tokenize(words)) {
                const auto word = std::string_view(words).substr(token.begin, token.end - token.begin);
                const auto topic = behavior_word(word);
                if (word.size() < 3) continue;
                SourceConcepts::Support found;
                query.concepts().count(token.stem, found);
                if (found.exact && (behavior_subjects(topic.all) & query.behavior & ~matched))
                    named_subject = true;
                if (topic.specific) {
                    if (method && (topic.specific & matched)) {
                        named = true;
                        named_exactly |= found.exact != 0;
                    }
                    continue;
                }
                // A general operation (e.g. inventory / enumerate) can
                // corroborate three body signals, never replace one of them.
                if (method && (topic.all & matched)) {
                    related = true;
                    continue;
                }
                subject |= found.exact;
            }
        };
        observe(name.spelling, true);
        observe(file, false);
        if (corroborate) {
            if (!named_subject) continue;
            // Refuse an ambiguous pair even if one spelling looks closer.
            if (winner) return {};
            winner = &entry;
            continue;
        }
        if (owner != callers.end()) observe(owner->second, false);
        const bool general_name = related && matched == query.behavior;
        if (!named && ((!subject && !general_name) || std::popcount(matched) < 3)) continue;
        if (base < strongest - 4 && (!named || !subject)) continue;
        // Several operation words in one name are a single corroborating
        // field. An independent subject is worth more than a small change
        // in the density of the same operations.
        const int name_score = named_exactly ? 10 : named ? 8 : 0;
        const int score = base + 5 * std::min(2, std::popcount(subject)) + name_score;
        if (score > best) { runner_up = best; best = score; winner = &entry; }
        else runner_up = std::max(runner_up, score);
    }
    if (!winner || (!corroborate && best - runner_up < 4)) return {};
    const auto& name = names[winner->id];
    return SourceVocabulary::Target{*name.path, name.spelling, name.line,
                                    query.behavior & winner->traits, winner->end_line};
}

// A secondary snippet, never a binding. Intersect name postings before
// inspecting any bodies. Ignore repetition, documentation and dense terms.
SourceTerminology::NameHints SourceTerminology::name_hints(
        const SourcePassageQuery& query, std::span<const std::string> selected) const {
    if (query.words.size() < 3 || query.words.size() > 16 || query.has_constraint() ||
        query.words.contains("test") || query.words.contains("spec") || query.words.contains("mock")) return {};
    std::unordered_map<unsigned, unsigned> votes;
    std::size_t work = 0;
    for (const auto& [stem, ordinal] : query.words) {
        const auto it = postings.find(stem);
        if (it == postings.end() || it->second.size() > max_frequency) continue;
        work += it->second.size();
        if (work > 2048) return {};
        for (auto id : it->second)
            if (!(id & description_bit)) votes[id] |= 1u << ordinal;
    }
    NameHints hints;
    // Unclassified names are a separate, optional tier. A dense list
    // must never evict owners with indexed bodies or select a prefix.
    std::array<NameHints::Owner, 8> starts{};
    std::size_t count_starts = 0;
    bool overflow = false;
    const Name* winner = nullptr;
    int best = 0;
    bool tied = false;
    for (auto [id, mask] : votes) {
        const auto& entry = names[id];
        const int count = std::popcount(mask);
        if (count < 2) continue;
        // A partial name cannot replace a declaration hit. It can still
        // nominate a body for a separate syntax check in an admitted file.
        if (!selected.empty() && !overflow) {
            // A name-only start outside the lead needs a more specific
            // subject and independent evidence of the requested operation.
            const auto actions = query.guard_goal().actions;
            const bool secondary = entry.has_body || (actions && std::popcount(mask & ~actions) >= 3);
            const auto eligible = secondary ? selected : selected.first(1);
            const auto file = std::find(eligible.begin(), eligible.end(), *entry.path);
            if (file != eligible.end()) {
                const NameHints::Owner owner{static_cast<std::size_t>(file - eligible.begin()), entry.spelling, entry.line};
                if (!entry.has_body) {
                    if (count_starts < starts.size()) starts[count_starts] = owner;
                    ++count_starts;
                } else if (hints.owners.size() == 64) {
                    overflow = true;
                    hints.owners.clear();
                } else hints.owners.push_back(owner);
            }
        }
        if (static_cast<unsigned>(count + 1) < entry.words) continue;
        const auto file = std::string_view(*entry.path);
        // A prototype and its definition can have identical names.
        if (file.ends_with(".h") || file.ends_with(".hpp") || file.ends_with(".d.ts")) continue;
        // Permit a reversal for close concepts ("totals of each cart").
        // Widely separated words in reverse order are weak evidence.
        if (count == 2) {
            const auto tokens = query.tokenize(query.split_case(entry.spelling));
            std::optional<std::size_t> prior;
            bool supported = false;
            for (const auto& token : tokens) {
                const auto word = query.words.find(token.stem);
                if (word == query.words.end()) continue;
                if (prior && *prior != word->second && *prior <= word->second + 2) supported = true;
                prior = word->second;
            }
            if (!supported) continue;
        }
        const int score = 3 * count - static_cast<int>(entry.words);
        if (score > best) { winner = &entry; best = score; tied = false; }
        else if (score == best && (winner->path != entry.path || winner->line != entry.line ||
                                   winner->spelling != entry.spelling)) tied = true;
    }
    if (!overflow && count_starts <= starts.size() && hints.owners.size() + count_starts <= 64)
        hints.owners.insert(hints.owners.end(), starts.begin(), starts.begin() + count_starts);
    if (winner && !tied) hints.compound = SourceVocabulary::Target{*winner->path, winner->spelling, winner->line};
    return hints;
}

// A short description cannot nominate a new file. Within the lexical
// results, a two-part name must spell the exact object after the action.
std::optional<SourceVocabulary::Target> SourceTerminology::short_name(const SourcePassageQuery& query) const {
    if (query.leading_family.empty()) return {};
    const auto posting = postings.find(query.object_stem);
    if (posting == postings.end() || posting->second.size() > max_frequency) return {};
    const Name* winner = nullptr;
    for (const auto id : posting->second) {
        if (id & description_bit) continue;
        const auto& entry = names[id];
        if (entry.words != 2) continue;
        const auto tokens = query.tokenize(query.split_case(entry.spelling));
        if (tokens.size() != 2 || tokens.back().stem != query.object_stem ||
            std::none_of(query.leading_family.begin(), query.leading_family.end(),
                         [&](const auto& word) { return word.stem == tokens.front().stem; })) continue;
        if (winner && (winner->path != entry.path || winner->line != entry.line ||
                       winner->spelling != entry.spelling)) return {};
        winner = &entry;
    }
    if (!winner) return {};
    return SourceVocabulary::Target{*winner->path, winner->spelling, winner->line};
}

std::optional<SourceVocabulary::Target> SourceTerminology::select(const SourcePassageQuery& query) const {
    const auto& plan = query.concepts();
    if (!plan.active() || names.empty()) return {};
    struct Votes { SourceConcepts::Support name, description; };
    std::unordered_map<unsigned, Votes> candidates;
    bool frequent = false;
    for (const auto& [stem, group] : plan.labels) {
        const auto hit = postings.find(stem);
        if (hit == postings.end()) continue;
        if (hit->second.size() > max_frequency) { frequent = true; continue; }
        for (const auto posting : hit->second) {
            auto& votes = candidates[posting & ~description_bit];
            ((posting & description_bit) ? votes.description : votes.name).include(group);
        }
        if (candidates.size() > 2048) return {};
    }
    const Name* winner = nullptr;
    int best = 0;
    bool tied = false;
    for (auto& [id, evidence] : candidates) {
        // Broad words cannot nominate a declaration. Count them only on a
        // name already supported by two independent, selective concepts.
        if (std::popcount(evidence.name.groups | evidence.description.groups) < 2) continue;
        const auto& entry = names[id];
        if (frequent) evidence.name = query.terms(entry.spelling);
        const int direct = std::popcount(evidence.name.exact);
        const int named = std::popcount(evidence.name.groups);
        const int explained = std::popcount(evidence.description.groups & ~evidence.name.groups);
        const int exact = std::popcount(evidence.description.exact & ~evidence.name.groups);
        // A relation word describes the question, not the owner. Discount
        // one such word only for a complete, contiguous, literal spelling.
        const bool spoken = direct >= 3 && direct == named && static_cast<unsigned>(direct) == entry.words &&
            query.spells_caller(entry.spelling);
        const bool name_fit = named >= 3 && direct >= 2 && static_cast<unsigned>(named) == entry.words &&
            static_cast<std::size_t>(named * 2 + spoken) >= plan.size();
        const bool meaning_fit = explained >= 2 && exact >= 1 && named + explained >= 3 && direct + exact >= 2 &&
            static_cast<std::size_t>((named + explained) * 2) >= plan.size();
        // A complete short name may be specific only in its module.
        // Count the filename once, never its extension or parent paths.
        int score = 3 * named + 2 * direct + 2 * explained + exact;
        if (!name_fit && !meaning_fit) {
            if (named < 2 || direct < 2 || static_cast<unsigned>(named) != entry.words ||
                static_cast<std::size_t>((named + 1) * 2) < plan.size()) continue;
            std::string_view file(*entry.path);
            file.remove_prefix(file.rfind('/') + 1);
            if (!(query.terms(file.substr(0, file.rfind('.'))).exact & ~evidence.name.groups)) continue;
            score = 3 * named + 1;
        }
        if (score > best) { winner = &entry; best = score; tied = false; }
        else if (score == best && (winner->path != entry.path || winner->line != entry.line ||
                 winner->spelling != entry.spelling)) tied = true;
    }
    if (tied) return {};
    if (winner) return SourceVocabulary::Target{*winner->path, winner->spelling, winner->line};
    if (auto target = behavior_target(query)) return target;
    // The verb can differ while the compound subject is spelled out in
    // the question. Only a unique contiguous phrase in the declaration
    // itself can supply a fallback. Descriptions never vote in this pass.
    for (const auto& [id, evidence] : candidates) {
        const auto direct = std::popcount(evidence.name.exact);
        const auto& entry = names[id];
        if (direct < 2 || static_cast<unsigned>(direct + 1) != entry.words ||
            static_cast<std::size_t>(direct * 2) < plan.size()) continue;
        if (!query.spells_compound(entry.spelling, static_cast<std::size_t>(direct))) continue;
        if (winner && (winner->path != entry.path || winner->line != entry.line ||
                       winner->spelling != entry.spelling)) return {};
        winner = &entry;
    }
    if (!winner) return {};
    return SourceVocabulary::Target{*winner->path, winner->spelling, winner->line};
}
} // namespace shin::context
