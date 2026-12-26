#include "incremental_sources.h"
#include "context_internal.h"
#include "snapshot_verification.h"
#include <ranges>
#include <span>
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef SHIN_APPLE_COMPRESSION
#include <compression.h>
#endif

namespace shin::context {
namespace {
// Compact, kit-local records of extraction results, before global
// resolution, sorting, caps or Retool decoration. No original source bytes.
// Both directions share the field list. Decode only a verified private image.
struct Miss {};

// The executable identity binds a record to one kit and its codec. A record
// too large to retain is a local cache miss. Never truncate an extraction.
std::string compact(std::string bytes) {
#ifdef SHIN_APPLE_COMPRESSION
    if (bytes.size() > 256) {
        std::string packed(bytes.size() - 1, '\0');
        const auto written = compression_encode_buffer(reinterpret_cast<std::uint8_t*>(packed.data() + 4),
            packed.size() - 4, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
            nullptr, COMPRESSION_LZ4);
        if (written) {
            for (unsigned i = 0; i < 4; ++i) packed[i] = static_cast<char>((bytes.size() >> (8 * i)) & 255);
            packed.resize(4 + written);
            return packed;
        }
    }
    bytes.insert(0, 4, '\0');
#endif
    return bytes;
}
std::string_view unpack(const std::string& record, std::string& scratch) {
#ifdef SHIN_APPLE_COMPRESSION
    if (record.size() < 4) throw Miss{};
    std::size_t size = 0;
    for (unsigned i = 0; i < 4; ++i)
        size |= static_cast<std::size_t>(static_cast<unsigned char>(record[i])) << (8 * i);
    if (!size) return std::string_view(record).substr(4);
    if (size > IncrementalSources::max_file) throw Miss{};
    scratch.resize(size + 1);
    if (compression_decode_buffer(reinterpret_cast<std::uint8_t*>(scratch.data()), scratch.size(),
        reinterpret_cast<const std::uint8_t*>(record.data() + 4), record.size() - 4,
        nullptr, COMPRESSION_LZ4) != size) throw Miss{};
    return std::string_view(scratch).substr(0, size);
#else
    (void)scratch;
    return record;
#endif
}
// A small, per-file dictionary covers repeated paths, type names and terms.
// Bound the decoded size as well as the encoded size.
struct Budget {
    std::size_t left = IncrementalSources::max_file;
    void consume(std::size_t n) {
        if (n > left) throw Miss{};
        left -= n;
    }
};
// Discard observations with a different structure before decoding them.
constexpr std::uint32_t extraction_format = 9;
struct Pack : Budget {
    std::string bytes;
    bool intern = true;
    std::unordered_map<std::string_view, std::uint32_t> dictionary;
    void operator()(std::uint32_t n) {
        consume(4);
        while (n >= 128) {
            bytes.push_back(static_cast<char>((n & 127) | 128));
            n >>= 7;
        }
        bytes.push_back(static_cast<char>(n));
    }
    void operator()(const std::string& s) {
        consume(s.size());
        if (intern && s.size() >= 4) {
            const auto [it, fresh] = dictionary.emplace(s, static_cast<std::uint32_t>(dictionary.size()));
            if (!fresh) { (*this)(2 * it->second + 1); return; }
        }
        (*this)(static_cast<std::uint32_t>(s.size() * 2));
        bytes.append(s);
    }
    template<class Range, class F>
    void list(const Range& entries, F entry) {
        (*this)(static_cast<std::uint32_t>(entries.size()));
        for (const auto& item : entries) entry(item);
    }
};
struct Unpack : Budget {
    explicit Unpack(std::string_view input) : bytes(input) {}
    std::string_view bytes;
    std::vector<std::string_view> dictionary;
    std::uint32_t number() {
        consume(4);
        std::uint32_t n = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            if (bytes.empty()) throw Miss{};
            const auto ch = static_cast<unsigned char>(bytes.front());
            bytes.remove_prefix(1);
            if (shift == 28 && ch > 15) throw Miss{};
            n |= static_cast<std::uint32_t>(ch & 127) << shift;
            if (ch < 128) return n;
        }
        throw Miss{};
    }
    void operator()(int& value) { value = static_cast<int>(number()); }
    void operator()(std::string& s) {
        const auto tag = number();
        const auto n = tag / 2;
        std::string_view text;
        if (tag & 1) {
            if (n >= dictionary.size()) throw Miss{};
            text = dictionary[n];
        } else {
            if (n > bytes.size()) throw Miss{};
            text = bytes.substr(0, n);
            bytes.remove_prefix(n);
            if (n >= 4) dictionary.push_back(text);
        }
        consume(text.size());
        s.assign(text);
    }
    template<class T, class F>
    void list(std::vector<T>& entries, F entry) {
        const auto n = number();
        if (n > bytes.size()) throw Miss{};
        // Most per-file lists fit in one allocation. Do not let an unverified
        // count request a large buffer before its entries have been decoded.
        if (n <= 65536 / sizeof(T)) entries.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) entry(entries.emplace_back());
    }
};

