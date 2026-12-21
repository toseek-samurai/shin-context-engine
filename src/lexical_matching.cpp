#include "context_internal.h"
#include "request_scoring.h"
#include "unicode_text.h"
#include <bit>
#include <memory_resource>
#ifdef SHIN_EXPERIMENT_LEXICAL_REUSE
#include "lexical_reuse_experiment.h"
#endif

namespace shin::context {

std::vector<FieldMatchInput> section_match_fields(const SectionRow& row) {
    std::vector<FieldMatchInput> fields;
    fields.reserve(7 + row.topics.size());
    fields.emplace_back("document_id", row.document_id, 38, true);
    fields.emplace_back("heading", row.heading, 34, true);
    fields.emplace_back(row.indexed_text.empty() ? "preview" : "indexed_text",
                        row.indexed_text.empty() ? row.preview : row.indexed_text, 16, true);
    fields.emplace_back("path", row.path, 14, true);
    fields.emplace_back("status", row.status, 10, true);
    fields.emplace_back("authority_level", row.authority_level, 8, true);
    fields.emplace_back("row_type", row.row_type, 6, true);
    for (const auto& topic : row.topics) fields.emplace_back("topics", topic, 4, false);
    return fields;
}

std::vector<FieldMatchInput> fact_match_fields(const FactRow& row) {
    std::vector<FieldMatchInput> fields;
    fields.reserve(8 + row.identifier_terms.size() + row.topics.size());
    fields.emplace_back("title", row.title, 36, true);
    fields.emplace_back("summary", row.summary, 20, true);
    fields.emplace_back("id", row.id, 22, true);
    fields.emplace_back("record_type", row.record_type, 20, true);
    fields.emplace_back("path", row.path, 12, true);
    fields.emplace_back("status", row.status, 10, true);
    fields.emplace_back("area", row.area, 10, true);
    fields.emplace_back("authority_level", row.authority_level, 8, true);
    // Each reference is an independent lexical field, never a concatenated phrase.
    // Full identifier confirmation is owned by the separate Brief identity probe.
    for (const auto& identifier : row.identifier_terms) {
        fields.emplace_back("identifier_references", identifier, 32, true);
    }
    for (const auto& topic : row.topics) fields.emplace_back("topics", topic, 3, false);
    return fields;
}

bool section_has_non_body_query_match(const SectionRow& row, const PreparedTermGroups& groups,
                                     bool include_document_identity) {
    for (auto& field : section_match_fields(row)) {
        if (!field.primary || field.name == "indexed_text" || field.name == "preview") continue;
        if (!include_document_identity && (field.name == "document_id" || field.name == "path")) continue;
        for (const auto& group : groups) {
            for (const auto& term : group) {
                if (field_contains_term(field, term)) return true;
            }
        }
    }
    return false;
}

bool index_term_has_signal(std::string_view term) {
    static constexpr auto stop_terms = std::to_array<std::string_view>({
        "a", "about", "an", "and", "are", "as", "at", "be", "been", "being", "by", "can",
        "could", "did", "do", "does", "for", "from", "how", "i", "in", "into", "is", "it",
        "me", "of", "on", "or", "please", "run", "show", "tell", "the", "to", "was", "were",
        "what", "when", "where", "which", "who", "why", "will", "with", "without", "would"
    });
    static_assert(std::is_sorted(stop_terms.begin(), stop_terms.end()));
    static_assert(std::all_of(stop_terms.begin(), stop_terms.end(), [](auto term) { return term.size() <= 7; }));
    if (term.empty() || term.size() > 128 ||
        (term.size() <= 7 && std::binary_search(stop_terms.begin(), stop_terms.end(), term))) {
        return false;
    }
    if (has_non_ascii(term)) return unicode_index_term(term);
    int alnum_count = 0;
    for (char raw : term) {
        const unsigned char c = static_cast<unsigned char>(raw);
        const bool alnum = is_ascii_alnum(c);
        if (alnum) {
            ++alnum_count;
        }
        if (!alnum && !is_ascii_space(c) && c != '_' && c != '-' && c != '.' &&
            c != '/' && c != '+' && c != '#') {
            return false;
        }
    }
    if (alnum_count >= 2) {
        return true;
    }
    return term == "c++" || term == "c#";
}

struct IndexTermHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
};

