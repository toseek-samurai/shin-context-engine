#include "compact_terms.h"
#include "build_storage.h"
#include "generated_postings.h"
#include "context_internal.h"
#include <span>
#include <climits>
#include <type_traits>

namespace shin::context {
namespace {
constexpr std::string_view magic = "SHINLEX2";
constexpr std::uint64_t header_bytes = 32;
constexpr std::uint64_t maximum_record_bytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::uint32_t block_size = 16;
constexpr std::size_t maximum_header = 2 + 128 + 5; // prefix, suffix length, suffix, payload length
constexpr std::uint64_t blocks(std::uint64_t count) {
    return (count + block_size - 1) / block_size;
}
constexpr std::uint64_t table_end(std::uint64_t count) {
    return header_bytes + 8 * (blocks(count) + 1);
}
constexpr std::array members{&TermPosting::sections, &TermPosting::facts,
    &TermPosting::decisions, &TermPosting::contracts, &TermPosting::runbooks};
[[noreturn]] void corrupt() {
    throw_index_error("index-corrupt", "Compact lexical index is malformed or inconsistent.");
}
void fixed(std::string& out, std::uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8U * i)) & 255U));
}
std::uint64_t fixed_value(std::string_view bytes) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (8U * i);
    return value;
}
std::size_t decimal_bytes(std::uint32_t value) {
    std::size_t bytes = 1;
    while (value >= 10) { value /= 10; ++bytes; }
    return bytes;
}
constexpr std::size_t logical_record_overhead = std::string_view(
    "{\"term\":,\"sections\":[],\"facts\":[],\"decisions\":[],\"contracts\":[],\"runbooks\":[]}\n").size();
// Sorted unique IDs have at least the decimal size of [0, ..., count-1].
// Check before allocation, retaining the legacy 64 MiB logical row budget.
std::uint64_t minimum_list_bytes(std::uint32_t count) {
    if (!count) return 0;
    std::uint64_t bytes = count - 1;
    std::uint64_t first = 0, next = 10, digits = 1;
    while (first < count) {
        bytes += (std::min<std::uint64_t>(count, next) - first) * digits;
        first = next; next *= 10; ++digits;
    }
    return bytes;
}
void varint(std::string& out, std::uint32_t value) {
    while (value >= 128) { out.push_back(static_cast<char>((value & 127U) | 128U)); value >>= 7U; }
    out.push_back(static_cast<char>(value));
}
std::uint32_t take_varint(std::string_view& bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 5; ++i) {
        if (bytes.empty()) corrupt();
        const auto byte = static_cast<unsigned char>(bytes.front()); bytes.remove_prefix(1);
        if (i == 4 && byte > 7) corrupt(); // row/count IDs fit signed 32 bits
        value |= static_cast<std::uint32_t>(byte & 127U) << (7U * i);
        if (!(byte & 128U)) {
            if (i && byte == 0) corrupt(); // reject overlong encodings
            return value;
        }
    }
    corrupt();
}
std::size_t logical_key_bytes(std::string_view term) {
    // The lexical producer does not emit control characters.
    bool needs_escape_check = false;
    for (const unsigned char c : term) {
        if (c < 32 || c == 127) corrupt();
        needs_escape_check |= c >= 128 || c == '"' || c == '\\';
    }
    auto size = term.size() + 2; // The two JSON quotes suffice for plain ASCII.
    if (needs_escape_check) {
        // Diagnostic JSON escaping substitutes malformed input. Validate
        // the original reassembled key with strict UTF-8 handling instead.
        try { size = Json(term).dump().size(); }
        catch (const Json::exception&) { corrupt(); }
    }
    return size;
}