template<class Stream, class Facts, class Relations>
void fields(Stream& io, Facts& facts, Relations& in) {
    auto strings = [&](auto& entries) { io.list(entries, [&](auto& s) { io(s); }); };
    io.list(facts, [&](auto& r) {
        io(r.id); io(r.record_type); io(r.path); io(r.status); io(r.area); io(r.title);
        io(r.summary); io(r.source); io(r.authority_level); strings(r.topics); io(r.line);
        io(r.evidence_kind); io(r.verification_level); io(r.start_line); io(r.end_line);
        strings(r.identifier_terms); io(r.symbol_name); io(r.span_hash); io(r.range_origin);
    });
    io.list(in.direct, [&](auto& r) {
        io(r.path); io(r.kind); io(r.text); io(r.target); io(r.status); io(r.resolved_path);
        io(r.line); io(r.target_start_line); io(r.target_end_line); io(r.target_range_origin);
    });
    io.list(in.bindings, [&](auto& r) {
        io(r.scope); io(r.symbol); io(r.declaration_path); io(r.payload_path);
        io(r.line); io(r.end_line); io(r.range_origin);
        if (r.scope.starts_with(kScriptExportScope) || r.scope.starts_with(kScriptLocalScope)) {
            io(r.declared_name); io(r.function_value);
        }
        if (r.scope.starts_with("member:cs:") || r.scope.starts_with("member:java:")) io(r.member_arity);
        if (r.scope == "csharp-type") io(r.csharp_type_flags);
        if (r.scope.starts_with("retool-workflow-uuid:") || r.scope == "retool-resource-uuid") io(r.declared_name);
    });
    io.list(in.references, [&](auto& r) {
        io(r.scope); io(r.path); io(r.target_symbol); io(r.line); io(r.kind);
        if (r.scope.starts_with("member:java:") || r.scope.starts_with("member:cs:") ||
            r.scope.starts_with("member:cs-receiver:")) {
            io(r.source_symbol); io(r.source_start_line); io(r.member_arity);
        }
    });
    io.list(in.java_calls, [&](auto& r) { io(r.target); io(r.caller); io(r.line); io(r.deferred); });
    io.list(in.imports, [&](auto& r) {
        io(r.path); io(r.target); strings(r.candidates); io(r.line);
    });
    io.list(in.script, [&](auto& r) {
        io(r.module); io(r.name); io(r.selector); io(r.kind); io(r.line);
        io(r.source_symbol); io(r.source_start_line);
    });
    strings(in.namespaces);
    io.list(in.cpp, [&](auto& r) {
        io(r.scope); io(r.name); io(r.kind); io(r.owner);
        io(r.line); io(r.end); io(r.owner_line); io(r.parameters);
    });
}
// Frame every field, including span hashes, identically for
// the per-file and global passes. An oversized group is never truncated.
template<class Rows>
std::string fact_identity(const Rows& rows, const IncrementalSources::Hash& digest,
                          bool projection = false) {
    try {
        Pack packed;
        // Short-lived projections use literal strings. Only the full
        // identity must match the persisted extraction codec.
        packed.intern = !projection;
        SourceRelationInputs empty;
        fields(packed, rows, empty);
        return digest(packed.bytes);
    } catch (const Miss&) { return {}; }
}

