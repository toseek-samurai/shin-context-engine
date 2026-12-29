#include "compact_terms.h"
#include "generated_postings.h"
#include "context_internal.h"
#include "generated_io.h"
#include "generated_row_decoder.h"
#include "generated_snapshot.h"
#include "retrieval_session.h"
#include "agent_context_pack.h"
#include <future>
#include <iostream>
#include <random>
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace shin::context;
namespace {
void expect(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
bool same(const TermPosting& a, const TermPosting& b) {
    return a.sections == b.sections && a.facts == b.facts && a.decisions == b.decisions &&
        a.contracts == b.contracts && a.runbooks == b.runbooks;
}
void reject(const std::string& bytes, TermRowCounts counts) {
    try { std::istringstream input(bytes); CompactTerms terms(input, counts); terms.validate_all(); }
    catch (const CliError& error) { expect(error.code() == "index-corrupt", "wrong corruption code"); return; }
    throw std::runtime_error("malformed lexical bytes admitted");
}
class CountingBuffer : public std::stringbuf {
public:
    explicit CountingBuffer(const std::string& bytes) : std::stringbuf(bytes) {}
    std::size_t seeks = 0, reads = 0, largest_read = 0;
protected:
    pos_type seekpos(pos_type p, std::ios_base::openmode mode) override {
        ++seeks; return std::stringbuf::seekpos(p, mode);
    }
    pos_type seekoff(off_type p, std::ios_base::seekdir direction, std::ios_base::openmode mode) override {
        ++seeks; return std::stringbuf::seekoff(p, direction, mode);
    }
    std::streamsize xsgetn(char* target, std::streamsize count) override {
        ++reads; largest_read = std::max(largest_read, static_cast<std::size_t>(count));
        return std::stringbuf::xsgetn(target, count);
    }
};
void block_validation() {
    TermPostingMap map;
    for (int i = 0; i < 140000; ++i) map["bounded-term-" + std::to_string(i)].sections = {0, 2};
    const TermRowCounts counts{70000, 0, 0, 0, 0};
    const auto bytes = encode_compact_terms(map, counts);
    expect(bytes.size() < map.size() * 12, "shared prefixes or sparse lists stored redundantly");
    CountingBuffer buffer(bytes); std::istream input(&buffer); CompactTerms terms(input, counts);
    terms.validate_all();
    expect(buffer.seeks < 100 && buffer.reads < 100, "validation performs per-term I/O");
    expect(buffer.largest_read <= 64U * 1024U, "validation read-ahead is not bounded");
    const auto reads = buffer.reads;
    terms.validate_all();
    expect(buffer.reads > reads, "validation reused stale cross-call buffers");
    expect(same(terms.posting(terms.lower_bound("bounded-term-9999")), map.at("bounded-term-9999")),
           "random access after full validation differs");
    auto corrupt_tail = bytes; corrupt_tail.back() = 0; reject(corrupt_tail, counts);
    auto corrupt_offsets = bytes;
    // Force an invalid offset exactly beyond the first table window.
    for (int i = 0; i < 8; ++i) corrupt_offsets[32 + 8192 * 8 + i] = '\xff';
    reject(corrupt_offsets, counts);
    map.clear();
    auto& large = map["large"].sections;
    for (int i = 0; i < 70000; ++i) large.push_back(i);
    map["larger"].sections = {17};
    const auto big = encode_compact_terms(map, counts);
    std::istringstream big_input(big); CompactTerms large_terms(big_input, counts);
    large_terms.validate_all();
    CountingBuffer skipped(big);
    std::istream random(&skipped);
    CompactTerms reader(random, counts);
    expect(reader.lower_bound("larger") == 1 && same(reader.posting(1), map.at("larger")) &&
           skipped.largest_read < 4096, "lookup decoded a large preceding posting");
    expect(same(large_terms.posting(0), map.at("large")), "large posting fallback differs");
}
using PostingMaps = std::vector<GeneratedPostingMap>;
PostingBatches pack(const PostingMaps& maps) {
    PostingBatches runs;
    for (const auto& map : maps) runs.emplace_back(map);
    return runs;
}

void posting_run_boundaries() {
    using Kind = PostingKind;
    // Offset zero may itself be well above 16 bits. Cross the last narrow
    // offset and first wide offset, then merge a key from all three runs.
    constexpr int base = 90000;
    PostingMaps input(3);
    input[0]["alpha"] = {{base, Kind::section}, {base + 65535, Kind::section}};
    input[0]["beta"] = {{base + 3, Kind::section}};
    input[1]["alpha"] = {{base + 65536, Kind::section}, {base + 131072, Kind::section}};
    input[2]["alpha"] = {{base + 131073, Kind::section}, {1, Kind::fact}};
    input[2]["beta"] = {{2, Kind::fact}};
    TermPostingMap expected;
    expected["alpha"].sections = {base, base + 65535, base + 65536, base + 131072, base + 131073};
    expected["alpha"].facts = {1};
    expected["beta"].sections = {base + 3};
    expected["beta"].facts = {2};
    const TermRowCounts counts{base + 131074, 3, 0, 0, 0};
    const auto reference = encode_compact_terms(expected, counts);
    expect(encode_generated_terms(pack(input), counts).bytes == reference &&
           merge_generated_terms(encode_compact_terms({}, {}), {}, pack(input), counts).bytes == reference,
           "narrow, wide and mixed posting runs changed row identifiers");
    for (int invalid : {-1, base + 131074}) {
        GeneratedPostingMap malformed;
        malformed["bad"].push_back({invalid, Kind::section});
        bool rejected = false;
        try { (void)encode_generated_terms(pack({malformed}), counts); }
        catch (const CliError& error) { rejected = error.code() == "index-corrupt"; }
        expect(rejected, "posting compression hid an invalid row");
    }
}

void many_runs() {
    // Cross both the scratch threshold and the heap's small-buffer cutoff.
    // The same key in nonadjacent runs must keep its global row order.
    TermPostingMap expected;
    PostingBatches runs;
    for (int row = 0; row < 7; ++row) {
        GeneratedPostingMap scratch;
        if (row != 3) {
            for (int i = 0; i < 18000; ++i) {
                auto term = "shared-prefix-" + std::to_string(i);
                if (i % 5 == 0) term += "-" + std::to_string(row);
                scratch[term].push_back({row, PostingKind::section});
                expected[term].sections.push_back(row);
            }
        }
        runs.emplace_back(scratch);
    }
    const TermRowCounts counts{7, 0, 0, 0, 0};
    const auto reference = encode_compact_terms(expected, counts);
    const auto merged = merge_generated_terms(reference, {}, runs, counts);
    expect(merged.bytes == reference && merged.copied == expected.size(),
           "reused terms changed across independent runs");
    expect(encode_generated_terms(std::move(runs), counts).bytes == reference,
           "full dictionary depends on run boundaries or scratch lifetime");
}

void prefix_boundaries() {
    // Sorted adjacent keys share a leading byte of a multibyte codepoint.
    // Validate the reconstructed key, never a prefix or suffix in isolation.
    const TermRowCounts counts{0, 80, 0, 0, 0};
    TermPostingMap terms;
    std::vector<std::string> sorted;
    for (unsigned n = 0; n < 67; ++n) {
        auto key = std::string(125, 'x') + static_cast<char>('a' + n / 16) +
            "\xce" + static_cast<char>(0xb0 + n % 16);
        terms[key].facts.push_back(static_cast<int>(n));
        sorted.push_back(key);
    }
    const auto encoded = encode_compact_terms(terms, counts);
    PostingMaps delta(3);
    for (int i = static_cast<int>(sorted.size()) - 1; i >= 0; --i)
        delta[i / 24][sorted[i]].push_back({i, PostingKind::fact});
    const auto empty = encode_compact_terms({}, {});
    expect(merge_generated_terms(empty, {}, pack(delta), counts).bytes == encoded,
           "colliding sort prefixes changed the incremental dictionary");
    expect(encode_generated_terms(pack(delta), counts).bytes == encoded,
           "colliding sort prefixes changed the full dictionary");
    std::istringstream input(encoded);
    CompactTerms reader(input, counts);
    reader.validate_all();
    for (std::size_t n = sorted.size(); n-- > 0;) {
        const auto& key = sorted[n];
        expect(reader.lower_bound(key) == n && reader.term(static_cast<std::uint32_t>(n)) == key &&
               reader.lower_bound(key + "x") == n + 1, "restart, partial last group or gap lookup");
    }
    auto damaged = encoded;
    constexpr std::size_t first_block = 32 + 6 * 8;
    damaged.at(first_block + 2 + 128 + 1 + 3) = '\x80';
    reject(damaged, counts); // prefix plus a nonempty suffix exceeds 128
    damaged = encoded;
    // Change only the last key. Ordering still holds, but the shared UTF-8
    // lead byte is now followed by an invalid continuation. Four trailing
    // bytes encode the payload length, list mask, row count and delta.
    damaged.at(damaged.size() - 5) = '\xc0';
    reject(damaged, counts);
    damaged = encoded;
    std::size_t second_block = 0;
    for (unsigned i = 0; i < 8; ++i)
        second_block |= static_cast<std::size_t>(static_cast<unsigned char>(encoded[40 + i])) << (8U * i);
    damaged.at(second_block) = 1;
    reject(damaged, counts);
    damaged = encoded;
    damaged.at(second_block + 2) = 'a';
    reject(damaged, counts); // valid key, wrong order across a restart
    input.str(damaged);
    try { reader.validate_all(); }
    catch (const CliError& error) {
        expect(error.code() == "index-corrupt", "wrong repeated validation code");
        return;
    }
    throw std::runtime_error("validation reused an earlier lookup window");
}

void unchanged_postings() {
    using Kind = PostingKind;
    const TermRowCounts counts{5, 2, 3, 2, 2};
    TermPostingMap before;
    before["mixed"] = {{0, 4}, {1}, {2}, {1}, {0}};
    before["section"].sections = {2};
    const auto encoded = encode_compact_terms(before, counts);
    PostingMaps delta(2);
    delta[0]["mixed"] = {{0, Kind::section}, {4, Kind::section}};
    delta[1]["mixed"] = {{2, Kind::decision}, {1, Kind::contract}, {0, Kind::runbook}};
    delta[0]["section"] = {{2, Kind::section}};
    const auto same = merge_generated_terms(encoded, {0, 1}, pack(delta), counts);
    expect(same.bytes == encoded && same.copied == 2, "equal fresh lists were not reused");

    auto changed = delta;
    changed[1]["mixed"].front().index = 1;
    auto expected = before;
    expected["mixed"].decisions = {1};
    const auto edited = merge_generated_terms(encoded, {0, 1}, pack(changed), counts);
    expect(edited.bytes == encode_compact_terms(expected, counts) && edited.copied == 1,
           "equal list lengths hid a changed decision");
    changed = delta;
    changed[0]["section"].front().kind = Kind::decision;
    expected = before;
    expected["section"].sections.clear();
    expected["section"].decisions = {2};
    expect(merge_generated_terms(encoded, {0, 1}, pack(changed), counts).bytes == encode_compact_terms(expected, counts),
           "equal row IDs hid a changed kind");

    auto smaller = counts;
    smaller[0] = 4;
    try { (void)merge_generated_terms(encoded, {0, 1}, pack(delta), smaller); }
    catch (const CliError& e) {
        expect(e.code() == "index-corrupt", "wrong refusal for a stale row bound");
        return;
    }
    throw std::runtime_error("reused a posting outside the new section count");
}

void segmented_codec() {
    using Kind = PostingKind;
    // Rebuild the reference map from logical rows, independently of the
    // streaming merge. Include deletions, holes, shifted varints, mixed kinds
    // and terms found only in the old or new dictionary.
    std::mt19937 rng(77);
    for (unsigned round = 0; round < 80; ++round) {
        TermPostingMap before, expected;
        PostingMaps changed(5);
        const int n = round == 0 ? 0 : 350;
        std::vector<int> mapping;
        int dest = 0;
        before["old-section"].sections = {0};
        changed.front()["alpha"].push_back({0, Kind::section});
        expected["alpha"].sections = {0};
        auto add = [&] {
            const auto term = rng() % 2 ? "alpha" : "new";
            changed[1 + std::min(2, dest / 100)][term].push_back({dest, Kind::fact});
            expected[term].facts.push_back(dest++);
        };
        for (int row = 0; row < n; ++row) {
            if (rng() % 4 == 0) add();
            const auto key = row % 7 == 0 ? "alpha" : "source-" + std::to_string(rng() % 38);
            before[key].facts.push_back(row);
            if (rng() % 3 == 0) mapping.push_back(-1);
            else {
                mapping.push_back(dest);
                expected[key].facts.push_back(dest++);
            }
        }
        add();
        changed.back()["alpha"].push_back({1, Kind::decision});
        changed.back()["alpha"].push_back({0, Kind::contract});
        changed.back()["alpha"].push_back({2, Kind::runbook});
        expected["alpha"].decisions = {1};
        expected["alpha"].contracts = {0};
        expected["alpha"].runbooks = {2};
        const auto bytes = encode_compact_terms(before, {1, static_cast<unsigned>(n), 0, 0, 0});
        const TermRowCounts sizes{1, static_cast<unsigned>(dest), 2, 1, 3};
        const auto result = merge_generated_terms(bytes, mapping, pack(changed), sizes);
        expect(result.count == expected.size() && result.bytes == encode_compact_terms(expected, sizes),
               "merged postings differ from independently populated map");
    }
    const TermRowCounts counts{0, 3, 0, 0, 0};
    TermPostingMap map;
    map["keep"].facts = {0};
    map["shift"].facts = {1};
    map["drop"].facts = {2};
    const auto bytes = encode_compact_terms(map, counts);
    const auto compact = merge_generated_terms(bytes, {0, 2, -1}, {}, counts);
    expect(compact.copied == 1 && compact.remapped == 1 && compact.count == 2, "segment accounting");
    expect(merge_generated_terms(bytes, {-1, -1, -1}, {}, {}).bytes == encode_compact_terms({}, {}),
           "removed dictionary survived");
    auto reject_merge = [&](const std::string& input, const std::vector<int>& ids, const PostingMaps& delta) {
        try { (void)merge_generated_terms(input, ids, pack(delta), counts); }
        catch (const CliError& e) { expect(e.code() == "index-corrupt", "unexpected merge refusal"); return; }
        throw std::runtime_error("malformed segment merge accepted");
    };
    for (std::size_t n = 0; n < bytes.size(); ++n) reject_merge(bytes.substr(0, n), {0, 1, 2}, {});
    reject_merge(bytes, {0, 1}, {});
    reject_merge(bytes, {1, 0, -1}, {});
    reject_merge(bytes, {0, 0, -1}, {});
    reject_merge(bytes, {0, 1, 3}, {});
    reject_merge(bytes, {0, 1, 2}, {{{"keep", {{0, Kind::fact}}}}});
    // Out-of-order or repeated IDs across worker boundaries remain errors.
    for (int next : {0, 1}) {
        PostingMaps invalid(2);
        invalid.front()["new"].push_back({1, Kind::fact});
        invalid.back()["new"].push_back({next, Kind::fact});
        reject_merge(bytes, {0, 1, 2}, invalid);
    }
}

void retained_ranges() {
    // Span several restart groups and change the first key, the key
    // immediately before a restart and the last partial group independently.
    TermPostingMap source;
    const auto name = [](int i) { return "prefix-λ-" + std::to_string(10000 + i); };
    const TermRowCounts counts{0, 161, 0, 0, 0};
    std::vector<int> ids;
    for (int i = 0; i < 161; ++i) {
        ids.push_back(i);
        source[name(i)].facts.push_back(i);
    }
    const auto encoded = encode_compact_terms(source, counts);
    const auto all = merge_generated_terms(encoded, ids, {}, counts);
    expect(all.bytes == encoded && all.retained_records == 161 &&
           all.retained_bytes == encoded.size() - 32 - 12 * 8, "unchanged restart groups were rewritten");
    for (const int at : {0, 1, 14, 15, 16, 17, 31, 126, 127, 128, 159, 160}) {
        auto expected = source;
        auto map = ids;
        map[at] = -1;
        expected.erase(name(at));
        auto removed = merge_generated_terms(encoded, map, {}, counts);
        expect(removed.bytes == encode_compact_terms(expected, counts) &&
               removed.retained_records > 100 && removed.copied == 160,
               "wrong prefix or restart on removal");
        PostingMaps delta(1);
        const auto extra = name(at / 2) + "-added";
        delta.front()[extra].push_back({at, PostingKind::fact});
        expected[extra].facts.push_back(at);
        const auto added = merge_generated_terms(encoded, map, pack(delta), counts);
        expect(added.bytes == encode_compact_terms(expected, counts) && added.retained_records > 100,
               "insertion and removal across restart groups changed the dictionary");
    }
    // Shifting every ID crosses the single-byte varint boundary in both
    // directions. The clean encoder must agree on lengths and offsets.
    auto shifted = source;
    auto shifted_ids = ids;
    for (int i = 0; i < 161; ++i) {
        ++shifted_ids[i];
        shifted[name(i)].facts = {i + 1};
    }
    const TermRowCounts larger{0, 162, 0, 0, 0};
    const auto rebased = merge_generated_terms(encoded, shifted_ids, {}, larger);
    expect(rebased.bytes == encode_compact_terms(shifted, larger) &&
           rebased.remapped == 161 && !rebased.retained_records && !rebased.retained_bytes,
           "singleton expansion reused an old row or length");
    auto back = ids;
    back.insert(back.begin(), -1);
    expect(merge_generated_terms(rebased.bytes, back, {}, counts).bytes == encoded,
           "singleton contraction changed the dictionary");
    // A removed record is still untrusted. Reject malformed singletons,
    // including a row outside the old bounds, before applying the mapping.
    TermPostingMap last;
    last["single"].facts = {159};
    const auto singleton = encode_compact_terms(last, counts);
    const auto reject_removed = [](const std::string& damaged) {
        try { (void)merge_generated_terms(damaged, std::vector<int>(161, -1), {}, {}); }
        catch (const CliError& e) { expect(e.code() == "index-corrupt", "wrong singleton rejection"); return; }
        throw std::runtime_error("a malformed singleton disappeared during removal");
    };
    for (const auto& suffix : {std::string("\x80\x00", 2), std::string("\xa2\x01", 2),
                               std::string("\x01\x01", 2), std::string("\x80\x80", 2)}) {
        auto damaged = singleton;
        damaged.replace(damaged.size() - 2, 2, suffix);
        reject_removed(damaged);
    }
    for (const char bad : {'\0', '\x7f', '\xff'}) {
        auto damaged = singleton;
        damaged.at(damaged.find("single")) = bad;
        reject_removed(damaged);
    }
}

void codec() {
    retained_ranges();
    posting_run_boundaries();
    many_runs();
    unchanged_postings();
    segmented_codec();
    prefix_boundaries();
    block_validation();
    TermPostingMap map{{"alpha", {{0, 1, 128, 4000}, {0, 299}, {}, {3}, {0}}},
                       {"alphabet", {{2}, {}, {0}, {}, {}}}, {"βeta", {{12}, {}, {}, {}, {}}}};
    TermRowCounts counts{5000, 300, 1, 4, 1};
    const auto bytes = encode_compact_terms(map, counts);
    using Kind = PostingKind;
    PostingMaps generated(5);
    generated[0]["alpha"] = {{0, Kind::section}, {1, Kind::section}};
    generated[0]["alphabet"] = {{2, Kind::section}};
    generated[0]["βeta"] = {{12, Kind::section}};
    generated[1]["alpha"] = {{128, Kind::section}, {4000, Kind::section}, {0, Kind::fact}};
    generated[3]["alpha"] = {{299, Kind::fact}};
    generated[3]["alphabet"] = {{0, Kind::decision}};
    generated[4]["alpha"] = {{3, Kind::contract}, {0, Kind::runbook}};
    auto runs = pack(generated);
    const auto combined = encode_generated_terms(std::move(runs), counts);
    expect(combined.bytes == bytes && combined.count == map.size() && runs.empty(),
           "consuming encoder changed the lexical bytes or retained postings");
    std::istringstream input(bytes); CompactTerms terms(input, counts); terms.validate_all();
    expect(terms.size() == map.size(), "wrong dictionary count");
    for (const auto& [key, posting] : map) {
        const auto id = terms.lower_bound(key);
        expect(terms.term(id) == key && same(terms.posting(id), posting), "posting roundtrip differs");
    }
    expect(terms.lower_bound("") == 0 && terms.lower_bound("alphaa") == 1 &&
           terms.lower_bound("zz") == 2, "lower bound differs");
    for (std::size_t length = 0; length < bytes.size(); ++length) reject(bytes.substr(0, length), counts);
    reject(bytes + "x", counts);
    auto damaged = bytes; damaged[0] = 'X'; reject(damaged, counts);
    damaged = bytes; damaged[8] = '\xff'; reject(damaged, counts);
    damaged = bytes; damaged[32] = 0; reject(damaged, counts);
    damaged = bytes; damaged[40] = 0; reject(damaged, counts);
    auto wrong_counts = counts; ++wrong_counts[0]; reject(bytes, wrong_counts);
    // First group begins at 48. Its first key is [0,5,alpha], followed by
    // the posting size, a row-kind mask, four section IDs and the other lists.
    const auto bad_byte = [&](std::size_t at, unsigned value) {
        auto invalid = bytes; invalid.at(at) = static_cast<char>(value); reject(invalid, counts);
    };
    bad_byte(48, 1); // restart with a predecessor
    bad_byte(49, 0);
    bad_byte(49, 129);
    bad_byte(50, 0xff); // malformed UTF-8
    bad_byte(55, 0); // empty or overlapping record
    bad_byte(55, 127);
    bad_byte(56, 32); // unknown kind
    bad_byte(57, 0); // noncanonical empty list
    bad_byte(57, 127);
    bad_byte(58, 0); // zero delta
    damaged = bytes; damaged[55] = '\x85'; damaged[56] = 0; reject(damaged, counts);
    damaged = bytes; damaged.replace(55, 4, 4, '\xff'); damaged[59] = char(0x08); reject(damaged, counts);
    const auto second = 56U + static_cast<unsigned char>(bytes.at(55));
    bad_byte(second, 6); // longer than the preceding key
    damaged = bytes; damaged[second] = 0; damaged[second + 2] = 'a'; damaged[second + 3] = 'a';
    reject(damaged, counts); // unsorted keys
    damaged = bytes; damaged[second] = 4; damaged[second + 2] = 'a';
    reject(damaged, counts); // a shorter shared prefix must not encode a duplicate prefix byte
    bad_byte(second + 2, 0);
    std::mt19937 random(9137);
    map.clear();
    for (unsigned key = 0; key < 500; ++key) {
        auto& posting = map["key-" + std::to_string(key)];
        for (int row = 0; row < 5000; ++row) if (random() % 101 == 0) posting.sections.push_back(row);
    }
    const auto randomized = encode_compact_terms(map, counts);
    std::istringstream random_input(randomized); CompactTerms decoded(random_input, counts);
    decoded.validate_all();
    for (const auto& [key, posting] : map) expect(same(decoded.posting(decoded.lower_bound(key)), posting), "random parity");
    for (const auto* generator : {"shin-generator-v21-cpp-syntax", "shin-generator-v22-compact-lexical",
                                  "shin-generator-v29-static-impact"}) {
        bool refused = false;
        try { (void)compact_lexical_manifest({{"generator_version", generator}, {"term_index_format", "shin.lexical.v2"}}); }
        catch (const CliError& error) { refused = error.code() == "index-generator-unsupported"; }
        expect(refused, "retired generator accepted for retrieval");
    }
    for (const auto& marker : {Json(nullptr), Json(123), Json(""), Json("shin.lexical.v1")}) {
        bool refused = false;
        try { (void)compact_lexical_manifest({{"generator_version", kGeneratorVersion}, {"term_index_format", marker}}); }
        catch (const CliError&) { refused = true; }
        expect(refused, "invalid format marker accepted");
    }
    for (const auto& count : {Json(-1), Json(4294967296ULL), Json(1.5)}) {
        bool refused = false;
        try { (void)compact_term_count({{"row_counts", {{"terms", count}}}}); }
        catch (const CliError&) { refused = true; }
        expect(refused, "invalid manifest term count accepted");
    }
    // Small compressed input cannot inflate beyond the old logical row budget.
    constexpr std::uint32_t large_count = 10000000;
    auto inflated = encode_compact_terms({{"aa", {{0}, {}, {}, {}, {}}}}, {large_count, 0, 0, 0, 0});
    inflated.resize(48); // header and two offsets
    inflated.push_back(0);
    inflated += std::string(1, char(2)) + "aa";
    auto payload_length = large_count + 5U;
    while (payload_length >= 128) {
        inflated.push_back(static_cast<char>((payload_length & 127U) | 128U)); payload_length >>= 7U;
    }
    inflated.push_back(static_cast<char>(payload_length));
    inflated.push_back(1);
    inflated.append("\x80\xad\xe2\x04", 4);
    inflated.append(large_count, char(1));
    for (unsigned byte = 0; byte < 8; ++byte)
        inflated[40 + byte] = static_cast<char>((static_cast<std::uint64_t>(inflated.size()) >> (8U * byte)) & 255U);
    reject(inflated, {large_count, 0, 0, 0, 0});
    const auto empty = encode_compact_terms({}, {});
    std::istringstream empty_input(empty); CompactTerms empty_terms(empty_input, {});
    empty_terms.validate_all(); expect(empty_terms.size() == 0, "empty index");
}
void write(const fs::path& path, const std::string& data) {
    fs::create_directories(path.parent_path()); std::ofstream output(path, std::ios::binary); output << data;
    expect(static_cast<bool>(output), "fixture write failed");
}
void threshold_parity(const fs::path& base) {
    RuntimeOptions options;
    options.out_root = base / "group-threshold";
    const auto generated = options.out_root / kGeneratedDir;
    const auto posting = [](std::vector<int> ids) { return TermPosting{ids, ids, ids, ids, ids}; };
    TermPostingMap terms{{"quartz", posting({0, 1})}, {"granite", posting({0, 2})},
                         {"river stone", posting({0, 1, 3, 5})}, {"stone mill", posting({0, 3, 4})},
                         {"slate", posting({1, 3, 4, 5})}, {"marble", posting({4})}};
    const Json manifest{{"generator_version", kGeneratorVersion}, {"term_index_format", kTermIndexFormat},
        {"row_counts", {{"sections", 6}, {"facts", 6}, {"decisions", 6}, {"contracts", 6},
                        {"runbooks", 6}, {"terms", terms.size()}}}};
    write(generated / "manifest.json", manifest.dump());
    write(generated / "terms.lex", encode_compact_terms(terms, {6, 6, 6, 6, 6}));
    const auto query = prepare_term_groups({{"quartz", "granite", "river stone mill"},
                                            {"slate"}, {"marble", "river stone missing"}});
    const auto prepared = load_generated_query_group_candidates(options, query);
    expect(prepared.size() == 3 && prepared[0].facts == CandidateIds{0, 1, 2, 3} &&
           prepared[2].facts == CandidateIds{4}, "phrase intersection or alias union changed");
    for (int k = 1; k <= 3; ++k) {
        const CandidateIds expected = k == 1 ? CandidateIds{0, 1, 2, 3, 4, 5} :
                                       k == 2 ? CandidateIds{1, 3, 4} : CandidateIds{};
        for (const auto& rows : {select_generated_group_candidates(prepared, k),
                                 load_generated_query_candidates(options, query, k)}) {
            expect(rows.from_terms_index && rows.term_index_coverage_complete &&
                   rows.discovered_row_count == 5 * expected.size() && rows.sections == expected &&
                   rows.facts == expected && rows.decisions == expected && rows.contracts == expected &&
                   rows.runbooks == expected, "group vote counted aliases or mixed stores");
        }
    }
}

void manifest_reuse(const fs::path& base) {
    RuntimeOptions options;
    options.out_root = base / "manifest-reuse";
    options.lexical_manifest_cache = make_lexical_manifest_cache();
    const auto manifest = options.out_root / kGeneratedDir / "manifest.json";
    const TermRowCounts counts{1, 0, 0, 0, 0};
    const Json valid{{"generator_version", kGeneratorVersion}, {"term_index_format", "shin.lexical.v2"},
        {"row_counts", {{"sections", 1}, {"facts", 0}, {"decisions", 0}, {"contracts", 0}, {"runbooks", 0}, {"terms", 1}}},
        {"unrelated", {{"generator_version", "nested-marker-is-not-root-metadata"}}}};
    write(manifest, valid.dump());
    write(options.out_root / kGeneratedDir / "terms.lex",
          encode_compact_terms({{"alpha", {{0}, {}, {}, {}, {}}}}, counts));
    const auto groups = prepare_term_groups({{"alpha"}});
    const auto lookup = [&] {
        const auto rows = load_generated_query_candidates(options, groups, 1);
        expect(rows.from_terms_index && rows.sections == CandidateIds{0}, "manifest reuse changed candidates");
    };
    const auto refuses = [&](const std::string& code) {
        try { lookup(); }
        catch (const CliError& error) { expect(error.code() == code, "manifest reuse changed error code"); return; }
        throw std::runtime_error("manifest reuse admitted changed or malformed bytes");
    };
    lookup(); lookup();
    std::vector<std::future<void>> readers;
    for (int i = 0; i < 8; ++i) readers.push_back(std::async(std::launch::async, [&] {
        for (int repeat = 0; repeat < 4; ++repeat) lookup();
    }));
    for (auto& reader : readers) reader.get();
    const auto saved_time = fs::last_write_time(manifest);
    auto invalid = valid; invalid["term_index_format"] = "unsupported";
    write(manifest, invalid.dump()); fs::last_write_time(manifest, saved_time);
    refuses("index-generator-unsupported");
    invalid = valid; invalid["row_counts"]["sections"] = 2;
    write(manifest, invalid.dump()); refuses("index-corrupt");
    auto prefix = valid.dump(); prefix.pop_back();
    write(manifest, prefix + ",\"ignored\":{\"nested\":[1,]}}"); refuses("invalid-json");
    write(manifest, prefix + ",\"ignored\":\"" + std::string(1, '\xff') + "\"}"); refuses("invalid-json");
    write(manifest, prefix + ",\"generator_version\":\"unsupported\"}"); refuses("index-generator-unsupported");
    auto large = valid; large["unrelated"] = std::string(1024 * 1024 + 1, 'x');
    write(manifest, large.dump()); lookup(); // Oversized cache input keeps the uncached reader.
    write(manifest, valid.dump()); lookup();
    fs::remove(manifest); refuses("index-unavailable");
}
Json comparable(Json value) {
    if (value.is_object()) {
        // These are deliberately different snapshot identities, not retrieval results.
        for (const char* key : {"snapshot_id", "generator_version", "out_root", "receipt_id"}) value.erase(key);
        for (auto& item : value.items()) item.value() = comparable(item.value());
    } else if (value.is_array()) for (auto& item : value) item = comparable(item);
    return value;
}
void row_offset_parity(const fs::path& base) {
    Profile profile;
    profile.id = "row-offsets";
    profile.config_hash = "row-offsets-v1";
    profile.source_extensions = {".md"};
    const auto root = base / "row-offsets";
    for (int n = 0; n < 110; ++n)
        write(root / "docs" / ("page-" + std::to_string(n) + ".md"),
              "# Page " + std::to_string(n) + "\n\nText with \xc3\xa9 and \"quotes\".\n");
    const auto output = generate_outputs(profile, root);
    expect(output.section_count >= 110, "offset fixture did not cross decimal boundaries");
    for (const std::string name : {"sections", "facts", "decisions", "contracts", "runbooks"}) {
        const auto prefix = (kGeneratedDir / name).generic_string();
        const auto& bytes = output.files.at(prefix + ".jsonl");
        std::istringstream lines(bytes);
        std::ostringstream reference;
        std::size_t row = 0, position = 0;
        for (std::string line; std::getline(lines, line);) {
            const auto size = line.size() + 1;
            reference << row++ << '\t' << position << '\t' << size << '\n';
            position += size;
        }
        expect(position == bytes.size() && output.files.at(prefix + ".index.tsv") == reference.str(),
               "row offsets must cover the exact serialized bytes in order");
    }
}

void parity(const fs::path& base) {
    RuntimeOptions first;
    first.root = base / "root"; first.out_root = base / "first"; first.force_index = true;
    first.profile.id = "compact-fixture"; first.profile.config_hash = "compact-fixture-v1";
    first.profile.root_files = {"README.md"}; first.profile.source_extensions = {".md"};
    write(first.root / "README.md", "# Lexical fixture\n\nalpha transport publishes context with isolation.\n");
    write(first.root / "docs/contract.md", "# Publishing contract\n\nStatus: accepted\n\nalpha publisher checks beta permissions.\n");
    write(first.root / "docs/other.md", "# Reference\n\nalphabet and gamma preserve query boundaries.\n");
    std::string crowded = "# Prefix boundary\n\n";
    for (int i = 0; i < 2100; ++i) {
        if (i % 700 == 0) crowded += "\n\n## Block " + std::to_string(i) + "\n\n";
        crowded += "zzprefix" + std::to_string(i) + " ";
    }
    write(first.root / "docs/prefix.md", crowded + "\n");
    auto compact = first; compact.out_root = base / "compact";
#ifndef _WIN32
    auto unsafe = first; unsafe.out_root = base / "unsafe";
    fs::create_directories(unsafe.out_root / kGeneratedDir);
    const auto manifest = unsafe.out_root / kGeneratedDir / "manifest.json";
    const auto canary = base / "private-canary";
    write(canary, "must-not-be-parsed");
    const auto refused_probe = [&] {
        bool refused = false;
        try { (void)expected_generated_relative_files(unsafe); }
        catch (const CliError& error) { refused = error.code() == "snapshot-file-invalid"; }
        expect(refused, "format probe read an unsafe manifest");
    };
    fs::create_symlink(canary, manifest);
    refused_probe(); fs::remove(manifest);
    expect(::mkfifo(manifest.c_str(), 0600) == 0, "cannot create FIFO fixture");
    refused_probe(); fs::remove(manifest);
#endif
    const auto first_output = generate_outputs(first.profile, first.root);
    const auto new_output = generate_outputs(compact.profile, compact.root);
    for (const auto& [path, data] : first_output.files)
        if (path.find("terms.") == std::string::npos && !path.ends_with("manifest.json"))
            expect(new_output.files.at(path) == data, "nonlexical evidence changed");
    shin::generated_io::publish_snapshot(first.out_root, kGeneratedDir, first_output.files);
    shin::generated_io::publish_snapshot(compact.out_root, kGeneratedDir, new_output.files);
    expect(assess_index_freshness(first, true).current, "first exact freshness failed");
    expect(assess_index_freshness(compact, true).current, "compact exact freshness failed");
    for (const bool resident : {false, true}) {
        std::unique_ptr<RetrievalSession> a, b;
        if (resident) {
            a = std::make_unique<RetrievalSession>(GeneratedSnapshot::load(first), false);
            b = std::make_unique<RetrievalSession>(GeneratedSnapshot::load(compact), false);
        } else {
            a = std::make_unique<RetrievalSession>(first, false);
            b = std::make_unique<RetrievalSession>(compact, false);
        }
        for (const auto& words : std::vector<std::vector<std::string>>{{"alpha"}, {"alph"}, {"beta", "permissions"},
                {"docs/contract.md", "alpha"}, {"missingword"}, {"alpha", "publisher", "beta", "permissions", "context"}}) {
            const auto query = make_command_query_request(first.profile, words, 8, 3);
            for (const auto method : {&RetrievalSession::search, &RetrievalSession::context})
                expect(comparable((a.get()->*method)(query)) == comparable((b.get()->*method)(query)), "query parity failed");
            expect(comparable(a->brief(query)) == comparable(b->brief(query)), "brief parity failed");
        }
        for (const auto& word : {"publis", "zzprefix"}) {
            auto query = make_command_query_request(first.profile, {word, "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "theta"}, 8, 3);
            for (auto& group : query.prepared_term_groups)
                for (auto& term : group) term.allow_prefix = true;
            const auto left = load_generated_query_candidates(a->options(), query.prepared_term_groups, 1);
            const auto right = load_generated_query_candidates(b->options(), query.prepared_term_groups, 1);
            expect(left.term_index_coverage_complete == right.term_index_coverage_complete &&
                left.from_terms_index == right.from_terms_index, "prefix admission differs");
            expect(left.term_index_coverage_complete == (std::string(word) != "zzprefix"), "prefix boundary not exercised");
            expect(comparable(a->context(query)) == comparable(b->context(query)), "prefix result differs");
        }
        const auto request = parse_task_request({{"schema_version", "shin.task-request.v1"}, {"request_id", "format-parity"},
            {"task", {{"objective", "Check publication and permissions"},
                {"must", {{{"id", "publication"}, {"query", "alpha publisher"}},
                           {{"id", "permissions"}, {"query", "beta permissions"}}}}}}}, first.profile);
        auto render = [&](const RetrievalSession& session) {
            const auto pack = execute_agent_context_pack(session.options(), request, session, 1);
            return comparable(render_agent_context_pack(session.options(), {PackProjection::full, false, true}, request, session, pack));
        };
        auto pa = render(*a), pb = render(*b);
        if (pa != pb) { std::cerr << Json::diff(pa, pb).dump(2) << std::endl; }
        expect(pa == pb, "pack parity failed");
    }
}
} // namespace
int main(int argc, char** argv) {
    try {
        (void)argc; (void)argv;
        codec();
        const auto base = fs::temp_directory_path() / ("shin-compact-" + std::to_string(SteadyClock::now().time_since_epoch().count()));
        try { manifest_reuse(base); threshold_parity(base); row_offset_parity(base); parity(base); }
        catch (...) { fs::remove_all(base); throw; }
        fs::remove_all(base);
        std::cout << "compact lexical corruption, independent generations, disk/resident and pack parity passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