// A restart is a complete key. Other entries must use the longest common
// byte prefix, even when it ends in the middle of a UTF-8 character.
struct Record {
    std::uint64_t payload;
    std::uint32_t bytes;
    std::uint64_t end() const { return payload + bytes; }
};
Record take_header(std::string_view view, std::uint64_t start, std::uint64_t limit,
                   std::uint32_t id, std::string& key) {
    if (view.size() < 2) corrupt();
    const auto initial = view.size();
    const auto shared = static_cast<unsigned char>(view[0]);
    const auto suffix = static_cast<unsigned char>(view[1]);
    view.remove_prefix(2);
    if (!suffix || shared + suffix > 128 || shared > key.size() || suffix > view.size()) corrupt();
    if (id % block_size == 0) {
        if (shared || (!key.empty() && view.substr(0, suffix) <= key)) corrupt();
    } else if (shared < key.size() &&
               static_cast<unsigned char>(view.front()) <= static_cast<unsigned char>(key[shared])) {
        corrupt();
    }
    key.resize(shared);
    key.append(view.substr(0, suffix));
    view.remove_prefix(suffix);
    const auto length = take_varint(view);
    const auto header = initial - view.size();
    if (!length || length > maximum_record_bytes - header || start > limit ||
        header > limit - start || length > limit - start - header) corrupt();
    const Record record{start + header, length};
    if ((id + 1) % block_size == 0 && record.end() != limit) corrupt();
    return record;
}

void decode_posting(std::string_view view, const std::string& key, const TermRowCounts& counts, TermPosting* result) {
    auto logical_bytes = logical_key_bytes(key) + logical_record_overhead;
    if (view.empty()) corrupt();
    const auto mask = static_cast<unsigned char>(view.front());
    view.remove_prefix(1);
    if (mask >> members.size()) corrupt();
    for (std::size_t kind = 0; kind < members.size(); ++kind) {
        if (!(mask & (1U << kind))) continue;
        const auto count = take_varint(view);
        if (!count) corrupt();
        if (count > counts[kind] || count > view.size() ||
            minimum_list_bytes(count) > maximum_record_bytes - logical_bytes) corrupt();
        if (count) logical_bytes += count - 1;
        auto* rows = result ? &(result->*members[kind]) : nullptr;
        if (rows) rows->reserve(count);
        std::int64_t previous = -1;
        for (std::uint32_t row = 0; row < count; ++row) {
            const auto delta = take_varint(view);
            if (!delta || previous + delta >= counts[kind]) corrupt();
            previous += delta;
            logical_bytes += decimal_bytes(static_cast<std::uint32_t>(previous));
            if (logical_bytes > maximum_record_bytes) corrupt();
            if (rows) rows->push_back(static_cast<int>(previous));
        }
    }
    if (!view.empty()) corrupt();
}
} // namespace

std::uint32_t compact_term_count(const Json& manifest) {
    if (!manifest.contains("row_counts") || !manifest.at("row_counts").is_object() ||
        !manifest.at("row_counts").contains("terms")) corrupt();
    const auto& value = manifest.at("row_counts").at("terms");
    if (!value.is_number_integer()) corrupt();
    const auto count = value.get<std::int64_t>();
    if (count < 0 || count > std::numeric_limits<int>::max()) corrupt();
    return static_cast<std::uint32_t>(count);
}

TermRowCounts term_row_counts(const Json& manifest) {
    TermRowCounts counts{};
    constexpr std::array names{"sections", "facts", "decisions", "contracts", "runbooks"};
    if (!manifest.contains("row_counts") || !manifest.at("row_counts").is_object()) corrupt();
    for (std::size_t i = 0; i < counts.size(); ++i) {
        const auto& rows = manifest.at("row_counts");
        if (!rows.contains(names[i]) || !rows.at(names[i]).is_number_integer()) corrupt();
        const auto value = rows.at(names[i]).get<std::int64_t>();
        if (value < 0 || value > std::numeric_limits<int>::max()) corrupt();
        counts[i] = static_cast<std::uint32_t>(value);
    }
    return counts;
}

static std::span<const int> posting_group(const TermPosting& posting, std::size_t kind, std::size_t&) {
    return posting.*members[kind];
}

static std::span<const GeneratedPostingRow> posting_group(std::span<const GeneratedPostingRow> posting,
                                                          std::size_t kind, std::size_t& next) {
    const auto remaining = posting.subspan(next);
    const auto end = std::find_if_not(remaining.begin(), remaining.end(), [kind](const auto& row) {
        return row.kind == static_cast<PostingKind>(kind);
    });
    const auto count = static_cast<std::size_t>(end - remaining.begin());
    next += count;
    return remaining.first(count);
}

static int posting_index(int row) { return row; }
static int posting_index(const GeneratedPostingRow& row) { return row.index; }

