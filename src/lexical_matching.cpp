#include "context_internal.h"
#include "request_scoring.h"
#include "unicode_text.h"
#include <bit>
#include <memory_resource>
#ifdef SHIN_EXPERIMENT_LEXICAL_REUSE
#include "lexical_reuse_experiment.h"
#endif

namespace shin::context {

namespace {
// Keep the same field order for scoring and indexing. A request can reject
// a field before constructing its per-field vocabulary and scratch strings.
struct MatchFields {
    const FieldKeyPlan* plan;
    std::vector<FieldMatchInput> values;

    MatchFields(const FieldKeyPlan* plan, std::size_t capacity) : plan(plan) {
        values.reserve(capacity);
    }

    void add(std::string_view name, std::string_view text, int score, bool primary) {
        if (!plan) {
            values.emplace_back(name, text, score, primary);
            return;
        }
        const auto mask = FieldKeyPlan::possible_bytes(text);
        if (!plan->may_match_any(mask)) {
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::vocabulary.pruned_fields;
            ++experiment::vocabulary.input_fields;
#endif
            return;
        }
        values.emplace_back(name, text, score, primary);
        values.back().byte_mask = mask;
    }
};
} // namespace

std::vector<FieldMatchInput> section_match_fields(const SectionRow& row, const FieldKeyPlan* plan) {
    MatchFields fields(plan, 7 + row.topics.size());
    fields.add("document_id", row.document_id, 38, true);
    fields.add("heading", row.heading, 34, true);
    fields.add(row.indexed_text.empty() ? "preview" : "indexed_text",
               row.indexed_text.empty() ? row.preview : row.indexed_text, 16, true);
    fields.add("path", row.path, 14, true);
    fields.add("status", row.status, 10, true);
    fields.add("authority_level", row.authority_level, 8, true);
    fields.add("row_type", row.row_type, 6, true);
    for (const auto& topic : row.topics) fields.add("topics", topic, 4, false);
    return std::move(fields.values);
}

std::vector<FieldMatchInput> fact_match_fields(const FactRow& row, const FieldKeyPlan* plan) {
    MatchFields fields(plan, 8 + row.identifier_terms.size() + row.topics.size());
    fields.add("title", row.title, 36, true);
    fields.add("summary", row.summary, 20, true);
    fields.add("id", row.id, 22, true);
    fields.add("record_type", row.record_type, 20, true);
    fields.add("path", row.path, 12, true);
    fields.add("status", row.status, 10, true);
    fields.add("area", row.area, 10, true);
    fields.add("authority_level", row.authority_level, 8, true);
    // Each reference is an independent lexical field, never a concatenated phrase.
    // Full identifier confirmation is owned by the separate Brief identity probe.
    for (const auto& identifier : row.identifier_terms) {
        fields.add("identifier_references", identifier, 32, true);
    }
    for (const auto& topic : row.topics) fields.add("topics", topic, 3, false);
    return std::move(fields.values);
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
    if (text.size() <= kWholeLexicalFieldBytes) prepared_text = prepare_match_term(text);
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
    if (text.size() <= kWholeLexicalFieldBytes) {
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

constexpr std::size_t kMaxProbeKeyBytes = 32;
constexpr std::size_t kMaxLinearKeyBytes = 128;

// A miss on the shortest spelling rules out every spelling containing it.
// Longer keys using the conservative subsequence test cannot share a miss.
static unsigned char shared_probe_slot(const PreparedTermGroup& group) {
    if (group.size() < 2 || group.size() > 255) return 0;
    const auto shortest = std::min_element(group.begin(), group.end(), [](const auto& a, const auto& b) {
        return a.compact.size() < b.compact.size();
    });
    if (shortest->compact.empty()) return 0;
    for (const auto& term : group) {
        if (term.compact.size() > kMaxLinearKeyBytes || has_non_ascii(term.compact) ||
            term.compact.find(shortest->compact) == std::string::npos) return 0;
    }
    return static_cast<unsigned char>(1 + (shortest - group.begin()));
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
                const auto mask = ascii_byte_mask(key, 0);
                common &= mask;
                // Every nonempty ASCII key sets at least one bit. This
                // describes only query spellings, never the field being read.
                if (!key.empty() && !mask) ascii_only_ = false;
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
        if (i < required_.size() && !group.empty()) {
            required_[i] = common;
            shared_probe_[i] = shared_probe_slot(group);
        }
    }
    std::sort(keys_.begin(), keys_.begin() + count);
    group_count_ = groups.size();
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
    return expand_mask(hits);
}

std::optional<std::uint64_t> FieldKeyPlan::term_mask(const std::vector<std::string>& terms) const {
    std::uint64_t hits = 0;
    for (const auto& term : terms) {
        const auto it = std::lower_bound(keys_.begin(), keys_.begin() + count_, term);
        if (it == keys_.begin() + count_ || *it != term) return std::nullopt;
        hits |= std::uint64_t{1} << (it - keys_.begin());
    }
    return hits;
}

std::vector<std::string> FieldKeyPlan::expand_mask(std::uint64_t hits) const {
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


// Both callers have a nonempty, bounded key. Prefer a byte different
// from the first so a run of that letter cannot pass both comparisons.
static std::size_t second_probe_offset(std::string_view key) noexcept {
    const auto last = key.size() - 1;
    auto offset = last;
    while (offset && key[offset] == key.front()) --offset;
    return offset ? offset : last;
}

// Check 16 possible starts together so the compiler can vectorize misses.
// Matching sample bytes only admit a block to exact substring search.
static bool contains_compact_spelling(std::string_view probe, std::string_view key) {
    if (key.empty()) return true;
    if (key.size() > probe.size()) return false;
    constexpr std::size_t width = 16;
    auto offset = second_probe_offset(key);
    const auto middle = key.size() / 2;
    const auto positions = probe.size() - key.size() + 1;
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
    experiment::vocabulary.compact_positions += positions;
#endif
    std::size_t start = 0;
    while (positions - start >= width) {
        unsigned char possible = 0;
        for (std::size_t i = 0; i < width; ++i) {
            const auto mismatch = (probe[start + i] ^ key.front()) |
                                  (probe[start + i + middle] ^ key[middle]) |
                                  (probe[start + i + offset] ^ key[offset]);
            possible |= mismatch == 0;
        }
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
        if (!possible) experiment::vocabulary.compact_skipped += width;
#endif
        if (possible) {
            // Include the entire key at the last start, even if it crosses
            // the block boundary. A false hit on periodic text is a reason
            // to try another byte in the next block.
            const auto block = probe.substr(start, width + key.size() - 1);
            if (block.find(key) != std::string_view::npos) return true;
            offset = offset > 1 ? offset - 1 : key.size() - 1;
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::vocabulary.compact_false_blocks;
#endif
        }
        start += width;
    }
    for (; start < positions; ++start) {
        if (probe[start] == key.front() && probe[start + offset] == key[offset] &&
            probe.substr(start, key.size()) == key) return true;
    }
    return false;
}

// Every lexical key preserves a contiguous sequence of the field's ASCII
// letters/digits: normalization removes separators, but never intervening letters.
// A possible hit still needs the ordinary word, phrase or prefix matcher.
static bool could_contain_lexical_term(FieldMatchInput& field, std::string_view compact, bool ascii) {
    const auto text = field.text;
    // The ASCII byte probe cannot prove absence after Unicode case folding or
    // canonical composition. The authoritative vocabulary handles these fields.
    if (!ascii && has_non_ascii(compact)) return true;
    if (compact.empty()) return true;
    // Reuse one folded field across aliases and query groups. Keep the
    // existing search window and streaming limits on repetitive input.
    if (text.size() <= kMaxSectionIndexedTextBytes && compact.size() <= kMaxLinearKeyBytes) {
        auto& probe = field.ascii_probe;
        if (probe.empty()) {
            probe.resize(text.size());
            unsigned char combined = 0;
            std::uint32_t mask = 0;
            std::size_t length = 0;
            for (const unsigned char c : text) {
                combined |= c;
                mask |= std::uint32_t{1} << (c & 31);
                probe[length] = static_cast<char>(ascii_lower(c));
                length += is_ascii_alnum(c);
            }
            if (combined >= 128) {
                probe.clear();
                return true;
            }
            probe.resize(length);
            // Long fields skipped the initial mask. Reuse this complete
            // ASCII pass to reject impossible groups on subsequent visits.
            field.byte_mask = mask;
        }
        if (compact.size() <= kMaxProbeKeyBytes) return contains_compact_spelling(probe, compact);
        // Reject an absent suffix before building the prefix table. The
        // suffix cannot start earlier than its offset within a full match.
        // A hit still needs the linear matcher over the entire spelling.
        const auto suffix = compact.size() - kMaxProbeKeyBytes;
        if (probe.size() < compact.size() ||
            !contains_compact_spelling(std::string_view(probe).substr(suffix), compact.substr(suffix))) return false;
    }
    if (compact.size() > kMaxLinearKeyBytes) {
        // Long phrase queries keep the original bounded-memory conservative probe.
        std::size_t matched = 0;
        for (const unsigned char raw : text) {
            if (raw >= 128) return true;
            if (static_cast<char>(ascii_lower(raw)) != compact[matched]) continue;
            if (++matched == compact.size()) return true;
        }
        return false;
    }
    std::array<std::size_t, kMaxLinearKeyBytes> prefix;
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

static LexicalMatchKind match_term(FieldMatchInput& field, const PreparedMatchTerm& term,
                                   const FieldKeyPlan* plan, bool already_probed) {
    if (field.text.empty() || term.raw.empty()) return LexicalMatchKind::none;
    // Once the field has all keys needed by this query, later groups and
    // aliases use binary lookup. The probes only avoid building a vocabulary.
    const bool ascii = plan && plan->ascii_only();
    if (!already_probed && !field.lexical_ready &&
        !could_contain_lexical_term(field, term.compact, ascii)) return LexicalMatchKind::none;
    if (!field.lexical_ready && (ascii || !has_non_ascii(term.normalized)) &&
        term.normalized == term.compact && index_term_has_signal(term.normalized)) {
        // Search both cases in one pass. Looking for the absent case again
        // at each hit can repeatedly scan the entire remaining suffix.
        const auto first = term.normalized.front();
        const auto upper = is_ascii_lower(static_cast<unsigned char>(first))
            ? static_cast<char>(first - 'a' + 'A') : first;
        const auto size = term.normalized.size();
        const auto offset = second_probe_offset(term.normalized);
        const auto expected = ascii_lower(static_cast<unsigned char>(term.normalized[offset]));
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
        if (size <= field.text.size()) experiment::vocabulary.word_positions += field.text.size() - size + 1;
#endif
        for (std::size_t start = 0; start + size <= field.text.size(); ++start) {
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::vocabulary.word_visited;
#endif
            if (field.text[start] != first && field.text[start] != upper) continue;
            const auto end = start + size;
            if (ascii_lower(static_cast<unsigned char>(field.text[start + offset])) != expected) continue;
            const bool left = start == 0 || (static_cast<unsigned char>(field.text[start - 1]) < 128 &&
                !is_ascii_alnum(static_cast<unsigned char>(field.text[start - 1]))) ||
                identifier_word_boundary(field.text, start);
            if (!left) continue;
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::vocabulary.word_comparisons;
#endif
            if (!contains_ascii_case_insensitive(field.text.substr(start, size), term.normalized)) continue;
            const bool right = end == field.text.size() || (static_cast<unsigned char>(field.text[end]) < 128 &&
                !is_ascii_alnum(static_cast<unsigned char>(field.text[end]))) ||
                identifier_word_boundary(field.text, end);
            if (right) return LexicalMatchKind::exact;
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

LexicalMatchKind field_match_kind(FieldMatchInput& field, const PreparedMatchTerm& term) {
    return match_term(field, term, nullptr, false);
}

int score_field_group(FieldMatchInput& field, const PreparedTermGroups& groups,
                      std::size_t index, const FieldKeyPlan* plan) {
    const auto& group = groups[index];
    // A shared miss is conclusive only before vocabulary lookup. A hit
    // skips just the substring probe, never the lexical confirmation.
    const auto* shared = plan && !field.lexical_ready && field.text.size() <= kMaxSectionIndexedTextBytes
        ? plan->shared_probe(group, index) : nullptr;
    if (shared && !could_contain_lexical_term(field, shared->compact, true)) {
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
        ++experiment::vocabulary.shared_probe_misses;
        experiment::vocabulary.skipped_terms += group.size() - 1;
#endif
        return 0;
    }
    bool prefix = false;
    int best_exact_score = 0;
    for (const auto& term : group) {
        const auto kind = match_term(field, term, plan, &term == shared);
        if (kind == LexicalMatchKind::exact) {
            if (field.name != "identifier_references") return field.score;
            if (!field.normalized_ready) {
                field.normalized_text = normalize_match_text(field.text);
                field.normalized_ready = true;
            }
            const bool complete_reference = field.normalized_text == term.normalized ||
                (field.text.size() == term.raw.size() &&
                 contains_ascii_case_insensitive(field.text, term.raw));
            const bool compound_reference = field.normalized_text.find(' ') != std::string::npos;
            if (complete_reference && (groups.size() == 1 || compound_reference)) return field.score;
            // Bare words in a multi-group query are body evidence, even when a local
            // identifier has the same spelling. Keep targeted compound lookups distinct.
            best_exact_score = std::max(best_exact_score, 16);
        }
        prefix = prefix || kind == LexicalMatchKind::prefix;
    }
    return best_exact_score > 0 ? best_exact_score : (prefix ? 1 : 0);
}

bool field_contains_term(FieldMatchInput& field, const PreparedMatchTerm& term) {
    return field_match_kind(field, term) != LexicalMatchKind::none;
}

} // namespace shin::context