template<class Stream>
void document_fields(Stream& io, std::vector<SectionRow>& sections, DocumentFactBuildResult& facts,
                     StructuredDataCounts& counts) {
    io.list(sections, [&](auto& r) {
        io(r.document_id); io(r.path); io(r.status); io(r.authority_level); io(r.heading);
        io(r.anchor); io(r.preview); io(r.indexed_text); io(r.indexed_text_omitted_bytes);
        io.list(r.topics, [&](auto& s) { io(s); });
        io(r.line); io(r.level); io(r.start_line); io(r.end_line); io(r.chunk_index);
        io(r.row_type); io(r.evidence_kind); io(r.verification_level);
    });
    io(counts.json_key_candidate_sections); io(counts.json_key_indexed_sections); io(counts.json_key_capped_sections);
    io(facts.candidate_rows); io(facts.indexed_rows); io(facts.capped_rows);
    SourceRelationInputs empty;
    fields(io, facts.rows, empty);
}

}

void IncrementalSources::begin(const SourceFactPathResult& paths) {
    output_.clear();
    next.clear();
    retained_ = 0;
    reused_ = 0;
    reused_documents = 0;
    reused_fact_segments = reused_fact_rows = reused_fact_bytes = 0;
    copied_postings = remapped_postings = 0;
    facts_sha256.clear();
    terms_sha256.clear();
    fact_bytes = term_bytes = 0;
    for (const auto& path : paths.paths) output_.push_back(&next[path]);
}

namespace {
// Keep the optional input below the same bound as a retained validation
// generation. A miss only costs rendering work, never source coverage.
constexpr std::size_t max_segment_bytes = 256U * 1024 * 1024;
}

void IncrementalSources::release_segments() {
    prior_facts_ = {};
    prior_terms_ = {};
    prior_rows_ = 0;
}

void IncrementalSources::load_segments(const fs::path& root, std::size_t facts, std::size_t terms,
                                      const std::string& fact_hash, const std::string& term_hash) {
    release_segments();
    if (!facts || !terms || facts > max_segment_bytes || terms > max_segment_bytes - facts ||
        fact_hash.size() != 64 || term_hash.size() != 64) return;
    std::size_t offset = 0, rows = 0;
    for (auto& [path, file] : previous) {
        (void)path;
        auto& segment = file.facts;
        if (segment.bytes > facts - offset || segment.count > segment.bytes ||
            (!segment.count && segment.bytes) ||
            (!segment.identity.empty() && segment.identity.size() != 64)) return;
        segment.first = rows;
        segment.offset = offset;
        rows += segment.count;
        offset += segment.bytes;
    }
    if (offset != facts || !rows) return;
    const auto read = [&](const char* name, std::size_t size) {
        std::string content;
        content.reserve(size);
        stream_snapshot_file(root / kGeneratedDir / name, size,
            [&](std::string_view block) { content.append(block); });
        return content;
    };
    // The caller holds the old head's lock. Hash the exact in-memory copies
    // bound by the sealed image before exposing either to the two passes.
    auto jsonl = read("facts.jsonl", facts);
    if (digest(jsonl) != fact_hash) return;
    auto lex = read("terms.lex", terms);
    if (digest(lex) != term_hash) return;
    prior_facts_.heap = std::move(jsonl);
    prior_terms_.heap = std::move(lex);
    prior_rows_ = rows;
}