namespace {
void store(std::string& out, std::size_t offset, std::uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        out[offset + i] = static_cast<char>((value >> (8U * i)) & 255U);
}

// A retained range always borrows from the same pinned input. Restart offsets
// belong to the new dictionary even when every record in a block is identical.
class TermWriter {
public:
    TermWriter(std::string& out, const TermRowCounts& counts, std::size_t capacity)
        : out_(out), capacity_(capacity) {
        out.append(magic);
        fixed(out, 0, 4);
        for (auto count : counts) {
            if (count > INT_MAX) corrupt();
            fixed(out, count, 4);
        }
        out.resize(table_end(capacity));
    }

    template<class Emit>
    void append(std::string_view key, Emit emit) {
        flush();
        if (count_ >= INT_MAX || count_ >= capacity_ || key.empty() || key.size() > 128 || key <= previous_) corrupt();
        const bool restart = count_ % block_size == 0;
        const auto shared = restart ? 0 : shared_prefix(key);
        if (restart) store(out_, header_bytes + 8 * (count_ / block_size), out_.size(), 8);
        ++count_;
        previous_ = key;
        const auto start = out_.size();
        out_.push_back(static_cast<char>(shared));
        out_.push_back(static_cast<char>(key.size() - shared));
        out_.append(key.substr(shared));
        const auto length_at = out_.size();
        out_.push_back(0);
        emit(out_);
        const auto length = out_.size() - length_at - 1;
        if (length > maximum_record_bytes) corrupt();
        if (length < 128) {
            out_[length_at] = static_cast<char>(length);
        } else {
            std::string encoded;
            varint(encoded, static_cast<std::uint32_t>(length));
            out_.replace(length_at, 1, encoded);
        }
        if (out_.size() - start > maximum_record_bytes) corrupt();
    }

    // Both the key and the entire posting have already been checked. Inside
    // a contiguous run the old predecessor is also the new one. At a join
    // or a shifted restart, confirm the exact canonical prefix before copying.
    void retain(std::string_view key, std::uint32_t id, std::string_view record,
                std::string_view payload, MergedTerms& result) {
        ++result.copied;
        const bool restart = count_ % block_size == 0;
        if (pending_.empty() || pending_.data() + pending_.size() != record.data()) {
            flush();
            if (key <= previous_) corrupt();
        }
        if (pending_.empty() || restart != (id % block_size == 0)) {
            const auto shared = restart ? 0 : shared_prefix(key);
            if (shared != static_cast<unsigned char>(record.front())) {
                append(key, [&](std::string& bytes) { bytes.append(payload); });
                return;
            }
        }
        if (count_ >= INT_MAX || count_ >= capacity_) corrupt();
        if (restart) store(out_, header_bytes + 8 * (count_ / block_size), out_.size() + pending_.size(), 8);
        pending_ = {pending_.empty() ? record.data() : pending_.data(), pending_.size() + record.size()};
        previous_ = key;
        ++count_;
        ++result.retained_records;
        result.retained_bytes += record.size();
    }

    std::size_t finish() {
        flush();
        store(out_, 8, count_, 4);
        store(out_, header_bytes + 8 * blocks(count_), out_.size(), 8);
        const auto unused = table_end(capacity_) - table_end(count_);
        if (unused) {
            out_.erase(table_end(count_), unused);
            for (std::size_t at = header_bytes; at < table_end(count_); at += 8)
                store(out_, at, fixed_value(std::string_view(out_).substr(at, 8)) - unused, 8);
        }
        return count_;
    }
private:
    std::size_t shared_prefix(std::string_view key) const {
        std::size_t shared = 0;
        while (shared < previous_.size() && shared < key.size() && previous_[shared] == key[shared]) ++shared;
        return shared;
    }