using IndexTermSet = std::pmr::unordered_set<std::pmr::string, IndexTermHash, std::equal_to<>>;

template <typename Work>
void for_each_normalized_word(std::string_view text, Work&& work) {
    std::size_t start = 0;
    while (start < text.size()) {
        while (start < text.size() && is_ascii_space(static_cast<unsigned char>(text[start]))) {
            ++start;
        }
        std::size_t end = start;
        while (end < text.size() && !is_ascii_space(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        if (end > start) {
            work(text.substr(start, end - start));
        }
        start = end;
    }
}

template<class Emit>
static void add_prepared_index_term(const Emit& add, const PreparedMatchTerm& prepared, bool compact_alias) {
    add(prepared.raw);
    add(prepared.normalized);
    if (compact_alias) add(prepared.compact);
    for_each_normalized_word(prepared.normalized, add);
}

template<class Emit>
static void add_index_term(const Emit& add, std::string_view raw) {
    const PreparedMatchTerm prepared = prepare_match_term(raw);
    add_prepared_index_term(add, prepared, true);
    std::string_view previous;
    std::string compound;
    for_each_normalized_word(prepared.normalized, [&](std::string_view word) {
        if (!previous.empty()) {
            compound.assign(previous);
            compound.append(word);
            add(compound);
        }
        previous = word;
    });
    for (std::size_t slash = raw.find('/'); slash != std::string_view::npos;
         slash = raw.find('/', slash + 1)) {
        for (const auto path_part : {raw.substr(0, slash), raw.substr(slash + 1)}) {
            const auto key = unicode_casefold(path_part);
            add(key);
        }
    }
}

template<class Emit>
static std::string for_each_lexical_key(std::string_view text, bool pairs, const Emit& add) {
    PreparedMatchTerm prepared_text;
    if (text.size() <= 96) prepared_text = prepare_match_term(text);
    else prepared_text.normalized = normalize_match_text(text);
    if (pairs) {
        // Both normalizers separate words with one ASCII space. The emitter
        // consumes each view before this field's storage can move.
        std::string_view previous;
        for_each_normalized_word(prepared_text.normalized, [&](std::string_view word) {
            if (!previous.empty()) {
                add(std::string_view(previous.data(), previous.size() + 1 + word.size()));
            }
            previous = word;
        });
    }
    if (text.size() <= 96) {
        add_prepared_index_term(add, prepared_text, false);
    } else {
        for_each_normalized_word(prepared_text.normalized, add);
    }

    const std::string_view view(text);
    std::size_t segment_start = std::string_view::npos;
    bool segment_needs_preparation = false;
    for (std::size_t i = 0; i <= view.size(); ++i) {
        const bool at_end = i == view.size();
        const unsigned char c = at_end ? 0 : static_cast<unsigned char>(view[i]);
        const bool segment_char = !at_end &&
                                  (is_ascii_alnum(c) || c >= 128 || c == '_' || c == '-' || c == '+' || c == '#' || c == '.' || c == '/');
        const bool special_segment_char = c == '_' || c == '-' || c == '+' || c == '#' || c == '.' || c == '/';
        if (segment_char && segment_start == std::string_view::npos) {
            segment_start = i;
            segment_needs_preparation = special_segment_char;
        } else if (segment_char) {
            const unsigned char previous_byte = static_cast<unsigned char>(view[i - 1]);
            const bool camel_boundary =
                is_ascii_upper(c) && (is_ascii_lower(previous_byte) || is_ascii_digit(previous_byte));
            segment_needs_preparation = segment_needs_preparation || special_segment_char || camel_boundary;
        } else if (!segment_char && segment_start != std::string_view::npos) {
            if (segment_needs_preparation) {
                add_index_term(add, view.substr(segment_start, i - segment_start));
            }
            segment_start = std::string_view::npos;
            segment_needs_preparation = false;
        }
    }
    return std::move(prepared_text.normalized);
}

std::vector<std::string> lexical_match_terms(std::string_view text, bool sorted) {
    alignas(std::max_align_t) std::array<std::byte, 8192> storage;
    std::pmr::monotonic_buffer_resource memory(storage.data(), storage.size());
    IndexTermSet terms{&memory};
    terms.reserve(std::clamp<std::size_t>(text.size() / 3, 32, 256));
    for_each_lexical_key(text, true, [&](std::string_view value) {
        if (!terms.contains(value) && index_term_has_signal(value)) terms.emplace(value);
    });
    std::vector<std::string> result;
    result.reserve(terms.size());
    for (const auto& term : terms) result.emplace_back(term);
    if (sorted) std::sort(result.begin(), result.end());
    return result;
}

// ASCII case pairs share their low five bits. Collisions only admit extra
// probes. Unicode folding may introduce bytes absent from the original text.
static std::uint32_t ascii_byte_mask(std::string_view text, std::uint32_t unicode) noexcept {
    std::uint32_t mask = 0;
    unsigned char combined = 0;
    for (const unsigned char c : text) {
        mask |= std::uint32_t{1} << (c & 31);
        combined |= c;
    }
    return combined >= 128 ? unicode : mask;
}

std::uint32_t FieldKeyPlan::possible_bytes(std::string_view text) noexcept {
    // Avoid scanning long bodies up front. They may lose on field weight alone.
    constexpr auto any = ~std::uint32_t{0};
    return text.size() <= 96 ? ascii_byte_mask(text, any) : any;
}

// Only compare emitted keys against spellings of the same length that
// could start with this byte. A collision always goes to exact comparison.
static std::uint32_t initial_bit(std::string_view key) noexcept {
    return std::uint32_t{1} << (static_cast<unsigned char>(key.front()) & 31);
}

void FieldKeyPlan::bind(const PreparedTermGroups& groups) {
    // The ordinary matcher compares exactly these three spellings. Prefixes
    // can match other keys, so they require the complete vocabulary.
    std::size_t count = 0;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto& group = groups[i];
        auto common = ~std::uint32_t{0};
        for (const auto& term : group) {
            if (term.allow_prefix) return;
            for (const auto* spelling : {&term.raw, &term.normalized, &term.compact}) {
                const std::string_view key = *spelling;
                common &= ascii_byte_mask(key, 0);
                if (!index_term_has_signal(key)) continue;
                const auto end = keys_.begin() + count;
                if (std::find(keys_.begin(), end, key) != end) continue;
                if (count == keys_.size() || key.size() >= initials_by_length_.size()) return;
                keys_[count++] = key;
                initials_by_length_[key.size()] |= initial_bit(key);
                pairs_ |= key.find(' ') != std::string_view::npos;
            }
        }
        // A match may use any alias and any of its spellings.
        if (i < required_.size() && !group.empty()) required_[i] = common;
    }
    std::sort(keys_.begin(), keys_.begin() + count);
    count_ = count; // Publish only a complete plan. Any earlier return disables it.
}

std::vector<std::string> FieldKeyPlan::matching_terms(FieldMatchInput& field) const {
    std::uint64_t hits = 0;
    const auto end = keys_.begin() + count_;
    auto normalized = for_each_lexical_key(field.text, pairs_, [&](std::string_view key) {
        if (key.empty() || key.size() >= initials_by_length_.size()) return;
        const auto initials = initials_by_length_[key.size()];
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
        experiment::vocabulary.length_matches += initials != 0;
        experiment::vocabulary.exact_probes += (initials & initial_bit(key)) != 0;
#endif
        if (!(initials & initial_bit(key))) return;
        const auto it = std::lower_bound(keys_.begin(), end, key);
        if (it != end && *it == key) hits |= std::uint64_t{1} << (it - keys_.begin());
    });
    // Phrase confirmation and identifier scoring need exactly this spelling.
    // Scope it to the row, with the same size bound as the ASCII probe.
    if (!field.normalized_ready && (pairs_ || field.name == "identifier_references") &&
        field.text.size() <= kMaxSectionIndexedTextBytes) {
        field.normalized_text = std::move(normalized);
        field.normalized_ready = true;
    }
    std::vector<std::string> result;
    result.reserve(std::popcount(hits));
    for (; hits; hits &= hits - 1) result.emplace_back(keys_[std::countr_zero(hits)]);
    return result;
}

bool can_prefix_complete_lookup_term(std::string_view term) {
    if (has_non_ascii(term)) return unicode_prefix_term(term);
    constexpr std::size_t kMinPrefixBytes = 4;
    return term.size() >= kMinPrefixBytes &&
           std::all_of(term.begin(), term.end(), [](char raw) {
               return is_ascii_alnum(static_cast<unsigned char>(raw));
           });
}


// Every lexical key preserves a contiguous sequence of the field's ASCII
// letters/digits: normalization removes separators, but never intervening letters.
// A possible hit still needs the ordinary word, phrase or prefix matcher.
static bool could_contain_lexical_term(FieldMatchInput& field, std::string_view compact) {
    const auto text = field.text;
    // The ASCII byte probe cannot prove absence after Unicode case folding or
    // canonical composition. The authoritative vocabulary handles these fields.
    if (has_non_ascii(compact)) return true;
    if (compact.empty()) return true;
    // Reuse one folded field across query groups. Limit both scratch space
    // and the cost of substring search on repetitive input. Longer keys or
    // larger fields use the bounded streaming probes below.
    if (text.size() <= kMaxSectionIndexedTextBytes && compact.size() <= 32) {
        auto& probe = field.ascii_probe;
        if (probe.empty()) {
            probe.resize(text.size());
            unsigned char combined = 0;
            std::size_t length = 0;
            for (const unsigned char c : text) {
                combined |= c;
                probe[length] = static_cast<char>(ascii_lower(c));
                length += is_ascii_alnum(c);
            }
            if (combined >= 128) {
                probe.clear();
                return true;
            }
            probe.resize(length);
        }
        return probe.find(compact) != std::string::npos;
    }
    if (compact.size() > 128) {
        // Long phrase queries keep the original bounded-memory conservative probe.
        std::size_t matched = 0;
        for (const unsigned char raw : text) {
            if (raw >= 128) return true;
            if (static_cast<char>(ascii_lower(raw)) != compact[matched]) continue;
            if (++matched == compact.size()) return true;
        }
        return false;
    }
    std::array<std::size_t, 128> prefix;
    prefix[0] = 0;
    for (std::size_t i = 1, matched = 0; i < compact.size(); ++i) {
        while (matched && compact[i] != compact[matched]) matched = prefix[matched - 1];
        if (compact[i] == compact[matched]) ++matched;
        prefix[i] = matched;
    }
    std::size_t matched = 0;
    for (const unsigned char raw : text) {
        if (raw >= 128) return true;
        if (!is_ascii_alnum(raw)) continue;
        const auto lowered = static_cast<char>(ascii_lower(raw));
        while (matched && lowered != compact[matched]) matched = prefix[matched - 1];
        if (lowered == compact[matched]) ++matched;
        if (matched == compact.size()) return true;
    }
    return false;
}

LexicalMatchKind field_match_kind(FieldMatchInput& field, const PreparedMatchTerm& term) {
    return field_match_kind(field, term, nullptr);
}

LexicalMatchKind field_match_kind(FieldMatchInput& field, const PreparedMatchTerm& term,
                                  [[maybe_unused]] const FieldKeyPlan* plan) {
    if (field.text.empty() || term.raw.empty()) return LexicalMatchKind::none;
    // Once the field has all keys needed by this query, later groups and
    // aliases use binary lookup. The probes only avoid building a vocabulary.
    if (!field.lexical_ready && !could_contain_lexical_term(field, term.compact)) return LexicalMatchKind::none;
    if (!field.lexical_ready && !has_non_ascii(term.normalized) &&
        term.normalized == term.compact && index_term_has_signal(term.normalized)) {
        // ASCII case folding cannot change byte positions. Confirm a complete
        // word in any case before constructing the full field vocabulary.
        const auto first = term.normalized.front();
        const auto upper = is_ascii_lower(static_cast<unsigned char>(first))
            ? static_cast<char>(first - 'a' + 'A') : first;
        const auto next = [&](std::size_t from) {
            const auto lower = field.text.find(first, from);
            return first == upper ? lower : std::min(lower, field.text.find(upper, from));
        };
        for (auto start = next(0); start != std::string_view::npos; start = next(start + 1)) {
            const auto end = start + term.normalized.size();
            if (end > field.text.size() ||
                !contains_ascii_case_insensitive(field.text.substr(start, term.normalized.size()), term.normalized)) continue;
            const bool left = start == 0 || (static_cast<unsigned char>(field.text[start - 1]) < 128 &&
                !is_ascii_alnum(static_cast<unsigned char>(field.text[start - 1]))) ||
                identifier_word_boundary(field.text, start);
            const bool right = end == field.text.size() || (static_cast<unsigned char>(field.text[end]) < 128 &&
                !is_ascii_alnum(static_cast<unsigned char>(field.text[end]))) ||
                identifier_word_boundary(field.text, end);
            if (left && right) return LexicalMatchKind::exact;
        }
    }
    if (field.name == "path" && field.text.size() == term.raw.size() &&
        contains_ascii_case_insensitive(field.text, term.raw)) return LexicalMatchKind::exact;
    if (!field.lexical_ready) {
#ifdef SHIN_EXPERIMENT_LEXICAL_REUSE
        field.lexical_terms = experiment::lexical_terms(field.text);
#else
        field.lexical_terms = plan ? plan->matching_terms(field) : lexical_match_terms(field.text);
#endif
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
        if (plan) ++experiment::vocabulary.projected_fields;
        else ++experiment::vocabulary.full_fields;
        experiment::vocabulary.retained_keys += field.lexical_terms.size();
#endif
        field.lexical_ready = true;
    }
    const auto& lexical_terms = field.lexical_terms;
    for (const std::string* key : {&term.raw, &term.normalized, &term.compact}) {
        const auto found = std::lower_bound(lexical_terms.begin(), lexical_terms.end(), *key);
        if (found != lexical_terms.end() && *found == *key) return LexicalMatchKind::exact;
    }
    if (!term.phrase_keys.empty()) {
        if (!field.normalized_ready) {
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::vocabulary.phrase_normalizations;
#endif
            field.normalized_text = normalize_match_text(field.text);
            field.normalized_ready = true;
        }
        for (auto offset = field.normalized_text.find(term.normalized); offset != std::string::npos;
             offset = field.normalized_text.find(term.normalized, offset + 1)) {
            const auto end = offset + term.normalized.size();
            if ((offset == 0 || field.normalized_text[offset - 1] == ' ') &&
                (end == field.normalized_text.size() || field.normalized_text[end] == ' ')) return LexicalMatchKind::exact;
        }
    }
    if (term.allow_prefix && can_prefix_complete_lookup_term(term.compact)) {
        auto found = std::lower_bound(lexical_terms.begin(), lexical_terms.end(), term.compact);
        while (found != lexical_terms.end() && starts_with(*found, term.compact)) {
            if (can_prefix_complete_lookup_term(*found)) return LexicalMatchKind::prefix;
            ++found;
        }
    }
    return LexicalMatchKind::none;
}

bool field_contains_term(FieldMatchInput& field, const PreparedMatchTerm& term) {
    return field_match_kind(field, term) != LexicalMatchKind::none;
}

} // namespace shin::context