std::size_t IncrementalSources::share_segments(const fs::path& root, const fs::path& staging) {
#ifdef __APPLE__
    if (!prior_rows_) return 0;
    struct Descriptor {
        int fd;
        ~Descriptor() { if (fd >= 0) ::close(fd); }
    };
    constexpr int flags = O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC | O_NONBLOCK;
    const Descriptor directory{::open(staging.c_str(), flags | O_DIRECTORY)};
    struct stat dir{};
    if (directory.fd < 0 || ::fstat(directory.fd, &dir) || dir.st_uid != ::geteuid() ||
        (dir.st_mode & 07777) != 0700) return 0;
    // Never map a named publication. Even after its read lock is released,
    // a replacement or truncation must not change either generation pass.
    const auto share = [&](const char* name, SegmentBytes& bytes) -> std::size_t {
        const auto size = bytes.heap.size();
        if (size < 1024 * 1024) return 0;
        const Descriptor original{::open((root / kGeneratedDir / name).c_str(), flags)};
        struct stat info{};
        if (original.fd < 0 || ::fstat(original.fd, &info) || !S_ISREG(info.st_mode) ||
            info.st_uid != ::geteuid() || info.st_nlink != 1 || info.st_size != static_cast<off_t>(size)) return 0;
        constexpr auto slot = ".prior-segment";
        if (::fclonefileat(original.fd, directory.fd, slot, CLONE_NOOWNERCOPY)) return 0;
        const Descriptor copy{::openat(directory.fd, slot, flags | O_EXLOCK)};
        struct stat named{};
        if (copy.fd < 0 || ::fstat(copy.fd, &info) || !S_ISREG(info.st_mode) ||
            info.st_nlink != 1 || info.st_uid != ::geteuid() ||
            ::fstatat(directory.fd, slot, &named, AT_SYMLINK_NOFOLLOW) ||
            info.st_dev != named.st_dev || info.st_ino != named.st_ino ||
            ::unlinkat(directory.fd, slot, 0) || ::fstat(copy.fd, &info) || info.st_nlink != 0 ||
            info.st_size != static_cast<off_t>(size))
            throw_index_error("snapshot-backing-unavailable", "Cannot isolate a private segment clone.");
        void* ptr = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, copy.fd, 0);
        if (ptr == MAP_FAILED) return 0;
        std::shared_ptr<const char> clone(static_cast<const char*>(ptr),
            [size](const char* data) { ::munmap(const_cast<char*>(data), size); });
        // Only the exact bytes verified against the sealed directory qualify.
        if (std::string_view(clone.get(), size) != bytes.heap) return 0;
        bytes.clone = std::move(clone);
        bytes.length = size;
        std::string{}.swap(bytes.heap);
        return size;
    };
    const auto facts = share("facts.jsonl", prior_facts_);
    return facts + share("terms.lex", prior_terms_);
#else
    (void)root;
    (void)staging;
    return 0;
#endif
}

void IncrementalSources::project_sealed_facts(std::size_t index, const std::string& path,
                                              std::vector<FactRow>& rows) {
    if (!prior_rows_ || rows.empty()) return;
    auto& output = *output_.at(index);
    if (output.document_owner) return;
    const auto old = std::as_const(previous).find(path);
    if (old == previous.cend() || !old->second.extraction || output.extraction != old->second.extraction) return;
    const auto& segment = old->second.facts;
    if (segment.count != rows.size() || !segment.bytes || segment.identity.empty()) return;

    // The complete sort starts with (path, line, id). Reject ties rather
    // than relying on any of the fields we want to release. Sorting pointers
    // preserves the order seen by the global sort, including other owners.
    std::vector<const FactRow*> ordered;
    ordered.reserve(rows.size());
    bool text = false;
    for (const auto& row : rows) {
        if (row.path != path || row.verification_level != "source-observed" ||
            row.record_type.starts_with("retool-workflow-")) return;
        // File-first routing can still remove additional lexical windows.
        if ((row.record_type == "source-text" || row.record_type == "web-text") && std::exchange(text, true))
            return;
        ordered.push_back(&row);
    }
    const auto key = [](const FactRow* row) { return std::tie(row->line, row->id); };
    std::sort(ordered.begin(), ordered.end(), [&](auto a, auto b) { return key(a) < key(b); });
    for (std::size_t i = 1; i < ordered.size(); ++i)
        if (key(ordered[i - 1]) == key(ordered[i])) return;
    const auto sorted = ordered | std::views::transform([](const FactRow* row) -> const FactRow& { return *row; });
    if (fact_identity(sorted, digest) != segment.identity) return;

    output.facts.identity = segment.identity;
    for (auto& row : rows) {
        std::string{}.swap(row.title);
        std::string{}.swap(row.summary);
        if (row.range_origin != "syntax") std::string{}.swap(row.source);
        std::vector<std::string>{}.swap(row.topics);
        std::vector<std::string>{}.swap(row.identifier_terms);
    }
    // Bind the remaining glossary, sort and provenance fields too. If a
    // later pass ever changes them we must never use the old segment.
    output.projection = fact_identity(sorted, digest, true);
    if (output.projection.empty())
        throw_index_error("fact-generation-failed", "Cannot verify a projected fact group.");
}