    void flush() {
        if (pending_.empty()) return;
        out_.append(pending_);
        pending_ = {};
    }
    std::string_view pending_;
    std::string& out_;
    std::size_t capacity_, count_ = 0;
    std::string previous_;
};

template<class Posting>
void encode_payload(std::string& out, std::string_view key, const Posting& posting, const TermRowCounts& counts) {
    const auto mask_at = out.size();
    out.push_back(0);
    auto logical_bytes = logical_key_bytes(key) + logical_record_overhead;
    std::size_t next_row = 0;
    for (std::size_t kind = 0; kind < members.size(); ++kind) {
        const auto rows = posting_group(posting, kind, next_row);
        if (rows.empty()) continue;
        if (rows.size() > counts[kind]) corrupt();
        out[mask_at] |= static_cast<char>(1U << kind);
        varint(out, static_cast<std::uint32_t>(rows.size()));
        logical_bytes += rows.size() - 1;
        int previous = -1;
        for (const auto& item : rows) {
            const int row = posting_index(item);
            if (row <= previous || row < 0 || static_cast<std::uint32_t>(row) >= counts[kind]) corrupt();
            varint(out, static_cast<std::uint32_t>(static_cast<std::int64_t>(row) - previous));
            previous = row;
            logical_bytes += decimal_bytes(static_cast<std::uint32_t>(row));
            if (logical_bytes > maximum_record_bytes) corrupt();
        }
    }
    if constexpr (!std::is_same_v<Posting, TermPosting>) {
        if (next_row != posting.size()) corrupt();
    }
}

} // namespace

PostingRun::PostingRun(const GeneratedPostingMap& postings)
    : compact_(build_scratch_storage()), offsets_(build_scratch_storage()), ends_(build_scratch_storage()),
      keys_(build_scratch_storage()), rows_(build_scratch_storage()) {
    std::vector<const GeneratedPostingMap::value_type*> ordered;
    ordered.reserve(postings.size());
    std::size_t bytes = 0, count = 0;
    // Static worker ranges normally fit one store and a short interval.
    // Inspect every row before narrowing. Mixed stores, sparse remapped
    // IDs and out-of-range inputs retain the full representation.
    bool single = true;
    int high = 0;
    for (const auto& entry : postings) {
        ordered.push_back(&entry);
        bytes += entry.first.size();
        if (!count && !entry.second.empty()) {
            kind_ = entry.second.front().kind;
            base_ = entry.second.front().index;
        }
        if (single) {
            for (const auto& row : entry.second) {
                if (row.kind != kind_ || row.index < 0) { single = false; break; }
                base_ = std::min(base_, row.index);
                high = std::max(high, row.index);
            }
        }
        count += entry.second.size();
    }
    std::sort(ordered.begin(), ordered.end(), [](auto a, auto b) { return a->first < b->first; });
    keys_.reserve(bytes);
    if (single && count && high - base_ <= UINT16_MAX && bytes <= UINT32_MAX && count <= UINT32_MAX) {
        compact_.reserve(ordered.size());
        offsets_.reserve(count);
        for (const auto* entry : ordered) {
            keys_.append(entry->first);
            for (const auto& row : entry->second)
                offsets_.push_back(static_cast<std::uint16_t>(row.index - base_));
            compact_.push_back({static_cast<std::uint32_t>(keys_.size()),
                                static_cast<std::uint32_t>(offsets_.size())});
        }
        return;
    }
    ends_.reserve(ordered.size());
    rows_.reserve(count);
    for (const auto* entry : ordered) {
        keys_.append(entry->first);
        rows_.insert(rows_.end(), entry->second.begin(), entry->second.end());
        ends_.push_back({keys_.size(), rows_.size()});
    }
}

PostingRun::End PostingRun::end(std::size_t i) const {
    if (compact_.empty()) return ends_[i];
    return {compact_[i].key, compact_[i].row};
}

std::string_view PostingRun::key(std::size_t i) const {
    const auto begin = i ? end(i-1).key : 0;
    return std::string_view(keys_).substr(begin, end(i).key - begin);
}

std::span<const GeneratedPostingRow> PostingRun::rows(std::size_t i, std::vector<GeneratedPostingRow>& scratch) const {
    const auto begin = i ? end(i-1).row : 0;
    const auto length = end(i).row - begin;
    if (compact_.empty()) return std::span(rows_).subspan(begin, length);
    scratch.clear();
    scratch.reserve(length);
    for (auto offset : std::span(offsets_).subspan(begin, length))
        scratch.push_back({base_ + offset, kind_});
    return scratch;
}

