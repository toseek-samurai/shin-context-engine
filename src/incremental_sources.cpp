#include "incremental_sources.h"
#include "script_modules.h"
#include "source_glossary.h"
#include "context_internal.h"
#include "snapshot_verification.h"
#include <array>
#include <bit>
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
constexpr std::uint32_t extraction_format = 15;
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
    void list(std::vector<T>& entries, F entry, std::size_t limit = UINT32_MAX) {
        const auto n = number();
        if (n > bytes.size() || n > limit) throw Miss{};
        // Most per-file lists fit in one allocation. Do not let an unverified
        // count request a large buffer before its entries have been decoded.
        if (n <= 65536 / sizeof(T)) entries.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) entry(entries.emplace_back());
    }
};

// Only normalized glossary terms, their local declaration/subject and numeric
// observations belong to the file. The graph and all cross-file votes are
// resolved anew. Never persist a source line, literal or body here.
void write_observations(Pack& out, const SourceFactSource& file) {
    out(file.java_write_keys);
    out.list(file.descriptions, [&](const auto& label) {
        out(label.line); out(label.words); out(label.subject);
    });
    out.list(file.behaviors, [&](const auto& item) {
        out(item.first);
        out(static_cast<std::uint32_t>(item.second));
        out(static_cast<std::uint32_t>(item.second >> 32));
    });
    out.list(file.method_openings, [&](const MethodOpening& h) {
        out(h.first); out(h.line); out(h.last); out(h.name); out(h.hash);
    });
}

void read_observations(Unpack& in, SourceFactSource& file, std::size_t facts, bool vocabulary) {
    const auto valid_line = [&](int line) {
        return line > 0 && static_cast<std::uintmax_t>(line) <= file.byte_count;
    };
    file.java_write_keys = in.number();
    if (file.java_write_keys && (!vocabulary || !file.path.ends_with(".java"))) throw Miss{};
    in.list(file.descriptions, [&](SourceDescription& label) {
        in(label.line); in(label.words); in(label.subject);
        if (!valid_line(label.line) || label.words.empty() || label.words.size() > kDescriptionBytes ||
            label.words.find_first_not_of("abcdefghijklmnopqrstuvwxyz ") != std::string::npos ||
            label.subject.size() > 80 || label.subject.empty() == test_source_path(file.path) ||
            label.subject.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$") !=
                std::string::npos) throw Miss{};
    }, kDescriptionsPerFile);
    in.list(file.behaviors, [&](auto& item) {
        in(item.first);
        item.second = in.number();
        item.second |= static_cast<std::uint64_t>(in.number()) << 32;
        if (!valid_line(item.first) || std::popcount(item.second) < 2) throw Miss{};
    }, facts);
    if (!std::is_sorted(file.behaviors.begin(), file.behaviors.end())) throw Miss{};
    in.list(file.method_openings, [&](MethodOpening& h) {
        in(h.first); in(h.line); in(h.last); in(h.name); in(h.hash);
        if (!valid_line(h.first) || !valid_line(h.last) || h.first > h.line || h.line > h.last ||
            h.last - h.first >= MethodOpening::member_lines || h.name.empty() || h.name.size() > 80 ||
            h.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != h.name.npos ||
            h.hash.size() != 24 || !h.hash.starts_with("fnv1a64:") ||
            h.hash.find_first_not_of("0123456789abcdef", 8) != h.hash.npos) throw Miss{};
    }, std::min(facts, kDescriptionsPerFile));
}

template<class Stream, class Source>
void search_fields(Stream& io, Source& source) {
    io(source.routing_terms);
    io.list(source.native_bodies, [&](auto& r) {
        io(r.begin); io(r.name); io(r.name_end); io(r.open); io(r.end); io(r.span_hash);
    });
}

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
    io.list(in.native, [&](auto& r) {
        if constexpr (std::is_same_v<Stream, Pack>) io(static_cast<int>(r.kind));
        else {
            const auto tag = io.number();
            if (tag > NativeDirective::unknown_include_dir) throw Miss{};
            r.kind = static_cast<NativeDirective::Kind>(tag);
        }
        io(r.name); io(r.value); io(r.line); io(r.end);
    });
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
    retained_term_records = retained_term_bytes = 0;
    binding_environment.clear();
    reused_bindings = retained_descriptors = 0;
    facts_sha256.clear();
    terms_sha256.clear();
    fact_bytes = term_bytes = 0;
    output_.reserve(paths.paths.size());
    auto prior = previous.cbegin();
    for (const auto& path : paths.paths) {
        if (!output_.empty() && path < output_.back().owner->first) prior = previous.lower_bound(path);
        while (prior != previous.cend() && prior->first < path) ++prior;
        const auto owner = next.try_emplace(next.end(), path);
        output_.push_back({&*owner, prior != previous.cend() && prior->first == path ? &prior->second : nullptr});
    }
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

