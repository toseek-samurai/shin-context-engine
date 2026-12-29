#include "source_query_plan.h"
#include "context_internal.h"
#include "source_read.h"
#include "source_relations.h"
#include "source_routing.h"
#include "source_syntax.h"

#include <algorithm>
#include <re2/re2.h>
#include <span>

namespace shin::context {
std::optional<PropertyQuestion> PropertyQuestion::parse(std::string_view question, const SourceQueryPlan& plan) {
    if (question.size() > 512 || question.find('.') == question.npos ||
        plan.context_intent != QuestionIntent::implementation || plan.input.incoming_terms ||
        plan.input.workspace_configuration || plan.input.operation || plan.preference.prefers_files() ||
        !plan.preference.target_file.empty() || !plan.preference.declarations.empty()) return {};
    static const re2::RE2 property(R"(\b([a-z][a-zA-Z0-9]{1,47})\.([a-z][a-zA-Z0-9]{2,63})\b)");
    static const re2::RE2 writing(
        R"((?i)\b(?:assembl\w*|populat\w*|inject\w*|propagat\w*|assign\w*|build\w*|built|sets?|setting|writ\w*|written|fill\w*)\b)");
    static const re2::RE2 exclude(
        R"((?i)\b(?:documentation|documented|docs?|examples?|samples?|specs?|tests?|fixtures?|mocks?|instead|except|excluding|without|never|not)\b)");
    std::string_view object, key;
    auto rest = question;
    if (!re2::RE2::FindAndConsume(&rest, property, &object, &key) ||
        re2::RE2::PartialMatch(rest, property) || (rest.size() > 1 && rest.front() == '.') ||
        (object.data() != question.data() && object.data()[-1] == '.') ||
        rest.starts_with("(") || question.find_first_of("/\\") != question.npos ||
        !re2::RE2::PartialMatch(question, writing) || re2::RE2::PartialMatch(question, exclude)) return {};
    return PropertyQuestion{std::string(object), object == "ctx" ? "context" : std::string(object), std::string(key)};
}

std::string PropertyQuestion::expression() const {
    // A narrow posting nomination. Only the full parse establishes a write.
    return "(\"set " + key + "\" OR \"put " + key + "\") AND (\"" + object + "\" OR \"" + expanded + "\") AND \"java\"";
}

std::optional<std::string_view> PropertyQuestion::writer(std::string_view fragment) const {
    std::string_view name, field, result;
    while (next_java_key_write(fragment, name, field)) {
        if (field != key) continue;
        bool match = name == object || name == expanded;
        if (name.size() > expanded.size()) {
            const auto tail = name.substr(name.size() - expanded.size());
            match |= is_ascii_upper(tail.front()) && to_lower(std::string(tail)) == expanded;
        }
        if (!match) continue;
        if (!result.empty()) return {};
        result = name;
    }
    return result;
}

namespace {
// Follow at most four static hops whose *whole* final word is the key.
// The first hop may be deferred inside the setter. Subsequent hops need
// an exact caller identity. Two sites for one declaration share a slot.
bool about_key(std::string_view name, std::string_view key) {
    if (name == key) return true;
    if (name.size() <= key.size()) return false;
    const auto tail = name.substr(name.size() - key.size());
    return is_ascii_upper(tail.front()) && tail.front() - 'A' == key.front() - 'a' &&
           tail.substr(1) == key.substr(1);
}

struct PropertyFile {
    std::string text;
    std::vector<std::size_t> lines;
};

struct PropertyRange {
    std::string path;
    int first, last;
    std::size_t begin, end;

    static constexpr int line_limit = 24;
    static constexpr std::size_t byte_limit = 640;