namespace {
// Merge sorted runs by complete key, then by source range. The heap holds
// one borrowed key per run regardless of the size of the dictionary.
class PostingCursor {
public:
    explicit PostingCursor(const PostingBatches& batches, BuildPhaseTimings* timings) : runs_(batches) {
        heads_.reserve(batches.size());
        for (std::size_t i = 0; i < batches.size(); ++i) {
            capacity_ += batches[i].size();
            if (batches[i].size()) heads_.push_back({batches[i].key(0), i, 0});
        }
        std::make_heap(heads_.begin(), heads_.end(), later);
        if (timings) timings->peak_rss_bytes["term_merged"] = process_peak_rss_bytes();
    }

    std::size_t capacity() const { return capacity_; }
    bool empty() const { return heads_.empty(); }
    std::string_view key() const { return heads_.front().term; }

    // Valid until the next take. Only terms spanning multiple runs need
    // scratch space, shared across all such terms in this generation.
    std::span<const GeneratedPostingRow> take() {
        const auto term = key();
        const auto rows = advance();
        if (empty() || key() != term) return rows;
        joined_.assign(rows.begin(), rows.end());
        do {
            const auto extra = advance();
            joined_.insert(joined_.end(), extra.begin(), extra.end());
        } while (!empty() && key() == term);
        return joined_;
    }

    void emit(TermWriter& writer, const TermRowCounts& counts) {
        const auto term = key();
        const auto rows = take();
        writer.append(term, [&](std::string& bytes) { encode_payload(bytes, term, rows, counts); });
    }

private:
    struct Head { std::string_view term; std::size_t run, index; };
    static bool later(const Head& a, const Head& b) {
        const int order = a.term.compare(b.term);
        return order ? order > 0 : a.run > b.run;
    }
    std::span<const GeneratedPostingRow> advance() {
        std::pop_heap(heads_.begin(), heads_.end(), later);
        auto& head = heads_.back();
        const auto& run = runs_[head.run];
        const auto rows = run.rows(head.index, decoded_);
        if (++head.index == run.size()) heads_.pop_back();
        else {
            head.term = run.key(head.index);
            std::push_heap(heads_.begin(), heads_.end(), later);
        }
        return rows;
    }

    const PostingBatches& runs_;
    std::vector<Head> heads_;
    std::size_t capacity_ = 0;
    // Decoding the next run for the same key must preserve the joined prefix.
    std::vector<GeneratedPostingRow> decoded_, joined_;
};
} // namespace

std::string encode_compact_terms(const TermPostingMap& postings, const TermRowCounts& counts) {
    if (postings.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) corrupt();
    std::vector<TermPostingMap::const_iterator> ordered;
    ordered.reserve(postings.size());
    for (auto entry = postings.begin(); entry != postings.end(); ++entry) ordered.push_back(entry);
    std::sort(ordered.begin(), ordered.end(), [](auto a, auto b) { return a->first < b->first; });
    std::string out;
    TermWriter writer(out, counts, ordered.size());
    for (const auto entry : ordered)
        writer.append(entry->first, [&](std::string& bytes) { encode_payload(bytes, entry->first, entry->second, counts); });
    writer.finish();
    return out;
}

MergedTerms encode_generated_terms(PostingBatches&& batches, const TermRowCounts& counts,
                                   BuildPhaseTimings* timings) {
    MergedTerms result;
    // During a full build all runs are still live while this buffer grows.
    // Avoid copying the dictionary at each capacity boundary. Bound only
    // the reservation, never the encoded bytes or the validation pass.
    constexpr std::size_t max_hint = 64U * 1024 * 1024;
    std::size_t hint = 0;
    for (const auto& run : batches)
        hint += std::min(max_hint - hint, run.encoded_size_hint());
    result.bytes.reserve(hint);
    {
        PostingCursor cursor(batches, timings);
        TermWriter writer(result.bytes, counts, cursor.capacity());
        while (!cursor.empty()) cursor.emit(writer, counts);
        result.count = writer.finish();
    }
    batches.clear();
    return result;
}