#ifdef __APPLE__
// The clone is unlinked, read-only and exclusively held. Keep the descriptor,
// not a second resident copy of both artifacts through two generation passes.
struct IncrementalSources::PrivateSegment {
    int fd = -1;
    std::size_t length = 0;
    ~PrivateSegment() { if (fd >= 0) ::close(fd); }

    std::shared_ptr<const char> map() const {
        void* ptr = ::mmap(nullptr, length, PROT_READ, MAP_PRIVATE, fd, 0);
        if (ptr == MAP_FAILED) return {};
        return {static_cast<const char*>(ptr),
            [size = length](const char* data) { ::munmap(const_cast<char*>(data), size); }};
    }
};
#endif

IncrementalSources::TermView IncrementalSources::previous_terms() const {
#ifdef __APPLE__
    if (const auto& clone = prior_terms_.clone) {
        auto mapping = clone->map();
        if (!mapping) throw_index_error("snapshot-backing-unavailable", "Cannot map the private term dictionary.");
        return {mapping, {mapping.get(), clone->length}};
    }
#endif
    return {{}, prior_terms_.heap};
}

void IncrementalSources::SegmentBytes::append(std::string& out, std::size_t offset, std::size_t bytes) const {
#ifdef __APPLE__
    if (clone) {
        if (offset > clone->length || bytes > clone->length - offset)
            throw std::logic_error("Invalid private fact range");
        std::array<char, 64 * 1024> buffer;
        while (bytes) {
            const auto count = ::pread(clone->fd, buffer.data(), std::min(bytes, buffer.size()),
                                       static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0)
                throw_index_error("snapshot-backing-unavailable", "Cannot read the complete private fact range.");
            out.append(buffer.data(), static_cast<std::size_t>(count));
            bytes -= static_cast<std::size_t>(count);
            offset += static_cast<std::size_t>(count);
        }
        return;
    }
#endif
    if (offset > heap.size() || bytes > heap.size() - offset)
        throw std::logic_error("Invalid retained fact range");
    out.append(heap, offset, bytes);
}