IncrementalSources::SegmentPlan IncrementalSources::plan_facts(std::vector<FactRow>& rows) {
    SegmentPlan plan;
    plan.ranges.reserve(next.size());
    if (prior_rows_) plan.old_to_new.assign(prior_rows_, -1);
    auto pending = std::count_if(next.begin(), next.end(),
        [](const auto& item) { return !item.second.projection.empty(); });
    const bool projected = pending != 0;
    auto file = next.begin();
    for (std::size_t begin = 0, end; begin < rows.size(); begin = end) {
        const auto& path = rows[begin].path;
        end = begin + 1;
        while (end < rows.size() && rows[end].path == path) ++end;
        while (file != next.end() && file->first < path) ++file;
        if (file == next.end() || file->first != path) {
            // A future extractor may introduce synthetic owners. Do not
            // persist an incomplete directory for that generation.
            if (projected)
                throw_index_error("fact-generation-failed", "A projected fact group lost its owner.");
            reused_fact_segments = reused_fact_rows = reused_fact_bytes = 0;
            return {};
        }
        auto& result = file->second.facts;
        result.count = end - begin;
        plan.ranges.push_back({begin, end, &result, {}});
        const auto slice = std::span(rows).subspan(begin, result.count);
        const auto old = previous.find(path);
        if (!file->second.projection.empty()) {
            if (!prior_rows_ || old == previous.end() || fact_identity(slice, digest, true) != file->second.projection ||
                old->second.facts.count != result.count || !old->second.facts.bytes ||
                old->second.facts.identity != result.identity)
                throw_index_error("fact-generation-failed", "A projected fact group changed during assembly.");
            --pending;
        } else {
            result.identity = fact_identity(slice, digest);
            if (result.identity.empty()) continue;
        }
        if (!prior_rows_ || old == previous.end()) continue;
        const auto& prior = old->second.facts;
        if (prior.count != result.count || prior.identity != result.identity) continue;
        plan.ranges.back().retained = prior_facts_.view().substr(prior.offset, prior.bytes);
        for (std::size_t i = 0; i < prior.count; ++i)
            plan.old_to_new[prior.first + i] = static_cast<int>(begin + i);
        ++reused_fact_segments;
        reused_fact_rows += prior.count;
        reused_fact_bytes += prior.bytes;
    }
    if (pending) throw_index_error("fact-generation-failed", "A projected fact group disappeared during assembly.");
    if (!reused_fact_rows) {
        plan.old_to_new.clear();
        return plan;
    }
    // Do not move any input until every owner has been resolved. A fallback
    // above must still be able to render the full, independently computed set.
    plan.fresh_ids.reserve(rows.size() - reused_fact_rows);
    for (auto& range : plan.ranges) {
        if (!range.retained.empty()) continue;
        const auto first = plan.fresh_ids.size();
        for (auto i = range.begin; i < range.end; ++i) {
            if (i != plan.fresh_ids.size()) rows[plan.fresh_ids.size()] = std::move(rows[i]);
            plan.fresh_ids.push_back(static_cast<int>(i));
        }
        range.begin = first;
        range.end = plan.fresh_ids.size();
    }
    rows.resize(plan.fresh_ids.size());
    if (rows.size() < rows.capacity() / 2) rows.shrink_to_fit();
    return plan;
}

void IncrementalSources::seal_segments(const std::string& facts, const std::string& terms) {
    if (facts.empty() || facts.size() > max_segment_bytes || terms.size() > max_segment_bytes - facts.size()) return;
    std::size_t bytes = 0;
    for (const auto& [path, file] : next) { (void)path; bytes += file.facts.bytes; }
    if (bytes != facts.size()) return;
    fact_bytes = facts.size();
    term_bytes = terms.size();
    facts_sha256 = digest(facts);
    terms_sha256 = digest(terms);
}