// Old rows have already passed the compact codec's ordering and size checks.
// Only fact rows have a remapping. Reuse any other list only if the fresh
// generator independently emitted exactly those rows under the new bounds.
static bool same_non_fact_rows(const TermPosting& old, std::span<const GeneratedPostingRow> fresh,
                               const TermRowCounts& counts) {
    for (std::size_t kind = 0; kind < members.size(); ++kind) {
        if (kind == static_cast<std::size_t>(PostingKind::fact)) continue;
        const auto& prior = old.*members[kind];
        if (prior.empty()) continue;
        if (prior.size() > fresh.size() || static_cast<std::uint32_t>(prior.back()) >= counts[kind]) return false;
        for (std::size_t i = 0; i < prior.size(); ++i)
            if (fresh[i].kind != static_cast<PostingKind>(kind) || fresh[i].index != prior[i]) return false;
        fresh = fresh.subspan(prior.size());
    }
    return fresh.empty();
}

MergedTerms merge_generated_terms(std::string_view previous, const std::vector<int>& old_to_new,
                                  const PostingBatches& delta, const TermRowCounts& counts, BuildPhaseTimings* timings) {
    // The previous artifact was pinned and SHA-256 checked against the sealed
    // directory. Still validate its framing and every consumed row ID.
    if (previous.size() < header_bytes + 8 || !previous.starts_with(magic)) corrupt();
    const auto old_count = fixed_value(previous.substr(8, 4));
    if (old_count > INT_MAX || table_end(old_count) > previous.size()) corrupt();
    TermRowCounts old_counts{};
    for (std::size_t i = 0; i < counts.size(); ++i) {
        old_counts[i] = static_cast<std::uint32_t>(fixed_value(previous.substr(12 + i * 4, 4)));
        if (old_counts[i] > INT_MAX || counts[i] > INT_MAX) corrupt();
    }
    constexpr auto facts = static_cast<unsigned>(PostingKind::fact);
    constexpr char fact_mask = 1U << facts;
    if (old_counts[facts] != old_to_new.size()) corrupt();
    int last = -1;
    for (int row : old_to_new) {
        if (row < -1 || (row >= 0 && (row <= last || static_cast<std::uint32_t>(row) >= counts[facts]))) corrupt();
        if (row >= 0) last = row;
    }
    PostingCursor additions(delta, timings);
    MergedTerms result;
    auto& out = result.bytes;
    out.reserve(previous.size() + 1024 * 1024);
    TermWriter writer(out, counts, old_count + additions.capacity());
    const auto offset = [&](std::size_t block) {
        return fixed_value(previous.substr(header_bytes + block * 8, 8));
    };
    auto begin = offset(0), end = begin;
    if (begin != table_end(old_count)) corrupt();
    TermPosting old;
    std::vector<GeneratedPostingRow> merged;
    std::string key;
    for (std::uint32_t id = 0; id < old_count; ++id) {
        if (id % block_size == 0) {
            if (begin != end) corrupt();
            end = offset(id / block_size + 1);
            if (end <= begin || end > previous.size()) corrupt();
        }
        const auto start = begin;
        const auto record = take_header(previous.substr(begin, end - begin), begin, end, id, key);
        const auto payload = previous.substr(record.payload, record.bytes);
        begin = record.end();
        const auto raw = previous.substr(start, begin - start);
        while (!additions.empty() && additions.key() < key) additions.emit(writer, counts);
        std::span<const GeneratedPostingRow> extra;
        if (!additions.empty() && additions.key() == key) extra = additions.take();
        // A single fact has exactly one positive, canonical row delta.
        // Its bounded key and one signed row fit the logical record budget.
        // Validate even records that will be deleted by this edit.
        if (extra.empty() && payload.size() >= 2 && payload[0] == fact_mask && payload[1] == 1) {
            (void)logical_key_bytes(key);
            auto tail = payload.substr(2);
            const auto row = take_varint(tail);
            if (!row || row > old_counts[facts] || !tail.empty()) corrupt();
            const auto mapped = old_to_new[row - 1];
            if (mapped < 0) continue;
            if (mapped == static_cast<int>(row - 1)) {
                writer.retain(key, id, raw, payload, result);
                continue;
            }
            writer.append(key, [&](std::string& bytes) {
                bytes.append(payload.substr(0, 2));
                varint(bytes, static_cast<std::uint32_t>(mapped) + 1);
            });
            ++result.remapped;
            continue;
        }
        for (const auto member : members) (old.*member).clear();
        decode_posting(payload, key, old_counts, &old);
        bool facts_unchanged = true;
        std::size_t used = 0;
        for (int index : old.facts) {
            const auto row = old_to_new[index];
            if (row != index) facts_unchanged = false;
            if (row < 0) continue;
            if (row != index) ++result.remapped;
            old.facts[used++] = row;
        }
        old.facts.resize(used);
        if (facts_unchanged && (used || !extra.empty()) && same_non_fact_rows(old, extra, counts)) {
            writer.retain(key, id, raw, payload, result);
        } else if (used || !extra.empty()) {
            merged.clear();
            auto fact = old.facts.begin();
            for (const auto row : extra) {
                while (fact != old.facts.end() && (row.kind > PostingKind::fact ||
                       (row.kind == PostingKind::fact && *fact < row.index)))
                    merged.push_back({*fact++, PostingKind::fact});
                merged.push_back(row);
            }
            while (fact != old.facts.end()) merged.push_back({*fact++, PostingKind::fact});
            writer.append(key, [&](std::string& bytes) { encode_payload(bytes, key, merged, counts); });
        }
    }
    if (begin != end || end != previous.size()) corrupt();
    while (!additions.empty()) additions.emit(writer, counts);
    result.count = writer.finish();
    return result;
}