void IncrementalSources::load_segments(const fs::path& root, std::size_t facts, std::size_t terms,
                                      const std::string& fact_hash, const std::string& term_hash,
                                      VerifiedSnapshot* captured) {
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
    const auto read = [&](const char* name, std::size_t size, std::string VerifiedSnapshot::*member) {
        const auto path = kGeneratedDir / name;
        if (captured && captured->out_root == root && (captured->*member).size() == size) {
            const auto entry = captured->fingerprints.find(path.generic_string());
            if (entry != captured->fingerprints.end() && entry->second.metadata.byte_count == size &&
                file_metadata(root / path) == entry->second.metadata) {
                return std::move(captured->*member);
            }
        }
        std::string content;
        content.reserve(size);
        stream_snapshot_file(root / path, size,
            [&](std::string_view block) { content.append(block); });
        return content;
    };
    // The caller holds the old head's lock. Hash the exact in-memory copies
    // bound by the sealed image before exposing either to the two passes.
    auto jsonl = read("facts.jsonl", facts, &VerifiedSnapshot::captured_facts);
    if (digest(jsonl) != fact_hash) return;
    auto lex = read("terms.lex", terms, &VerifiedSnapshot::captured_terms);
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
        constexpr auto slot = ".prior-segment";
        struct stat info{};
        auto clone = std::make_shared<PrivateSegment>();
        {
            const Descriptor original{::open((root / kGeneratedDir / name).c_str(), flags)};
            if (original.fd < 0 || ::fstat(original.fd, &info) || !S_ISREG(info.st_mode) ||
                info.st_uid != ::geteuid() || info.st_nlink != 1 || info.st_size != static_cast<off_t>(size)) return 0;
            if (::fclonefileat(original.fd, directory.fd, slot, CLONE_NOOWNERCOPY)) return 0;
        }
        clone->fd = ::openat(directory.fd, slot, flags | O_EXLOCK);
        clone->length = size;
        struct stat named{};
        if (clone->fd < 0 || ::fstat(clone->fd, &info) || !S_ISREG(info.st_mode) ||
            info.st_nlink != 1 || info.st_uid != ::geteuid() ||
            ::fstatat(directory.fd, slot, &named, AT_SYMLINK_NOFOLLOW) ||
            info.st_dev != named.st_dev || info.st_ino != named.st_ino ||
            ::unlinkat(directory.fd, slot, 0) || ::fstat(clone->fd, &info) || info.st_nlink != 0 ||
            info.st_size != static_cast<off_t>(size))
            throw_index_error("snapshot-backing-unavailable", "Cannot isolate a private segment clone.");
        // Only the exact bytes verified against the sealed directory qualify.
        const auto mapping = clone->map();
        if (!mapping || std::string_view(mapping.get(), size) != bytes.heap) return 0;
        bytes.clone = std::move(clone);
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
    const auto [owner, prior] = output_.at(index);
    auto& output = owner->second;
    if (owner->first != path || output.document_owner || !prior || !prior->extraction ||
        output.extraction != prior->extraction) return;
    const auto& segment = prior->facts;
    if (segment.count != rows.size() || !segment.bytes || segment.identity.empty()) return;

    // The complete sort starts with (path, line, id). Reject ties rather
    // than relying on any of the fields we want to release. Sorting pointers
    // preserves the order seen by the global sort, including other owners.
    std::vector<FactRow*> ordered;
    ordered.reserve(rows.size());
    bool text = false;
    for (auto& row : rows) {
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

    // One real row carries the owner through sorting and the closing check.
    // A sealed group cannot disappear, even if it has no declarations.
    // Keep every input to late consumers. Invalid evidence must still reach
    // the normal provenance check. Retool and mutable windows failed above.
    const auto discard = [owner_row = &rows.front()](const FactRow& row) {
        return &row != owner_row && !glossary_declaration(row) &&
            !row.record_type.ends_with("-syntax-incomplete") && evidence_kind_valid(row.evidence_kind);
    };
    output.facts.identity = segment.identity;
    output.facts.count = rows.size();
    std::erase_if(ordered, [&](const FactRow* row) { return discard(*row); });
    for (auto* row : ordered) {
        std::string{}.swap(row->title);
        std::string{}.swap(row->summary);
        if (row->range_origin != "syntax") std::string{}.swap(row->source);
        std::vector<std::string>{}.swap(row->topics);
        std::vector<std::string>{}.swap(row->identifier_terms);
    }
    // Bind the remaining glossary, sort and provenance fields too. If a
    // later pass ever changes them we must never use the old segment.
    output.projection = fact_identity(sorted, digest, true);
    if (output.projection.empty())
        throw_index_error("fact-generation-failed", "Cannot verify a projected fact group.");
    if (ordered.size() != rows.size()) {
        std::erase_if(rows, discard);
        if (rows.size() < rows.capacity() / 2) rows.shrink_to_fit();
    }
}

FactPublicationPlan IncrementalSources::plan_facts(std::vector<FactRow>& rows) {
    FactPublicationPlan plan;
    plan.ranges.reserve(next.size());
    if (prior_rows_) plan.old_to_new.assign(prior_rows_, -1);
    auto pending = std::count_if(next.begin(), next.end(),
        [](const auto& item) { return !item.second.projection.empty(); });
    const bool projected = pending != 0;
    auto file = next.begin();
    auto old = previous.cbegin();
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
        const bool sealed = !file->second.projection.empty();
        if (!sealed) result.count = end - begin;
        if (result.count < end - begin ||
            result.count > static_cast<std::size_t>(std::numeric_limits<int>::max()) - plan.published_rows)
            throw_index_error("fact-generation-failed", "Invalid published fact range.");
        result.first = plan.published_rows;
        plan.published_rows += result.count;
        plan.ranges.push_back({begin, end, &*file});
        const auto slice = std::span(rows).subspan(begin, end - begin);
        while (old != previous.cend() && old->first < path) ++old;
        const bool matched = prior_rows_ && old != previous.cend() && old->first == path;
        if (sealed) {
            if (!matched || fact_identity(slice, digest, true) != file->second.projection ||
                old->second.facts.count != result.count || !old->second.facts.bytes ||
                old->second.facts.identity != result.identity)
                throw_index_error("fact-generation-failed", "A projected fact group changed during assembly.");
            --pending;
        } else {
            result.identity = fact_identity(slice, digest);
            if (result.identity.empty()) continue;
        }
        if (!matched) continue;
        const auto& prior = old->second.facts;
        if (prior.count != result.count || prior.identity != result.identity) continue;
        plan.ranges.back().prior_offset = prior.offset;
        plan.ranges.back().prior_bytes = prior.bytes;
        plan.retained_bytes_ += prior.bytes;
        result.bytes = prior.bytes;
        for (std::size_t i = 0; i < prior.count; ++i)
            plan.old_to_new[prior.first + i] = static_cast<int>(result.first + i);
        ++reused_fact_segments;
        reused_fact_rows += prior.count;
        reused_fact_bytes += prior.bytes;
    }
    if (pending) throw_index_error("fact-generation-failed", "A projected fact group disappeared during assembly.");
    if (!plan.retained_bytes_) {
        plan.old_to_new.clear();
        return plan;
    }
    // Do not move any input until every owner has been resolved. A fallback
    // above must still be able to render the full, independently computed set.
    plan.input_ = &prior_facts_;
    plan.fresh_ids.reserve(plan.published_rows - reused_fact_rows);
    for (auto& range : plan.ranges) {
        if (range.prior_bytes) continue;
        const auto first = plan.fresh_ids.size();
        for (auto i = range.begin; i < range.end; ++i) {
            if (i != plan.fresh_ids.size()) rows[plan.fresh_ids.size()] = std::move(rows[i]);
            plan.fresh_ids.push_back(static_cast<int>(range.output().first + (i - range.begin)));
        }
        range.begin = first;
        range.end = plan.fresh_ids.size();
    }
    rows.resize(plan.fresh_ids.size());
    if (rows.size() < rows.capacity() / 2) rows.shrink_to_fit();
    return plan;
}