    bool merge(const PropertyRange& other, std::string_view text) {
        const auto& left = begin < other.begin ? *this : other;
        const auto& right = begin < other.begin ? other : *this;
        if (left.end > right.begin || right.end - left.begin > byte_limit ||
            right.last - left.first >= line_limit ||
            text.substr(left.end, right.begin - left.end).find_first_not_of(" \t\r\n") != text.npos) return false;
        first = left.first;
        last = right.last;
        begin = left.begin;
        end = right.end;
        return true;
    }
};

// Traversal has its own bounded list. Only compact it after all probes,
// so a merge cannot buy another hop or conceal an already visited site.
Json property_rows(std::vector<PropertyRange>& sites, const std::map<std::string, PropertyFile>& files,
                   const std::map<std::string, std::string>& sources) {
    std::vector<PropertyRange> selected;
    selected.reserve(sites.size());
    for (auto& site : sites) {
        // The first two sites fit. For a third try each pair, preserving
        // traversal order and dropping the newest site if no pair fits.
        const auto same = [&](const auto& prior) { return prior.path == site.path; };
        auto a = std::find_if(selected.begin(), selected.end(), same);
        auto b = a == selected.end() ? a : std::find_if(a + 1, selected.end(), same);
        if (b != selected.end()) {
            const auto& text = files.at(site.path).text;
            if (a->merge(*b, text)) selected.erase(b);
            else {
                if (!b->merge(site, text)) a->merge(site, text);
                continue;
            }
        }
        selected.push_back(std::move(site));
    }
    Json out = Json::array();
    for (const auto& site : selected) {
        const std::string_view text = files.at(site.path).text;
        out.push_back({{"path", site.path}, {"start_line", site.first}, {"end_line", site.last},
            {"byte_start", site.begin}, {"byte_end", site.end},
            {"span_hash", fnv1a64(text.substr(site.begin, site.end - site.begin))},
            {"source_content_hash", sources.at(site.path)}, {"range_origin", "implementation-detail"}});
    }
    return out;
}
}

void PropertySites::remember(const std::string& canonical, const std::vector<JavaKeyWrite>& sites) {
    for (const auto& site : sites) {
        const auto current = std::span(entries).first(used);
        if (std::any_of(current.begin(), current.end(), [&](const Entry& e) {
            return e.path == &canonical && e.write.receiver.offset == site.receiver.offset;
        })) continue;
        entries[next] = {&canonical, site, {}};
        next = (next + 1) % entries.size();
        used = std::min(used + 1, entries.size());
    }
}

PropertySites::Entry* PropertySites::lookup(const std::string& canonical, std::string_view verified,
                                            std::string_view receiver, std::string_view key) {
    const auto find = [&]() -> Entry* {
        for (auto& entry : std::span(entries).first(used)) {
            if (entry.path == &canonical && entry.write.receiver.in(verified) == receiver &&
                entry.write.key.in(verified) == key) return &entry;
        }
        return nullptr;
    };
    auto* hit = find();
    if (!hit) {
        remember(canonical, java_key_writes(verified, receiver, key));
        hit = find();
    }
    return hit && hit->write.eligible() ? hit : nullptr;
}

Json PropertyQuestion::passages(PropertySites& sites, const std::string& path, std::string_view receiver,
        const std::map<std::string, std::string>& sources, const SourceGraph& graph,
        const Read& read_file, std::size_t slots) const {
    if (!slots) return Json::array();
    std::vector<PropertyRange> rows;
    std::map<std::string, PropertyFile> files;
    const auto finish = [&] { return property_rows(rows, files, sources); };
    const auto read = [&](const std::string& file) -> const PropertyFile* {
        auto [it, fresh] = files.try_emplace(file);
        if (fresh) {
            auto content = read_file(file);
            if (!content) {
                files.erase(it);
                return nullptr;
            }
            it->second.text = std::move(*content);
            it->second.lines = source_line_offsets(it->second.text);
        }
        return &it->second;
    };
    const auto append = [&](const std::string& file, int first, int last) {
        if (first < 1 || last < first || last - first >= PropertyRange::line_limit) return false;
        const auto* source = read(file);
        if (!source) return false;
        const auto view = source_physical_view(source->text, source->lines, first, last);
        if (view.empty() || view.size() > PropertyRange::byte_limit) return false;
        const auto start = source->lines[first - 1];
        rows.push_back({file, first, last, start, start + view.size()});
        return true;
    };
    const auto* writer = read(path);
    if (!writer) return finish();
    const auto entry = sites.lookup(path, writer->text, receiver, key);
    if (!entry) return finish();
    const auto& site = entry->write;
    if (!append(path, site.first, site.last) || rows.size() == slots) return finish();
    // A same-package parameter and matching method can supply search
    // text even when the graph has no explicit import for the receiver.
    if (site.package.size) {
        const auto peer = path.substr(0, path.rfind('/') + 1) + std::string(site.parameter_type.in(writer->text)) + ".java";
        if (peer != path && sources.contains(peer) && source_implementation_candidate(peer)) {
            const auto* sibling = read(peer);
            if (!sibling) return finish();
            if (!entry->peer) entry->peer = java_key_peer(sibling->text, site, writer->text);
            if (entry->peer) append(peer, entry->peer->first, entry->peer->second);
        }
    }
    if (!site.owner_start) return finish();
    struct Place { std::string path, symbol; int first, last, owner; unsigned depth; };
    std::vector<Place> pending{{path, std::string(site.owner.in(writer->text)), site.first, site.last, site.owner_start, 0}};
    std::size_t probes = CallPath::max_probes;
    for (std::size_t i = 0; i < pending.size() && rows.size() < slots; ++i) {
        const auto from = pending[i];
        if (from.depth == CallPath::max_hops) continue;
        const auto outgoing = graph.outgoing.find(from.path);
        if (outgoing == graph.outgoing.end() || outgoing->second.size() > probes) continue;
        probes -= outgoing->second.size();
        for (auto id : outgoing->second) {
            const auto& edge = graph.links[id];
            if (edge.source_symbol != from.symbol || edge.source_start_line != from.owner ||
                edge.line < from.first || edge.line > from.last || !about_key(edge.target, key) ||
                (edge.kind != "source-call" && (i || edge.kind != "source-deferred-call")) ||
                edge.status != "resolved" || edge.resolution.range_origin != "syntax-declaration" ||
                edge.resolution.call != CallResolution::direct || !edge.resolved_path.ends_with(".java") ||
                !sources.contains(edge.resolved_path) || !source_implementation_candidate(edge.resolved_path)) continue;
            const auto& file = edge.resolved_path;
            const auto start = edge.target_start_line;
            if (std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
                return row.path == file && row.first == start;
            })) continue;
            if (!append(file, start, edge.target_end_line)) break;
            pending.push_back({file, edge.target, start, edge.target_end_line, start, from.depth + 1});
            if (rows.size() == slots) break;
        }
    }
    return finish();
}
} // namespace shin::context