void CompactTerms::read_into(std::uint64_t offset, char* data, std::size_t bytes) {
    if (offset > bytes_ || bytes > bytes_ - offset) corrupt();
    input_.clear(); input_.seekg(static_cast<std::streamoff>(offset));
    input_.read(data, static_cast<std::streamsize>(bytes));
    if (input_.gcount() != static_cast<std::streamsize>(bytes)) corrupt();
}
std::string CompactTerms::read(std::uint64_t offset, std::size_t bytes) {
    std::string result(bytes, '\0');
    read_into(offset, result.data(), bytes);
    return result;
}
CompactTerms::CompactTerms(std::istream& input, const TermRowCounts& expected) : input_(input), counts_(expected) {
    input_.clear(); input_.seekg(0, std::ios::end);
    const auto end = input_.tellg();
    if (end < 0) corrupt();
    bytes_ = static_cast<std::uint64_t>(end);
    const auto header = read(0, header_bytes);
    if (std::string_view(header).substr(0, 8) != magic) corrupt();
    count_ = static_cast<std::uint32_t>(fixed_value(std::string_view(header).substr(8, 4)));
    if (count_ > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) corrupt();
    for (std::size_t i = 0; i < counts_.size(); ++i)
        if (fixed_value(std::string_view(header).substr(12 + i * 4, 4)) != counts_[i]) corrupt();
    data_start_ = table_end(count_);
    if (data_start_ > bytes_ || fixed_value(read(header_bytes, 8)) != data_start_ ||
        fixed_value(read(data_start_ - 8, 8)) != bytes_) corrupt();
}
std::pair<std::uint64_t, std::uint64_t> CompactTerms::block_range(std::uint32_t block) {
    if (block >= blocks(count_)) corrupt();
    char offsets[16];
    read_into(header_bytes + static_cast<std::uint64_t>(block) * 8, offsets, sizeof(offsets));
    const auto start = fixed_value(std::string_view(offsets, 8));
    const auto end = fixed_value(std::string_view(offsets + 8, 8));
    if (start < data_start_ || end <= start || end > bytes_) corrupt();
    return {start, end};
}