std::string FactPublicationPlan::join(std::string fresh) const {
    if (!retained_bytes_) return fresh;
    std::string joined;
    if (retained_bytes_ > joined.max_size() - fresh.size())
        throw_index_error("fact-generation-failed", "Generated facts exceed the string size limit.");
    joined.reserve(retained_bytes_ + fresh.size());
    std::string_view remaining = fresh;
    // Coalesce adjacent spans from the old file. A deleted owner leaves a
    // gap even when the two surviving owners are neighbors in the new file.
    for (auto it = ranges.begin(); it != ranges.end();) {
        const auto& range = *it++;
        if (range.prior_bytes) {
            auto bytes = range.prior_bytes;
            while (it != ranges.end() && it->prior_bytes && it->prior_offset == range.prior_offset + bytes) {
                bytes += it->prior_bytes;
                ++it;
            }
            input_->append(joined, range.prior_offset, bytes);
        } else {
            const auto size = range.output().bytes;
            if (size > remaining.size()) throw std::logic_error("Missing fresh fact range");
            joined.append(remaining.substr(0, size));
            remaining.remove_prefix(size);
        }
    }
    if (!remaining.empty() || joined.size() != retained_bytes_ + fresh.size())
        throw std::logic_error("Unexpected generated fact length");
    return joined;
}

IncrementalSources::TermSeal IncrementalSources::seal_terms(const std::string& terms) const {
    return {terms.size(), terms.size() <= max_segment_bytes ? digest(terms) : std::string{}};
}

void IncrementalSources::seal_segments(const std::string& facts, TermSeal terms) {
    if (facts.empty() || facts.size() > max_segment_bytes || terms.bytes > max_segment_bytes - facts.size()) return;
    std::size_t bytes = 0;
    for (const auto& [path, file] : next) { (void)path; bytes += file.facts.bytes; }
    if (bytes != facts.size()) return;
    fact_bytes = facts.size();
    term_bytes = terms.bytes;
    facts_sha256 = digest(facts);
    terms_sha256 = std::move(terms.hash);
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
        std::string_view hash, SourceFactSource& source, bool vocabulary, bool large,
        std::vector<FactRow>& rows, SourceRelationInputs& inputs, std::size_t& chunks) {
    const auto [owner, prior] = output_.at(index);
    auto& file = owner->second;
    file.sha256 = hash;
    file.content_hash = source.content_hash;
    if (owner->first != source.path || !prior || prior->sha256 != file.sha256 ||
        prior->content_hash != file.content_hash || !prior->extraction) return false;
    try {
        std::string scratch;
        Unpack data{unpack(*prior->extraction, scratch)};
        if (data.number() != extraction_format || data.number() != unsigned(vocabulary) ||
            data.number() != unsigned(large)) return false;
        SourceMembership selected(paths.paths);
        for (auto left = data.number(); left; --left) {
            std::string path;
            data(path);
            if (data.number() != unsigned(selected.probe(path))) return false;
        }
        search_fields(data, source);
        if (source.native_bodies.size() > NativeBody::per_file ||
            std::any_of(source.native_bodies.begin(), source.native_bodies.end(), [&](const auto& body) {
                return !body.valid() || static_cast<std::size_t>(body.end) > source.byte_count;
            })) throw Miss{};
        chunks = data.number();
        fields(data, rows, inputs);
        read_observations(data, source, rows.size(), vocabulary);
        if (!data.bytes.empty()) throw Miss{};
        file.extraction = prior->extraction;
        retained_.fetch_add(file.extraction->size(), std::memory_order_relaxed);
        reused_.fetch_add(1, std::memory_order_relaxed);
        return true;
    } catch (const Miss&) {
        rows.clear(); inputs = {}; source.routing_terms.clear(); source.native_bodies.clear(); chunks = 0;
        source.descriptions.clear(); source.behaviors.clear(); source.method_openings.clear(); source.java_write_keys = 0;
        return false;
    }
}