void IncrementalSources::document(const Profile& profile, const SourceDoc& doc,
        std::vector<SectionRow>& sections, DocumentFactBuildResult& facts, StructuredDataCounts& counts) {
    // Only intrinsic rows are reusable. Links, wiki resolution, lifecycle and
    // all cross-document aggregates are always derived from this generation.
    StructuredDataCounts local;
    auto& owner = next.at(doc.path);
    owner.document_owner = true;
    auto& output = owner.document;
    const auto identity = digest(Json::array({digest(doc.content), doc.id, doc.kind, doc.doc_type, doc.area,
        doc.status, doc.title, doc.summary, doc.topics, doc.content_hash,
        doc.evidence_kind, doc.verification_level}).dump());
    const auto old = previous.find(doc.path);
    if (old != previous.end() && old->second.document) {
        try {
            std::string scratch, key;
            Unpack input{unpack(*old->second.document, scratch)};
            input(key);
            if (key != identity) throw Miss{};
            document_fields(input, sections, facts, local);
            if (!input.bytes.empty()) throw Miss{};
            output = old->second.document;
            retained_ += output->size();
            ++reused_documents;
        } catch (const Miss&) { sections.clear(); facts = {}; local = {}; }
    }
    if (!output) {
        sections = build_sections(profile, doc, &local);
        facts = build_fact_rows(profile, doc);
        try {
            Pack record;
            record(identity);
            document_fields(record, sections, facts, local);
            auto encoded = compact(std::move(record.bytes));
            if (encoded.size() <= max_file && retained_ + encoded.size() <= max_extractions) {
                retained_ += encoded.size();
                output = std::make_shared<const std::string>(std::move(encoded));
            }
        } catch (const Miss&) { /* Optional document acceleration. */ }
    }
    counts.json_key_candidate_sections += local.json_key_candidate_sections;
    counts.json_key_indexed_sections += local.json_key_indexed_sections;
    counts.json_key_capped_sections += local.json_key_capped_sections;
}

bool IncrementalSources::reuse(std::size_t index, const SourceFactPathResult& paths,
        const std::string& hash, const SourceFactSource& source, bool vocabulary, bool large,
        std::vector<FactRow>& rows, SourceRelationInputs& inputs, std::string& terms, std::size_t& chunks) {
    auto& file = *output_.at(index);
    file.sha256 = hash;
    file.content_hash = source.content_hash;
    const auto old = std::as_const(previous).find(source.path);
    if (old == previous.cend() || old->second.sha256 != file.sha256 ||
        !old->second.extraction) return false;
    try {
        std::string scratch;
        Unpack data{unpack(*old->second.extraction, scratch)};
        if (data.number() != extraction_format || data.number() != unsigned(vocabulary) || data.number() != unsigned(large)) return false;
        SourceMembership selected(paths.paths);
        for (auto left = data.number(); left; --left) {
            std::string path;
            data(path);
            if (data.number() != unsigned(selected.probe(path))) return false;
        }
        data(terms);
        chunks = data.number();
        fields(data, rows, inputs);
        if (!data.bytes.empty()) throw Miss{};
        file.extraction = old->second.extraction;
        retained_.fetch_add(file.extraction->size(), std::memory_order_relaxed);
        reused_.fetch_add(1, std::memory_order_relaxed);
        return true;
    } catch (const Miss&) {
        rows.clear(); inputs = {}; terms.clear(); chunks = 0;
        return false;
    }
}

void IncrementalSources::remember(std::size_t index, bool vocabulary, bool large,
        const SourceMembership::Observations& dependencies,
        const std::vector<FactRow>& rows, const SourceRelationInputs& inputs,
        const std::string& terms, std::size_t chunks) {
    if (retained_.load(std::memory_order_relaxed) >= max_extractions) return;
    try {
        Pack record;
        record(extraction_format);
        record(unsigned(vocabulary)); record(unsigned(large));
        record(static_cast<std::uint32_t>(dependencies.size()));
        for (const auto& [key, present] : dependencies) { record(key); record(unsigned(present)); }
        record(terms); record(static_cast<std::uint32_t>(chunks));
        fields(record, rows, inputs);
        record.bytes = compact(std::move(record.bytes));
        if (record.bytes.size() > max_file) return;
        if (retained_.fetch_add(record.bytes.size(), std::memory_order_relaxed) + record.bytes.size() <= max_extractions)
            output_.at(index)->extraction = std::make_shared<const std::string>(std::move(record.bytes));
    } catch (const Miss&) { /* An oversized file is parsed again next time. */ }
}
void IncrementalSources::finish() {
    output_.clear();
    // Stable path order even when concurrent insertion hit the optional budget.
    std::size_t left = max_extractions;
    for (auto& [path, file] : next) {
        (void)path;
        for (auto* data : {&file.extraction, &file.document}) {
            if (!*data) continue;
            if ((*data)->size() > left) data->reset();
            else left -= (*data)->size();
        }
    }
}
}