// A random lookup touches at most one restart group. Skip long postings by
// length rather than reading them to reconstruct the following key.
void CompactTerms::seek(std::uint32_t id) {
    if (id >= count_) corrupt();
    auto& cursor = cursor_;
    if (cursor.id == id) return;
    const bool sequential = cursor.id && *cursor.id + 1 == id && id % block_size != 0;
    cursor.id.reset(); // a failed read cannot leave a usable partial key
    std::uint32_t current = id;
    auto position = cursor.payload + cursor.length;
    if (!sequential) {
        const auto block = id / block_size;
        const auto [start, end] = block_range(block);
        cursor.key.clear();
        cursor.base = position = start;
        cursor.limit = end;
        cursor.available = 0;
        current = block * block_size;
    }
    for (; current <= id; ++current) {
        if (position >= cursor.limit) corrupt();
        const auto remaining = cursor.limit - position;
        if (position - cursor.base + std::min<std::uint64_t>(maximum_header, remaining) > cursor.available) {
            // Binary search probes restart keys only. Fetch adjacent entries
            // together on a sequential scan or when walking inside a group.
            const auto ahead = id % block_size == 0 ? maximum_header : cursor.buffer.size();
            cursor.base = position;
            cursor.available = static_cast<std::size_t>(std::min<std::uint64_t>(ahead, remaining));
            read_into(position, cursor.buffer.data(), cursor.available);
        }
        const auto header = std::string_view(cursor.buffer.data(), cursor.available).substr(position - cursor.base);
        const auto record = take_header(header, position, cursor.limit, current, cursor.key);
        if (current + 1 == count_ && record.end() != cursor.limit) corrupt();
        cursor.payload = record.payload;
        cursor.length = record.bytes;
        position = record.end();
    }
    (void)logical_key_bytes(cursor.key);
    cursor.id = id;
}
std::string CompactTerms::term(std::uint32_t id) {
    seek(id);
    return cursor_.key;
}
TermPosting CompactTerms::posting(std::uint32_t id) {
    seek(id);
    TermPosting result;
    const auto& c = cursor_;
    if (c.payload + c.length - c.base <= c.available) {
        const auto data = std::string_view(c.buffer.data(), c.available);
        decode_posting(data.substr(c.payload - c.base, c.length), c.key, counts_, &result);
    } else {
        decode_posting(read(c.payload, c.length), c.key, counts_, &result);
    }
    return result;
}
std::uint32_t CompactTerms::lower_bound(std::string_view key) {
    // Binary search only complete restart keys. One forward scan then gives
    // the first matching ordinal, including lower bounds between two blocks.
    std::uint32_t first = 0, end = static_cast<std::uint32_t>(blocks(count_));
    while (first < end) {
        const auto middle = first + (end - first) / 2;
        seek(middle * block_size);
        if (cursor_.key < key) first = middle + 1; else end = middle;
    }
    if (!first) return 0;
    const auto limit = std::min(count_, first * block_size);
    for (auto id = (first - 1) * block_size + 1; id < limit; ++id) {
        seek(id);
        if (cursor_.key >= key) return id;
    }
    return limit;
}
void CompactTerms::validate_all() {
    cursor_.id.reset();
    // Full validation walks two monotonic streams. Bound each read-ahead window
    // instead of seeking into the offset table and record for every term. Keep
    // these buffers local: later random reads and repeated validation read anew.
    constexpr std::size_t block_bytes = 64U * 1024U;
    struct Window { std::uint64_t start = 0; std::string bytes; } offsets, records;
    const auto window = [&](Window& cache, std::uint64_t offset, std::size_t length,
                            std::uint64_t limit) -> std::string_view {
        if (offset > limit || length > limit - offset) corrupt();
        if (offset < cache.start || offset - cache.start > cache.bytes.size() ||
            length > cache.bytes.size() - static_cast<std::size_t>(offset - cache.start)) {
            cache.bytes = read(offset, static_cast<std::size_t>(
                std::min<std::uint64_t>(block_bytes, limit - offset)));
            cache.start = offset;
        }
        return std::string_view(cache.bytes).substr(static_cast<std::size_t>(offset - cache.start), length);
    };
    std::string key;
    auto position = data_start_, end = position;
    for (std::uint32_t id = 0; id < count_; ++id) {
        if (id % block_size == 0) {
            if (position != end) corrupt();
            const auto at = header_bytes + (id / block_size + 1ULL) * 8;
            end = fixed_value(window(offsets, at, 8, data_start_));
            if (end <= position || end > bytes_) corrupt();
        }
        if (position >= end) corrupt();
        const auto header = window(records, position,
            static_cast<std::size_t>(std::min<std::uint64_t>(maximum_header, end - position)), bytes_);
        const auto record = take_header(header, position, end, id, key);
        if (record.bytes > block_bytes)
            decode_posting(read(record.payload, record.bytes), key, counts_, nullptr);
        else
            decode_posting(window(records, record.payload, record.bytes, bytes_), key, counts_, nullptr);
        position = record.end();
    }
    if (position != end || end != bytes_) corrupt();
}
} // namespace shin::context