void IncrementalSources::remember(std::size_t index, bool vocabulary, bool large,
        const SourceMembership::Observations& dependencies,
        const std::vector<FactRow>& rows, const SourceRelationInputs& inputs,
        const SourceFactSource& source, std::size_t chunks) {
    if (retained_.load(std::memory_order_relaxed) >= max_extractions) return;
    try {
        Pack record;
        record(extraction_format);
        record(unsigned(vocabulary)); record(unsigned(large));
        record(static_cast<std::uint32_t>(dependencies.size()));
        for (const auto& [key, present] : dependencies) { record(key); record(unsigned(present)); }
        search_fields(record, source);
        record(static_cast<std::uint32_t>(chunks));
        fields(record, rows, inputs);
        write_observations(record, source);
        record.bytes = compact(std::move(record.bytes));
        if (record.bytes.size() > max_file) return;
        if (retained_.fetch_add(record.bytes.size(), std::memory_order_relaxed) + record.bytes.size() <= max_extractions)
            output_.at(index).owner->second.extraction = std::make_shared<const std::string>(std::move(record.bytes));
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
    retained_ = max_extractions - left;
}

namespace {
// A changed call affects its owner. Changes to module resolution, declaration
// ambiguity, dispatch metadata or header visibility can affect other owners.
// Preserve sequence, duplicate declarations and negative membership facts.
// Frame records before hashing so neither boundary nor order is implicit.
std::string environment_key(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                            const std::vector<std::string>& configs, const std::vector<SourceRelationInputs>& inputs,
                            const std::set<std::string>& partial, const IncrementalSources::Hash& digest) {
    Pack block;
    block.intern = false;
    std::string hashes;
    const auto flush = [&] {
        hashes += digest(block.bytes);
        block.bytes.clear();
        block.left = IncrementalSources::max_file;
    };
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto& input = inputs[i];
        block(paths[i]); block(indexed.contains(paths[i])); block(partial.contains(paths[i]));
        block(configs[i]);
        for (const auto& b : input.bindings) {
            if (!b.scope.starts_with(kScriptExportScope) && !b.scope.starts_with("member:ts-")) continue;
            block(1); block(b.scope); block(b.symbol); block(b.declared_name);
        }
        for (const auto& use : input.script) {
            if (use.kind != "forward" && !script_dispatch_metadata(use)) continue;
            block(2); block(use.kind); block(use.module); block(use.name); block(use.selector);
        }
        // A competing declaration, macro or include can invalidate a caller
        // in a different translation unit. Conservatively bind all sites.
        for (const auto& site : input.cpp) {
            block(3); block(site.scope); block(site.name); block(site.kind); block(site.owner);
            block(site.line); block(site.end); block(site.owner_line); block(site.parameters);
        }
        for (const auto& link : input.direct) if (link.kind == "source-include") {
            block(4); block(link.resolved_path);
        }
        block(0);
        if (block.bytes.size() >= 64 * 1024) flush();
    }
    flush();
    return digest(hashes);
}

// Only the suffix appended by the binders is cached. Each owner's raw
// observations, symbol table and other languages are always supplied anew.
template<class Stream, class Links, class References, class Imports>
void binding_fields(Stream& io, const std::string& path, Links& links, References& refs, Imports& imports) {
    // The sealed descriptor owns the path. Do not copy it into every
    // reference or accept a foreign owner from a future binder.
    const auto owner = [&](auto& row) {
        if constexpr (std::is_same_v<Stream, Pack>) {
            if (row.path != path) throw Miss{};
        } else row.path = path;
    };
    io.list(links, [&](auto& r) {
        owner(r);
        if (r.call_resolution != CallResolution::direct || !r.target_class.empty()) throw Miss{};
        io(r.kind); io(r.text); io(r.target); io(r.status); io(r.resolved_path);
        io(r.line); io(r.target_start_line); io(r.target_end_line); io(r.target_range_origin);
        io(r.source_symbol); io(r.source_start_line); io(r.resolution_reason);
    });
    io.list(refs, [&](auto& r) {
        owner(r);
        io(r.scope); io(r.target_symbol); io(r.line); io(r.kind); io(r.source_symbol);
        io(r.source_start_line); io(r.target_class); io(r.member_arity);
        if constexpr (std::is_same_v<Stream, Pack>) io(static_cast<unsigned>(r.call_resolution));
        else {
            const auto route = io.number();
            if (route >= call_resolution_names.size()) throw Miss{};
            r.call_resolution = static_cast<CallResolution>(route);
        }
    });
    io.list(imports, [&](auto& r) {
        owner(r);
        io(r.target); io.list(r.candidates, [&](auto& key) { io(key); }); io(r.line);
    });
}

bool restore_bindings(const std::string& record, const std::string& path, SourceRelationInputs& input) {
    try {
        std::string scratch;
        Unpack data{unpack(record, scratch)};
        SourceRelationInputs extra;
        binding_fields(data, path, extra.direct, extra.references, extra.imports);
        if (!data.bytes.empty()) return false;
        const auto append = [](auto& into, auto& from) {
            into.insert(into.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
        };
        append(input.direct, extra.direct);
        append(input.references, extra.references);
        append(input.imports, extra.imports);
        return true;
    } catch (const Miss&) { return false; }
}
} // namespace

void IncrementalSources::bind(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                              const std::vector<std::string>& configs, std::vector<SourceRelationInputs>& inputs,
                              const std::set<std::string>& partial) {
    if (std::none_of(inputs.begin(), inputs.end(), [](const auto& x) {
            return !x.script.empty() || !x.cpp.empty();
        })) return;
    try { binding_environment = environment_key(paths, indexed, configs, inputs, partial, digest); }
    catch (const Miss&) { binding_environment.clear(); }
    const bool reuse = !binding_environment.empty() && binding_environment == prior_environment;
    struct Pending { std::size_t index, links, refs, imports; File* file; };
    std::vector<Pending> pending;
    std::vector<unsigned char> retained(inputs.size());
    auto left = max_extractions - retained_.load();
    bool need_native = false;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto& input = inputs[i];
        if (input.script.empty() && input.cpp.empty()) continue;
        auto& file = next.at(paths[i]);
        if (reuse && file.extraction) {
            const auto prior = previous.find(paths[i]);
            if (prior != previous.end() && prior->second.extraction == file.extraction &&
                prior->second.bindings && prior->second.bindings->size() <= left &&
                restore_bindings(*prior->second.bindings, paths[i], input)) {
                retained[i] = 1;
                file.bindings = prior->second.bindings;
                left -= file.bindings->size();
                ++reused_bindings;
                continue;
            }
        }
        need_native |= !input.cpp.empty();
        if (!binding_environment.empty() && file.extraction)
            pending.push_back({i, input.direct.size(), input.references.size(), input.imports.size(), &file});
    }
    // Retain all declarations, forwarding edges and metadata through the join.
    bind_script_modules(paths, indexed, configs, inputs, partial, retained);
    if (need_native) bind_cpp_calls(paths, indexed, inputs, retained);
    // Drop traversal inputs retained to resolve other owners before encoding.
    for (auto& input : inputs) {
        std::vector<ScriptUse>().swap(input.script);
        std::vector<CppSite>().swap(input.cpp);
    }
    for (const auto& slot : pending) {
        if (!left) break;
        const auto& input = inputs[slot.index];
        auto links = std::span(input.direct).subspan(slot.links);
        auto refs = std::span(input.references).subspan(slot.refs);
        auto imports = std::span(input.imports).subspan(slot.imports);
        try {
            Pack data;
            binding_fields(data, paths[slot.index], links, refs, imports);
            auto record = compact(std::move(data.bytes));
            if (record.size() > max_file || record.size() > left) continue;
            left -= record.size();
            slot.file->bindings = std::make_shared<const std::string>(std::move(record));
        } catch (const Miss&) { /* Not eligible for optional acceleration. */ }
    }
}
} // namespace shin::context
