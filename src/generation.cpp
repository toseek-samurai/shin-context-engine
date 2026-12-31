#include "validation_generation.h"
#include "generation_admission.h"
#include "context_internal.h"
#include "project_files.h"
#include "source_routing.h"
#include "source_glossary.h"
#include "incremental_sources.h"
#include "document_lifecycle.h"
#include "compact_terms.h"
#include "generated_postings.h"
#include "generated_row_decoder.h"
#include "generated_io.h"
#include "snapshot_verification.h"
#include "source_read.h"
#include <array>
#include <iterator>
#include <span>
#include <utility>

namespace shin::context {

static std::map<std::string, const SourceDoc*> docs_by_id(const std::vector<SourceDoc>& docs) {
    std::map<std::string, const SourceDoc*> result;
    for (const SourceDoc& doc : docs) {
        result[doc.id] = &doc;
    }
    return result;
}

static std::vector<std::string> merged_authority_topics(const SourceDoc& doc, const SectionRow& section) {
    std::vector<std::string> topics = section.topics;
    for (const std::string& topic : doc.topics) {
        append_unique_string(topics, topic);
    }
    return topics;
}

static std::string classify_markdown_authority_section(const SectionRow& section) {
    if (section.row_type != "section") {
        return "";
    }
    const std::string heading = to_lower(section.heading);
    if (contains_any(heading, {"decision", "verdict", "accepted decision", "adr", "resolution"})) {
        return "decision";
    }
    if (contains_any(heading,
                     {"contract", "api contract", "openapi", "asyncapi", "schema", "protocol",
                      "interface contract", "capability contract", "result envelope"})) {
        return "contract";
    }
    if (contains_any(heading,
                     {"runbook", "playbook", "procedure", "rollback", "deployment", "operations",
                      "maintenance", "smoke", "troubleshooting"})) {
        return "runbook";
    }
    return "";
}

static std::string section_authority_row_id(const SourceDoc& doc,
                                     const SectionRow& section,
                                     const std::string& record_type) {
    return doc.id + "-" + record_type + "-" + section.anchor + "-line-" + std::to_string(section.line);
}

static void append_markdown_authority_rows(const std::vector<SourceDoc>& docs,
                                    const std::vector<SectionRow>& sections,
                                    std::vector<DecisionRow>& decisions,
                                    std::vector<TypedReferenceRow>& contracts,
                                    std::vector<TypedReferenceRow>& runbooks) {
    const std::map<std::string, const SourceDoc*> by_id = docs_by_id(docs);
    for (const SectionRow& section : sections) {
        const std::string record_type = classify_markdown_authority_section(section);
        if (record_type.empty()) {
            continue;
        }
        auto doc_it = by_id.find(section.document_id);
        if (doc_it == by_id.end() || doc_it->second == nullptr || doc_it->second->kind != "markdown") {
            continue;
        }
        const SourceDoc& doc = *doc_it->second;
        const std::string title = section.heading;
        const std::string summary = section.preview.empty() ? doc.summary : section.preview;
        const std::string status = section.status;
        const std::string authority_level =
            infer_authority_level(doc.doc_type, record_type, doc.path, status);
        const std::string id = section_authority_row_id(doc, section, record_type);
        if (record_type == "decision") {
            DecisionRow row{id,
                            doc.path,
                            status,
                            doc.area,
                            title,
                            summary,
                            summary,
                            authority_level,
                            merged_authority_topics(doc, section),
                            section.line};
            const EvidenceProvenance provenance = infer_record_evidence_provenance(
                row.path, doc.doc_type, record_type, row.status, row.authority_level, false);
            row.evidence_kind = provenance.evidence_kind;
            row.verification_level = provenance.verification_level;
            decisions.push_back(std::move(row));
        } else {
            std::vector<TypedReferenceRow>& target = record_type == "contract" ? contracts : runbooks;
            TypedReferenceRow row{id,
                                  record_type,
                                  doc.path,
                                  status,
                                  doc.area,
                                  title,
                                  summary,
                                  authority_level,
                                  merged_authority_topics(doc, section),
                                  section.line};
            const EvidenceProvenance provenance = infer_record_evidence_provenance(
                row.path, doc.doc_type, record_type, row.status, row.authority_level, false);
            row.evidence_kind = provenance.evidence_kind;
            row.verification_level = provenance.verification_level;
            target.push_back(std::move(row));
        }
    }
}

static std::vector<DecisionRow> build_decision_rows(const GeneratedRows& generated) {
    std::vector<DecisionRow> rows;
    for (const SourceDoc& doc : generated.docs) {
        if (doc.doc_type == "adr") {
            const std::string status = doc.status;
            DecisionRow row{doc.id,
                            doc.path,
                            status,
                            doc.area,
                            doc.title,
                            doc.summary,
                            doc.summary,
                            fact_authority_level_or_default(
                                doc, "decision", status, ""),
                            doc.topics,
                            first_heading_line(doc.lines)};
            const EvidenceProvenance provenance = infer_record_evidence_provenance(
                row.path, doc.doc_type, "decision", row.status, row.authority_level, false);
            row.evidence_kind = provenance.evidence_kind;
            row.verification_level = provenance.verification_level;
            rows.push_back(std::move(row));
        }
        auto it = generated.facts_by_doc.find(doc.path);
        if (it == generated.facts_by_doc.end()) {
            continue;
        }
        const auto [begin, count] = it->second;
        for (const FactRow& fact : std::span(generated.facts).subspan(begin, count)) {
            if (fact.record_type != "decision") {
                continue;
            }
            DecisionRow row{fact.id,
                            doc.path,
                            fact.status,
                            fact.area,
                            fact.title,
                            fact.summary,
                            fact.summary,
                            fact.authority_level,
                            fact.topics,
                            fact.line};
            row.evidence_kind = fact.evidence_kind;
            row.verification_level = fact.verification_level;
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

static std::vector<TypedReferenceRow> build_typed_reference_rows(const std::vector<SourceDoc>& docs,
                                                          const std::set<std::string>& accepted_doc_types,
                                                          const std::string& output_type) {
    std::vector<TypedReferenceRow> rows;
    for (const SourceDoc& doc : docs) {
        if (accepted_doc_types.find(doc.doc_type) == accepted_doc_types.end()) {
            continue;
        }
        const std::string record_type = output_type.empty() ? doc.doc_type : output_type;
        TypedReferenceRow row{doc.id,
                              record_type,
                              doc.path,
                              doc.status,
                              doc.area,
                              doc.title,
                              doc.summary,
                              fact_authority_level_or_default(
                                  doc, record_type, doc.status, ""),
                              doc.topics,
                              first_heading_line(doc.lines)};
        const EvidenceProvenance provenance = infer_record_evidence_provenance(
            row.path, doc.doc_type, record_type, row.status, row.authority_level, false);
        row.evidence_kind = provenance.evidence_kind;
        row.verification_level = provenance.verification_level;
        rows.push_back(std::move(row));
    }
    return rows;
}

static std::string documents_jsonl(const std::vector<SourceDoc>& docs) {
    std::ostringstream out;
    for (const SourceDoc& doc : docs) {
        out << "{"
            << "\"id\":" << json_string(doc.id)
            << ",\"path\":" << json_string(doc.path)
            << ",\"kind\":" << json_string(doc.kind)
            << ",\"doc_type\":" << json_string(doc.doc_type)
            << ",\"area\":" << json_string(doc.area)
            << ",\"status\":" << json_string(doc.status)
            << ",\"evidence_kind\":" << json_string(doc.evidence_kind)
            << ",\"verification_level\":" << json_string(doc.verification_level)
            << ",\"title\":" << json_string(doc.title)
            << ",\"summary\":" << json_string(doc.summary)
            << ",\"content_hash\":" << json_string(doc.content_hash)
            << ",\"bytes\":" << doc.byte_count
            << ",\"line_count\":" << doc.line_count
            << ",\"heading_count\":" << doc.heading_count
            << ",\"topics\":" << json_string_array(doc.topics)
            << "}\n";
    }
    return std::move(out).str();
}

static std::string decisions_jsonl(const std::vector<DecisionRow>& rows) {
    std::ostringstream out;
    for (const DecisionRow& row : rows) {
        out << "{"
            << "\"id\":" << json_string(row.id)
            << ",\"path\":" << json_string(row.path)
            << ",\"line\":" << row.line
            << ",\"start_line\":" << row.line
            << ",\"end_line\":" << row.line
            << ",\"status\":" << json_string(row.status)
            << ",\"area\":" << json_string(row.area)
            << ",\"title\":" << json_string(row.title)
            << ",\"summary\":" << json_string(row.summary)
            << ",\"decision\":" << json_string(row.decision)
            << ",\"authority_level\":" << json_string(row.authority_level)
            << ",\"evidence_kind\":" << json_string(row.evidence_kind)
            << ",\"verification_level\":" << json_string(row.verification_level)
            << ",\"identifier_terms\":[]"
            << ",\"topics\":" << json_string_array(row.topics)
            << "}\n";
    }
    return std::move(out).str();
}

static std::string typed_references_jsonl(const std::vector<TypedReferenceRow>& rows) {
    std::ostringstream out;
    for (const TypedReferenceRow& row : rows) {
        out << "{"
            << "\"id\":" << json_string(row.id)
            << ",\"type\":" << json_string(row.type)
            << ",\"path\":" << json_string(row.path)
            << ",\"line\":" << row.line
            << ",\"start_line\":" << row.line
            << ",\"end_line\":" << row.line
            << ",\"status\":" << json_string(row.status)
            << ",\"area\":" << json_string(row.area)
            << ",\"title\":" << json_string(row.title)
            << ",\"summary\":" << json_string(row.summary)
            << ",\"authority_level\":" << json_string(row.authority_level)
            << ",\"evidence_kind\":" << json_string(row.evidence_kind)
            << ",\"verification_level\":" << json_string(row.verification_level)
            << ",\"identifier_terms\":[]"
            << ",\"topics\":" << json_string_array(row.topics)
            << "}\n";
    }
    return std::move(out).str();
}

// Avoid repeatedly doubling a multi-megabyte stream while the input rows
// are still live. Hints include common field names and framing. They only
// size the initial allocation; escaping and all output checks stay exact.
template<class Rows, class Estimate>
static std::ostringstream row_stream(const Rows& rows, Estimate estimate) {
    constexpr std::size_t max_hint = 64U * 1024 * 1024;
    std::size_t bytes = 0;
    for (const auto& row : rows) {
        bytes += std::min(max_hint - bytes, estimate(row));
        if (bytes == max_hint) break;
    }
    std::string storage;
    storage.reserve(bytes);
    return std::ostringstream(std::move(storage));
}

static std::string facts_jsonl(std::vector<FactRow> rows, const FactPublicationPlan& plan,
                              bool automatic) {
    auto out = row_stream(rows, [automatic](const FactRow& row) {
        return (automatic ? 232 : 640) + row.path.size() + row.title.size() + row.summary.size() + row.id.size() + row.source.size();
    });
    const auto render = [&](FactRow row) {
        if (automatic && write_compact_fact(out, row)) return;
        out << "{"
            << "\"id\":" << json_string(row.id)
            << ",\"record_type\":" << json_string(row.record_type)
            << ",\"path\":" << json_string(row.path)
            << ",\"line\":" << row.line
            << ",\"start_line\":" << row.start_line
            << ",\"end_line\":" << row.end_line
            << ",\"status\":" << json_string(row.status)
            << ",\"area\":" << json_string(row.area)
            << ",\"title\":" << json_string(row.title)
            << ",\"summary\":" << json_string(row.summary)
            << ",\"source\":" << json_string(row.source)
            << ",\"authority_level\":" << json_string(row.authority_level)
            << ",\"evidence_kind\":" << json_string(row.evidence_kind)
            << ",\"verification_level\":" << json_string(row.verification_level)
            << ",\"identifier_terms\":" << json_string_array(row.identifier_terms);
        if (!row.symbol_name.empty()) out << ",\"symbol_name\":" << json_string(row.symbol_name);
        if (!row.span_hash.empty()) out << ",\"span_hash\":" << json_string(row.span_hash);
        if (!row.range_origin.empty()) out << ",\"range_origin\":" << json_string(row.range_origin);
        out << ",\"topics\":" << json_string_array(row.topics)
            << "}\n";
    };
    if (plan.ranges.empty()) {
        for (auto& row : rows) render(std::move(row));
    } else {
        for (const auto& range : plan.ranges) {
            if (range.prior_bytes) continue;
            const auto start = out.tellp();
            for (auto i = range.begin; i < range.end; ++i) render(std::move(rows[i]));
            range.output().bytes = static_cast<std::size_t>(out.tellp() - start);
        }
    }
    if (!out) throw_index_error("fact-generation-failed", "Cannot render generated facts.");
    // Retained ranges need their byte offsets and the fresh stream only.
    // Drop the last row storage before allocating a contiguous publication.
    if (!plan.old_to_new.empty()) std::vector<FactRow>{}.swap(rows);
    return plan.join(std::move(out).str());
}

static std::string sections_jsonl(const std::vector<SectionRow>& rows) {
    auto out = row_stream(rows, [](const SectionRow& row) {
        return 384 + row.indexed_text.size() + row.heading.size() + row.preview.size() +
               row.path.size() + row.anchor.size() + row.document_id.size();
    });
    for (const SectionRow& row : rows) {
        out << "{"
            << "\"document_id\":" << json_string(row.document_id)
            << ",\"path\":" << json_string(row.path)
            << ",\"status\":" << json_string(row.status)
            << ",\"authority_level\":" << json_string(row.authority_level)
            << ",\"evidence_kind\":" << json_string(row.evidence_kind)
            << ",\"verification_level\":" << json_string(row.verification_level)
            << ",\"line\":" << row.line
            << ",\"start_line\":" << row.start_line
            << ",\"end_line\":" << row.end_line
            << ",\"level\":" << row.level
            << ",\"row_type\":" << json_string(row.row_type)
            << ",\"chunk_index\":" << row.chunk_index
            << ",\"heading\":" << json_string(row.heading)
            << ",\"anchor\":" << json_string(row.anchor)
            << ",\"preview\":" << json_string(row.preview)
            << ",\"indexed_text\":" << json_string(row.indexed_text)
            << ",\"indexed_text_omitted_bytes\":" << row.indexed_text_omitted_bytes
            << ",\"topics\":" << json_string_array(row.topics)
            << "}\n";
    }
    return std::move(out).str();
}

static std::string links_jsonl(const std::vector<LinkRow>& rows, bool automatic) {
    auto out = row_stream(rows, [automatic](const LinkRow& row) {
        return (automatic ? 92 : 192) + row.text.size() + row.path.size() + row.target.size() +
               row.resolved_path.size() + row.source_symbol.size() + row.target_class.size();
    });
    for (const LinkRow& row : rows) {
        if (automatic && write_compact_link(out, row)) continue;
        out << "{"
            << "\"path\":" << json_string(row.path)
            << ",\"line\":" << row.line
            << ",\"kind\":" << json_string(row.kind)
            << ",\"text\":" << json_string(row.text)
            << ",\"target\":" << json_string(row.target)
            << ",\"status\":" << json_string(row.status)
            << ",\"resolved_path\":" << json_string(row.resolved_path);
        if (row.call_resolution != CallResolution::direct)
            out << ",\"call_resolution\":" << json_string(std::string(call_resolution_name(row.call_resolution)));
        if (!row.target_class.empty()) out << ",\"target_class\":" << json_string(row.target_class);
        if (!row.source_symbol.empty())
            out << ",\"source_symbol\":" << json_string(row.source_symbol)
                << ",\"source_start_line\":" << row.source_start_line;
        if (!row.resolution_reason.empty())
            out << ",\"resolution_reason\":" << json_string(row.resolution_reason);
        if (row.target_start_line > 0) {
            out << ",\"target_start_line\":" << row.target_start_line
                << ",\"target_end_line\":" << row.target_end_line
                << ",\"target_range_origin\":" << json_string(row.target_range_origin);
        }
        out << "}\n";
    }
    return std::move(out).str();
}

static std::string topics_jsonl(const Profile& profile, const std::map<std::string, std::set<std::string>>& topic_docs) {
    std::map<std::string, std::string> descriptions;
    for (const TopicRule& rule : profile.topic_rules) {
        descriptions[rule.id] = rule.description;
    }

    std::ostringstream out;
    for (const auto& [topic, docs] : topic_docs) {
        std::vector<std::string> doc_ids(docs.begin(), docs.end());
        out << "{"
            << "\"id\":" << json_string(topic)
            << ",\"description\":" << json_string(descriptions[topic])
            << ",\"document_count\":" << doc_ids.size()
            << ",\"documents\":" << json_string_array(doc_ids)
            << "}\n";
    }
    return std::move(out).str();
}

struct TermPostingWorkerState {
    static constexpr std::size_t keys_per_run = 16384;
    PostingBatches runs;
    GeneratedPostingMap postings;
    static constexpr std::size_t maximum_entries = 1024;
    std::unordered_map<std::string, std::vector<std::string>> text_terms;

    void flush() {
        if (postings.empty()) return;
        runs.emplace_back(postings);
        postings.clear();
    }

    // Each worker visits a whole row before moving to the next, in wire
    // order. The last posting therefore deduplicates terms shared by fields.
    void add(std::string_view text, GeneratedPostingRow row) {
        const auto append = [&](auto&& term) {
            auto& rows = postings[std::forward<decltype(term)>(term)];
            if (rows.empty() || rows.back().index != row.index || rows.back().kind != row.kind)
                rows.push_back(row);
        };
        if (text.size() <= 160) {
            std::string key(text);
            auto it = text_terms.find(key);
            if (it == text_terms.end() && text_terms.size() < maximum_entries)
                it = text_terms.emplace(std::move(key), lexical_match_terms(text, false)).first;
            if (it != text_terms.end()) {
                for (const auto& term : it->second) append(term);
                return;
            }
        }
        for (auto& term : lexical_match_terms(text, false)) append(std::move(term));
    }

    void post(const FactRow& fact, PostingKind kind, int index) {
        for (const auto& field : fact_match_fields(fact))
            if (field.primary) add(field.text, {index, kind});
    }
};

static std::size_t estimate_term_posting_capacity(const GeneratedRows& rows) {
    return std::max<std::size_t>(
        1024,
        rows.sections.size() * 6 + rows.facts.size() * 4 + rows.decisions.size() * 4 +
            rows.contracts.size() * 4 + rows.runbooks.size() * 4);
}

static PostingBatches build_term_postings(const GeneratedRows& rows, BuildPhaseTimings* timings,
                                           const std::vector<int>& fresh_ids, int& posting_workers) {
    constexpr std::size_t kTargetRowsPerWorker = 2048;
    const std::size_t sections_end = rows.sections.size();
    const std::size_t facts_end = sections_end + rows.facts.size();
    const std::size_t decisions_end = facts_end + rows.decisions.size();
    const std::size_t contracts_end = decisions_end + rows.contracts.size();
    const std::size_t total_rows = contracts_end + rows.runbooks.size();
    const unsigned int workers = worker_count_for_items(total_rows, kTargetRowsPerWorker);
    posting_workers = static_cast<int>(workers);
    const std::size_t estimated_capacity = estimate_term_posting_capacity(rows);

    std::vector<TermPostingWorkerState> worker_states(workers);
    for (TermPostingWorkerState& state : worker_states) {
        state.postings.reserve(std::min(estimated_capacity / workers + 1024, state.keys_per_run));
        state.text_terms.reserve(TermPostingWorkerState::maximum_entries);
    }

    // Static row ranges keep posting IDs ordered across the deterministic worker merge.
    parallel_for_worker_indices(total_rows, workers, [&](unsigned int worker, std::size_t index) {
        TermPostingWorkerState& state = worker_states[worker];
        if (index < sections_end) {
            for (const auto& field : section_match_fields(rows.sections[index])) {
                if (field.primary) state.add(field.text, {static_cast<int>(index), PostingKind::section});
            }
        } else if (index < facts_end) {
            const std::size_t row = index - sections_end;
            const int id = fresh_ids.empty() ? static_cast<int>(row) : fresh_ids[row];
            state.post(rows.facts[row], PostingKind::fact, id);
        } else if (index < decisions_end) {
            const std::size_t row = index - facts_end;
            state.post(query_fact_row(rows.decisions[row]), PostingKind::decision, static_cast<int>(row));
        } else if (index < contracts_end) {
            const std::size_t row = index - decisions_end;
            state.post(query_fact_row(rows.contracts[row]), PostingKind::contract, static_cast<int>(row));
        } else {
            const std::size_t row = index - contracts_end;
            state.post(query_fact_row(rows.runbooks[row]), PostingKind::runbook, static_cast<int>(row));
        }
        // Never split a row: fields in one row share the same deduplication state.
        if (state.postings.size() >= state.keys_per_run) state.flush();
    });

    if (timings) timings->peak_rss_bytes["term_worker_maps"] = process_peak_rss_bytes();
    PostingBatches batches;
    batches.reserve(workers);
    for (auto& state : worker_states) {
        state.flush();
        for (auto& run : state.runs) batches.push_back(std::move(run));
    }
    return batches;
}

static std::string row_offsets_tsv(std::string_view jsonl, std::size_t row_count) {
    // The count sizes the buffer only. Derive every offset from the final
    // bytes, including retained ranges and rows without a trailing newline.
    std::string result;
    constexpr std::size_t max_hint = 64U * 1024 * 1024;
    constexpr std::size_t estimated_row_bytes = 20;
    result.reserve(std::min(row_count, max_hint / estimated_row_bytes) * estimated_row_bytes);
    const auto number = [&](std::size_t value, char separator) {
        char digits[std::numeric_limits<std::size_t>::digits10 + 1];
        const auto end = std::to_chars(std::begin(digits), std::end(digits), value).ptr;
        result.append(digits, end);
        result.push_back(separator);
    };
    std::size_t row = 0;
    std::size_t pos = 0;
    while (pos < jsonl.size()) {
        const std::size_t newline = jsonl.find('\n', pos);
        const std::size_t end = newline == std::string::npos ? jsonl.size() : newline + 1;
        number(row++, '\t');
        number(pos, '\t');
        number(end - pos, '\n');
        pos = end;
    }
    return result;
}

static std::map<std::string, int> count_docs_by(const std::vector<SourceDoc>& docs, const std::string& field) {
    std::map<std::string, int> counts;
    for (const SourceDoc& doc : docs) {
        if (field == "kind") {
            ++counts[doc.kind];
        } else if (field == "doc_type") {
            ++counts[doc.doc_type];
        } else if (field == "area") {
            ++counts[doc.area];
        } else if (field == "status") {
            ++counts[doc.status];
        }
    }
    return counts;
}

std::string manifest_profile_config_identity(const Profile& profile) {
    const fs::path config_path(profile.config_source);
    if (config_path.empty()) {
        return "";
    }
    const fs::path filename = config_path.filename();
    const fs::path directory = config_path.parent_path().filename();
    return directory.empty() ? filename.generic_string() : (directory / filename).generic_string();
}

struct ArtifactIntegrity {
    std::string path;
    std::size_t bytes;
    std::string hash;
};

// The in-memory CLI generation keeps parallel hashing. A private stage or
// independent comparison takes each file immediately after its last use.
// Only the ordered integrity records are needed to render the manifest.
class RenderedFiles {
public:
    explicit RenderedFiles(GeneratedOutput& output) : buffered_(&output) {}
    explicit RenderedFiles(GeneratedFileConsumer consume) : consume_(std::move(consume)) {}
    RenderedFiles(ValidationOutput& output, bool incremental) : comparison_(&output), incremental_(incremental) {}

    void add(std::string path, std::string bytes) {
        if (buffered_) {
            buffered_->generated_bytes += static_cast<long long>(bytes.size());
            if (!buffered_->files.emplace(std::move(path), std::move(bytes)).second)
                throw std::logic_error("Duplicate generated artifact");
            return;
        }
        if (std::any_of(records_.begin(), records_.end(), [&](const auto& r) { return r.path == path; }))
            throw std::logic_error("Duplicate streamed artifact");
        const auto size = bytes.size();
        auto hash = comparison_ ? comparison_->append(path, std::move(bytes), incremental_)
                                : hash_snapshot_artifact(bytes, [&] { consume_(path, bytes); });
        records_.push_back({std::move(path), size, std::move(hash)});
    }

    const std::vector<ArtifactIntegrity>& integrity() {
        if (!buffered_) {
            std::ranges::sort(records_, {}, &ArtifactIntegrity::path);
            return records_;
        }
        std::vector<std::string_view> contents;
        std::vector<std::uintmax_t> sizes;
        for (const auto& [path, bytes] : buffered_->files) {
            records_.push_back({path, bytes.size(), {}});
            contents.emplace_back(bytes);
            sizes.push_back(bytes.size());
        }
        hash_snapshot_artifacts(sizes, [&](auto i) { records_[i].hash = fnv1a64(contents[i]); });
        return records_;
    }

private:
    GeneratedOutput* buffered_ = nullptr;
    GeneratedFileConsumer consume_;
    ValidationOutput* comparison_ = nullptr;
    bool incremental_ = false;
    std::vector<ArtifactIntegrity> records_;
};

static std::string manifest_json(const Profile& profile,
                          const std::vector<SourceDoc>& docs,
                          int section_count,
                          int link_count,
                          int topic_count,
                          int term_count,
                          int decision_count,
                          int contract_count,
                          int runbook_count,
                          int fact_count,
                          const SourceFactBuildResult& source_facts,
                          const StructuredDataCounts& structured_data,
                          const std::vector<ArtifactIntegrity>& artifacts, std::size_t glossary_rows,
                          int broken_local_link_count,
                          const Json& document_lifecycle, const Json& project_files) {
    auto out = row_stream(source_facts.sources, [](const SourceFactSource& source) {
        return source.path.size() + source.content_hash.size() + source.status.size() + 96;
    });
    out << "{\n"
        << "  \"schema_version\": \"shin.context.kb-enterprise.v1\",\n"
        << "  \"tool\": \"shin-context\",\n"
        << "  \"generator_version\": " << json_string(kGeneratorVersion) << ",\n"
        << "  \"term_index_format\": \"" << kTermIndexFormat << "\",\n"
        << "  \"generated_at_utc\": \"stable\",\n"
        << "  \"profile\": " << json_string(profile.id) << ",\n"
        << "  \"source\": " << json_string(profile.source_label) << ",\n"
        << "  \"profile_config\": " << json_string(manifest_profile_config_identity(profile)) << ",\n"
        << "  \"profile_config_hash\": " << json_string(profile_config_hash(profile)) << ",\n"
        << "  \"bootstrap_only\": " << (profile.bootstrap_only ? "true" : "false") << ",\n"
        << (project_files.is_null() ? "" : "  \"project_files\": " + project_files.dump() + ",\n")
        << (source_facts.file_routing ? "  \"source_routing\": \"file-vocabulary-v1\",\n" : "")
        << (!glossary_rows ? "" :
            "  \"source_glossary\": " + json_string(std::string(kSourceGlossaryFormat)) + ",\n")
        << "  \"document_lifecycle\": " << document_lifecycle.dump() << ",\n"
        << "  \"required_root_files\": " << json_string_array(profile.root_files) << ",\n"
        << "  \"optional_root_files\": " << json_string_array(profile.optional_root_files) << ",\n"
        << "  \"source_count\": " << docs.size() << ",\n"
        << "  \"source_fact_roots\": " << json_string_array(profile.source_fact_roots) << ",\n"
        << "  \"source_fact_extensions\": " << json_string_array(profile.source_fact_extensions) << ",\n"
        << "  \"source_fact_extractors\": " << json_string_array(profile.source_fact_extractors) << ",\n"
        << "  \"source_fact_attribute_keys\": " << json_string_array(profile.source_fact_attribute_keys) << ",\n"
        << "  \"document_path_policy\": {\"include_prefixes\":"
        << json_string_array(profile.document_include_prefixes)
        << ",\"exclude_prefixes\":" << json_string_array(profile.document_exclude_prefixes) << "},\n"
        << "  \"markdown_chunking\": {\"chunk_lines\":" << profile.markdown_chunk_lines
        << ",\"chunk_min_lines\":" << profile.markdown_chunk_min_lines
        << ",\"chunk_chars\":" << profile.markdown_chunk_chars << "},\n"
        << "  \"source_fact_limits\": {\"max_files\":" << profile.source_fact_max_files
        << ",\"max_file_bytes\":" << profile.source_fact_max_file_bytes << "},\n"
        << "  \"structured_data_limits\": {\"json_key_include_prefixes\":"
        << json_string_array(profile.json_key_include_prefixes)
        << ",\"json_key_max_depth\":" << profile.json_key_max_depth
        << ",\"json_key_max_sections_per_file\":" << profile.json_key_max_sections_per_file
        << ",\"jsonl_max_rows_per_file\":" << profile.jsonl_max_rows_per_file << "},\n"
        << "  \"structured_data_counts\": {\"json_key_candidate_sections\":"
        << structured_data.json_key_candidate_sections
        << ",\"json_key_indexed_sections\":" << structured_data.json_key_indexed_sections
        << ",\"json_key_capped_sections\":" << structured_data.json_key_capped_sections
        << ",\"jsonl_candidate_rows\":" << structured_data.jsonl_candidate_rows
        << ",\"jsonl_indexed_rows\":" << structured_data.jsonl_indexed_rows
        << ",\"jsonl_capped_rows\":" << structured_data.jsonl_capped_rows << "},\n"
        << "  \"source_fact_counts\": {\"candidate_files\":" << source_facts.candidate_file_count
        << ",\"scanned_files\":" << source_facts.scanned_file_count
        << ",\"skipped_large_files\":" << source_facts.skipped_large_file_count
        << ",\"capped_files\":" << source_facts.capped_file_count << "},\n"
        << "  \"source_fact_sources\": [\n";
    for (std::size_t i = 0; i < source_facts.sources.size(); ++i) {
        const SourceFactSource& source = source_facts.sources[i];
        out << "    {\"path\":" << json_string(source.path)
            << ",\"status\":" << json_string(source.status)
            << ",\"content_hash\":" << json_string(source.content_hash)
            << ",\"bytes\":" << source.byte_count;
        if (source_facts.file_routing && source.java_write_keys)
            out << ",\"java_write_keys\":" << source.java_write_keys;
        out << "}";
        if (i + 1 < source_facts.sources.size()) {
            out << ",";
        }
        out << "\n";
    }
    out << "  ],\n"
        << "  \"row_counts\": {\n"
        << "    \"documents\": " << docs.size() << ",\n"
        << "    \"sections\": " << section_count << ",\n"
        << "    \"links\": " << link_count << ",\n"
        << "    \"topics\": " << topic_count << ",\n"
        << "    \"terms\": " << term_count << ",\n"
        << "    \"decisions\": " << decision_count << ",\n"
        << "    \"contracts\": " << contract_count << ",\n"
        << "    \"runbooks\": " << runbook_count << ",\n"
        << "    \"facts\": " << fact_count << "\n"
        << "  },\n"
        << "  \"counts_by_kind\": " << json_int_map(count_docs_by(docs, "kind")) << ",\n"
        << "  \"counts_by_doc_type\": " << json_int_map(count_docs_by(docs, "doc_type")) << ",\n"
        << "  \"counts_by_area\": " << json_int_map(count_docs_by(docs, "area")) << ",\n"
        << "  \"counts_by_status\": " << json_int_map(count_docs_by(docs, "status")) << ",\n"
        << "  \"agent_start_paths\": " << json_string_array(profile.agent_start_paths) << ",\n"
        << "  \"outputs\": [\n"
        << "    {\"name\":\"documents\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/documents.jsonl\",\"rows\":" << docs.size() << "},\n"
        << "    {\"name\":\"document-rows\",\"type\":\"json\",\"path\":\"docs/kb/generated/document-rows.json\",\"rows\":1},\n"
        << "    {\"name\":\"sections\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/sections.jsonl\",\"rows\":" << section_count << "},\n"
        << "    {\"name\":\"sections-index\",\"type\":\"tsv\",\"path\":\"docs/kb/generated/sections.index.tsv\",\"rows\":" << section_count << "},\n"
        << "    {\"name\":\"links\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/links.jsonl\",\"rows\":" << link_count << "},\n"
        << "    {\"name\":\"topics\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/topics.jsonl\",\"rows\":" << topic_count << "},\n"
        << "    {\"name\":\"terms\",\"type\":\"" << kTermIndexFormat << "\",\"path\":\"docs/kb/generated/terms.lex\",\"rows\":" << term_count << "},\n"
        << "    {\"name\":\"decisions\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/decisions.jsonl\",\"rows\":" << decision_count << "},\n"
        << "    {\"name\":\"decisions-index\",\"type\":\"tsv\",\"path\":\"docs/kb/generated/decisions.index.tsv\",\"rows\":" << decision_count << "},\n"
        << "    {\"name\":\"contracts\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/contracts.jsonl\",\"rows\":" << contract_count << "},\n"
        << "    {\"name\":\"contracts-index\",\"type\":\"tsv\",\"path\":\"docs/kb/generated/contracts.index.tsv\",\"rows\":" << contract_count << "},\n"
        << "    {\"name\":\"runbooks\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/runbooks.jsonl\",\"rows\":" << runbook_count << "},\n"
        << "    {\"name\":\"runbooks-index\",\"type\":\"tsv\",\"path\":\"docs/kb/generated/runbooks.index.tsv\",\"rows\":" << runbook_count << "},\n"
        << "    {\"name\":\"facts\",\"type\":\"jsonl\",\"path\":\"docs/kb/generated/facts.jsonl\",\"rows\":" << fact_count << "},\n"
        << "    {\"name\":\"facts-index\",\"type\":\"tsv\",\"path\":\"docs/kb/generated/facts.index.tsv\",\"rows\":" << fact_count << "},\n"
        << (source_facts.file_routing ? "    {\"name\":\"source-routing\",\"type\":\"jsonl\",\"path\":" +
            json_string(std::string(kSourceRoutingFile)) + ",\"rows\":" + std::to_string(source_facts.sources.size()) + "},\n" : "")
        << (!glossary_rows ? "" :
            "    {\"name\":\"source-glossary\",\"type\":\"tsv\",\"path\":" + json_string(std::string(kSourceGlossaryFile)) +
            ",\"rows\":" + std::to_string(glossary_rows) + "},\n")
        << "    {\"name\":\"manifest\",\"type\":\"json\",\"path\":\"docs/kb/generated/manifest.json\",\"rows\":1}\n"
        << "  ],\n"
        << "  \"generated_file_integrity\": {\"algorithm\":\"fnv1a64\",\"files\":[\n";
    std::size_t integrity_index = 0;
    for (const auto& [path, bytes, hash] : artifacts) {
        out << "    {\"path\":" << json_string(path)
            << ",\"bytes\":" << bytes
            << ",\"content_hash\":" << json_string(hash) << "}";
        if (++integrity_index < artifacts.size()) {
            out << ",";
        }
        out << "\n";
    }
    out << "  ]},\n"
        << "  \"sources\": [\n";
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const SourceDoc& doc = docs[i];
        out << "    {\"path\":" << json_string(doc.path)
            << ",\"kind\":" << json_string(doc.kind)
            << ",\"doc_type\":" << json_string(doc.doc_type)
            << ",\"area\":" << json_string(doc.area)
            << ",\"status\":" << json_string(doc.status)
            << ",\"content_hash\":" << json_string(doc.content_hash)
            << ",\"bytes\":" << doc.byte_count
            << ",\"line_count\":" << doc.line_count
            << "}";
        if (i + 1 < docs.size()) {
            out << ",";
        }
        out << "\n";
    }
    out << "  ],\n"
        << "  \"broken_local_link_count\": " << broken_local_link_count << ",\n"
        << "  \"warnings\": [],\n"
        << "  \"errors\": []\n"
        << "}\n";
    return std::move(out).str();
}

static void append_generated_doc_rows(const Profile& profile,
                               const fs::path& root,
                               GeneratedRows& rows,
                               const SourceDoc& doc, const std::set<std::string>& wiki_pages, const ProjectFiles* project,
                               IncrementalSources* reuse) {
    std::vector<SectionRow> doc_sections;
    DocumentFactBuildResult doc_facts;
    if (reuse) reuse->document(profile, doc, doc_sections, doc_facts, rows.structured_data);
    else {
        doc_sections = build_sections(profile, doc, &rows.structured_data);
        doc_facts = build_fact_rows(profile, doc);
    }
    rows.sections.insert(rows.sections.end(), std::make_move_iterator(doc_sections.begin()),
                         std::make_move_iterator(doc_sections.end()));
    std::vector<LinkRow> doc_links = build_links(profile, root, doc, wiki_pages, project);
    rows.links.insert(rows.links.end(), std::make_move_iterator(doc_links.begin()),
                      std::make_move_iterator(doc_links.end()));
    rows.structured_data.jsonl_candidate_rows += doc_facts.candidate_rows;
    rows.structured_data.jsonl_indexed_rows += doc_facts.indexed_rows;
    rows.structured_data.jsonl_capped_rows += doc_facts.capped_rows;
    if (!doc_facts.rows.empty()) {
        // Only the decisions pass needs a second view before sorting. Store
        // offsets so later growth of the combined vector cannot invalidate it.
        rows.facts_by_doc[doc.path] = {rows.facts.size(), doc_facts.rows.size()};
        rows.facts.insert(rows.facts.end(), std::make_move_iterator(doc_facts.rows.begin()),
                          std::make_move_iterator(doc_facts.rows.end()));
    }
    for (const std::string& topic : doc.topics) {
        rows.topic_docs[topic].insert(doc.id);
    }
}

static void append_generated_source_fact_rows(const Profile& profile, const fs::path& root,
                                              GeneratedRows& rows, bool retain_source_rows, const ProjectFiles* project,
                                              IncrementalSources* reuse, BuildPhaseTimings* timings, CandidateReads* candidate) {
    if (project && !retain_source_rows) {
        // The document offsets used by the decisions pass stay unchanged.
        rows.source_facts = build_source_fact_rows(profile, root, project->sources, reuse, std::move(rows.facts),
                                                  rows.links, timings, candidate);
        rows.facts = std::move(rows.source_facts.rows);
    } else {
        rows.source_facts = project ? build_source_fact_rows(profile, root, project->sources, reuse, {}, rows.links, timings)
                                    : build_source_fact_rows(profile, root, enumerate_source_fact_paths(profile, root),
                                                             nullptr, {}, rows.links, timings);
    }
    const auto append = [retain_source_rows](auto& combined, auto& source) {
        if (retain_source_rows) {
            combined.insert(combined.end(), source.begin(), source.end());
        } else if (combined.empty()) {
            combined = std::move(source);
        } else if (combined.size() <= source.capacity() - source.size() && combined.size() < source.size()) {
            // The resolved graph already reserved this prefix. Preserve the
            // exact document-first input order, including ties in the sort.
            source.insert(source.begin(), std::make_move_iterator(combined.begin()),
                          std::make_move_iterator(combined.end()));
            combined = std::move(source);
        } else {
            auto owned = std::move(source);
            combined.insert(combined.end(), std::make_move_iterator(owned.begin()), std::make_move_iterator(owned.end()));
        }
    };
    if (!project || retain_source_rows) append(rows.facts, rows.source_facts.rows);
    append(rows.links, rows.source_facts.relations);
}

static int count_broken_local_links(const std::vector<LinkRow>& links) {
    int count = 0;
    for (const LinkRow& link : links) {
        if (link.status == "broken") {
            ++count;
        }
    }
    return count;
}

static void validate_generated_evidence_provenance(const GeneratedRows& rows) {
    auto require_valid = [](const std::string& path,
                            const std::string& evidence_kind,
                            const std::string& verification_level) {
        if (!evidence_kind_valid(evidence_kind) ||
            !verification_level_valid(verification_level)) {
            throw std::logic_error("Generated row has invalid evidence provenance: " + path);
        }
    };
    for (const SourceDoc& doc : rows.docs) {
        require_valid(doc.path, doc.evidence_kind, doc.verification_level);
    }
    for (const SectionRow& section : rows.sections) {
        require_valid(section.path, section.evidence_kind, section.verification_level);
    }
    for (const FactRow& fact : rows.facts) {
        require_valid(fact.path, fact.evidence_kind, fact.verification_level);
    }
    for (const DecisionRow& decision : rows.decisions) {
        require_valid(decision.path, decision.evidence_kind, decision.verification_level);
    }
    for (const TypedReferenceRow& reference : rows.contracts) {
        require_valid(reference.path, reference.evidence_kind, reference.verification_level);
    }
    for (const TypedReferenceRow& reference : rows.runbooks) {
        require_valid(reference.path, reference.evidence_kind, reference.verification_level);
    }
}

static void sort_generated_rows(GeneratedRows& rows) {
    std::sort(rows.sections.begin(), rows.sections.end(), [](const SectionRow& a, const SectionRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.start_line != b.start_line) {
            return a.start_line < b.start_line;
        }
        if (a.end_line != b.end_line) {
            return a.end_line < b.end_line;
        }
        if (a.row_type != b.row_type) {
            return a.row_type < b.row_type;
        }
        if (a.chunk_index != b.chunk_index) {
            return a.chunk_index < b.chunk_index;
        }
        if (a.anchor != b.anchor) {
            return a.anchor < b.anchor;
        }
        if (a.level != b.level) {
            return a.level < b.level;
        }
        if (a.heading != b.heading) {
            return a.heading < b.heading;
        }
        if (a.preview != b.preview) {
            return a.preview < b.preview;
        }
        if (a.indexed_text != b.indexed_text) {
            return a.indexed_text < b.indexed_text;
        }
        if (a.indexed_text_omitted_bytes != b.indexed_text_omitted_bytes) {
            return a.indexed_text_omitted_bytes < b.indexed_text_omitted_bytes;
        }
        if (a.evidence_kind != b.evidence_kind) {
            return a.evidence_kind < b.evidence_kind;
        }
        if (a.verification_level != b.verification_level) {
            return a.verification_level < b.verification_level;
        }
        return a.topics < b.topics;
    });
    std::sort(rows.links.begin(), rows.links.end(), [](const LinkRow& a, const LinkRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.target != b.target) {
            return a.target < b.target;
        }
        if (a.kind != b.kind) {
            return a.kind < b.kind;
        }
        if (a.text != b.text) {
            return a.text < b.text;
        }
        return std::tie(a.status, a.resolved_path, a.source_symbol, a.source_start_line, a.resolution_reason,
                        a.target_class, a.target_start_line, a.target_end_line, a.call_resolution) <
               std::tie(b.status, b.resolved_path, b.source_symbol, b.source_start_line, b.resolution_reason,
                        b.target_class, b.target_start_line, b.target_end_line, b.call_resolution);
    });
    std::sort(rows.facts.begin(), rows.facts.end(), [](const FactRow& a, const FactRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.id != b.id) {
            return a.id < b.id;
        }
        if (a.record_type != b.record_type) {
            return a.record_type < b.record_type;
        }
        if (a.status != b.status) {
            return a.status < b.status;
        }
        if (a.area != b.area) {
            return a.area < b.area;
        }
        if (a.authority_level != b.authority_level) {
            return a.authority_level < b.authority_level;
        }
        if (a.evidence_kind != b.evidence_kind) {
            return a.evidence_kind < b.evidence_kind;
        }
        if (a.verification_level != b.verification_level) {
            return a.verification_level < b.verification_level;
        }
        if (a.title != b.title) {
            return a.title < b.title;
        }
        if (a.summary != b.summary) {
            return a.summary < b.summary;
        }
        if (a.source != b.source) {
            return a.source < b.source;
        }
        return a.topics < b.topics;
    });
    std::sort(rows.decisions.begin(), rows.decisions.end(), [](const DecisionRow& a, const DecisionRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.id != b.id) {
            return a.id < b.id;
        }
        if (a.status != b.status) {
            return a.status < b.status;
        }
        if (a.authority_level != b.authority_level) {
            return a.authority_level < b.authority_level;
        }
        if (a.evidence_kind != b.evidence_kind) {
            return a.evidence_kind < b.evidence_kind;
        }
        if (a.verification_level != b.verification_level) {
            return a.verification_level < b.verification_level;
        }
        if (a.title != b.title) {
            return a.title < b.title;
        }
        return a.summary < b.summary;
    });
    std::sort(rows.contracts.begin(), rows.contracts.end(), [](const TypedReferenceRow& a, const TypedReferenceRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.id != b.id) {
            return a.id < b.id;
        }
        if (a.type != b.type) {
            return a.type < b.type;
        }
        if (a.status != b.status) {
            return a.status < b.status;
        }
        if (a.area != b.area) {
            return a.area < b.area;
        }
        if (a.authority_level != b.authority_level) {
            return a.authority_level < b.authority_level;
        }
        if (a.evidence_kind != b.evidence_kind) {
            return a.evidence_kind < b.evidence_kind;
        }
        if (a.verification_level != b.verification_level) {
            return a.verification_level < b.verification_level;
        }
        if (a.title != b.title) {
            return a.title < b.title;
        }
        return a.summary < b.summary;
    });
    std::sort(rows.runbooks.begin(), rows.runbooks.end(), [](const TypedReferenceRow& a, const TypedReferenceRow& b) {
        if (a.path != b.path) {
            return a.path < b.path;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        if (a.id != b.id) {
            return a.id < b.id;
        }
        if (a.type != b.type) {
            return a.type < b.type;
        }
        if (a.status != b.status) {
            return a.status < b.status;
        }
        if (a.area != b.area) {
            return a.area < b.area;
        }
        if (a.authority_level != b.authority_level) {
            return a.authority_level < b.authority_level;
        }
        if (a.evidence_kind != b.evidence_kind) {
            return a.evidence_kind < b.evidence_kind;
        }
        if (a.verification_level != b.verification_level) {
            return a.verification_level < b.verification_level;
        }
        if (a.title != b.title) {
            return a.title < b.title;
        }
        return a.summary < b.summary;
    });
}

static GeneratedRows build_generated_rows(const Profile& profile, const fs::path& root,
                                          bool retain_source_rows, BuildPhaseTimings* timings = nullptr,
                                          IncrementalSources* reuse = nullptr, const WorktreeInventory* expected = nullptr,
                                          const CandidateReadProvider& candidate = {}) {
    GeneratedRows rows;
    auto phase_start = SteadyClock::now();
    std::optional<ProjectFiles> project;
    if (profile.automatic_project_files) {
        project = ProjectFiles::scan(profile, root, {}, {}, expected ? ProjectFiles::Scan::verification
                                                                   : ProjectFiles::Scan::reconciliation);
        if (expected) expected->require_selection(project->documents, project->sources, project->exclusions);
        if (reuse) reuse->begin(project->sources);
        rows.project_files = project->summary();
        rows.project_files["git_ignore_directories"] = project->exclusions.directories;
        rows.docs = read_selected_documents(profile, root, project->documents);
    } else {
        rows.docs = read_sources(profile, root);
    }
    if (timings != nullptr) {
        timings->read_sources_ms += elapsed_ms_since(phase_start);
        timings->peak_rss_bytes["read_sources"] = process_peak_rss_bytes();
    }

    phase_start = SteadyClock::now();
    std::set<std::string> wiki_pages;
    const bool wiki_home = std::any_of(rows.docs.begin(), rows.docs.end(), [](const SourceDoc& doc) {
        return doc.path == kRootWikiHome;
    });
    if (profile.include_root_wiki_pages && wiki_home) {
        for (const auto& doc : rows.docs)
            if (profile_selects_root_wiki_page(profile, doc.path))
                wiki_pages.insert(doc.path);
    }
    for (const SourceDoc& doc : rows.docs) {
        append_generated_doc_rows(profile, root, rows, doc, wiki_pages, project ? &*project : nullptr, reuse);
    }
    if (timings != nullptr) {
        timings->document_rows_ms += elapsed_ms_since(phase_start);
        timings->peak_rss_bytes["document_rows"] = process_peak_rss_bytes();
    }

    phase_start = SteadyClock::now();
    auto* reads = project && reuse && !expected && !retain_source_rows && candidate ? candidate() : nullptr;
    append_generated_source_fact_rows(profile, root, rows, retain_source_rows, project ? &*project : nullptr,
                                      reuse, timings, reads);
    if (project) {
        // Documents and lexical source spans must be views of the same bytes.
        auto source = rows.source_facts.sources.begin();
        for (const auto& doc : rows.docs) {
            while (source != rows.source_facts.sources.end() && source->path < doc.path) ++source;
            if (source == rows.source_facts.sources.end() || source->path != doc.path ||
                source->content_hash != doc.content_hash)
                throw_source_changed_during_verification("read-source-content");
        }
        require_project_exclusions(root, project->exclusions);
    }
    if (timings != nullptr) {
        timings->source_facts_ms += elapsed_ms_since(phase_start);
        timings->peak_rss_bytes["source_facts"] = process_peak_rss_bytes();
    }

    phase_start = SteadyClock::now();
    rows.decisions = build_decision_rows(rows);
    rows.facts_by_doc.clear();
    rows.contracts =
        build_typed_reference_rows(rows.docs,
                                   {"contract", "openapi-contract", "asyncapi-contract", "schema", "manifest"},
                                   "contract");
    rows.runbooks = build_typed_reference_rows(rows.docs, {"runbook", "deployment", "operations"}, "runbook");
    append_markdown_authority_rows(rows.docs, rows.sections, rows.decisions, rows.contracts, rows.runbooks);
    rows.document_lifecycle = prepare_document_lifecycle(rows);
    validate_generated_evidence_provenance(rows);
    if (timings != nullptr) {
        timings->authority_rows_ms += elapsed_ms_since(phase_start);
        timings->peak_rss_bytes["authority_rows"] = process_peak_rss_bytes();
    }

    phase_start = SteadyClock::now();
    sort_generated_rows(rows);
    if (timings != nullptr) {
        timings->sort_rows_ms += elapsed_ms_since(phase_start);
        timings->peak_rss_bytes["sort_rows"] = process_peak_rss_bytes();
    }

    phase_start = SteadyClock::now();
    rows.broken_local_link_count = count_broken_local_links(rows.links);
    if (timings != nullptr) {
        timings->final_counts_ms += elapsed_ms_since(phase_start);
    }
    return rows;
}

SourceScanCorpus build_source_scan_corpus(const Profile& profile, const fs::path& root) {
    GeneratedRows rows = build_generated_rows(profile, root, /*retain_source_rows=*/true);
    SourceScanCorpus corpus;
    if (profile.automatic_project_files) corpus.exclusions = ProjectIgnoreBinding::from_summary(rows.project_files);
    corpus.documents = std::move(rows.docs);
    corpus.source_facts = std::move(rows.source_facts);
    corpus.sections = std::move(rows.sections);
    corpus.facts = std::move(rows.facts);
    corpus.facts.reserve(corpus.facts.size() + rows.decisions.size() +
                         rows.contracts.size() + rows.runbooks.size());
    for (const auto& row : rows.decisions) corpus.facts.push_back(query_fact_row(row));
    for (const auto& row : rows.contracts) corpus.facts.push_back(query_fact_row(row));
    for (const auto& row : rows.runbooks) corpus.facts.push_back(query_fact_row(row));
    return corpus;
}

static void render_generated_output(const Profile& profile, GeneratedRows& rows,
                                    BuildPhaseTimings* timings, IncrementalSources* reuse,
                                    GeneratedCounts& generated, RenderedFiles files) {
    const auto indexed = [&](const std::string& name, std::string bytes, std::size_t count) {
        const auto start = timings ? SteadyClock::now() : SteadyClock::time_point{};
        auto offsets = row_offsets_tsv(bytes, count);
        if (timings) timings->row_index_render_ms += elapsed_ms_since(start);
        files.add((kGeneratedDir / (name + ".jsonl")).generic_string(), std::move(bytes));
        files.add((kGeneratedDir / (name + ".index.tsv")).generic_string(), std::move(offsets));
    };
    generated.document_count = static_cast<int>(rows.docs.size());
    generated.section_count = static_cast<int>(rows.sections.size());
    generated.link_count = static_cast<int>(rows.links.size());
    generated.topic_count = static_cast<int>(rows.topic_docs.size());
    auto phase_start = SteadyClock::now();
    auto glossary = source_glossary(rows);
    // The glossary is the final consumer of raw document text and temporary
    // descriptions. Keep the manifest metadata through serialization.
    for (auto& doc : rows.docs) {
        std::string{}.swap(doc.content);
        std::vector<std::string>{}.swap(doc.lines);
    }
    for (auto& file : rows.source_facts.sources) {
        decltype(file.descriptions){}.swap(file.descriptions);
        decltype(file.behaviors){}.swap(file.behaviors);
        decltype(file.method_openings){}.swap(file.method_openings);
        decltype(file.native_bodies){}.swap(file.native_bodies);
    }
    const auto glossary_rows = std::count(glossary.begin(), glossary.end(), '\n');
    if (!glossary.empty()) files.add(std::string(kSourceGlossaryFile), std::move(glossary));
    // The publication no longer needs individual edges after sorting.
    // Release their paths and owner strings before the postings and fact
    // buffers reach their peak. Keep the serialized artifact exactly once.
    auto links = links_jsonl(rows.links, profile.automatic_project_files);
    std::vector<LinkRow>().swap(rows.links);
    files.add((kGeneratedDir / "links.jsonl").generic_string(), std::move(links));
    auto plan = reuse ? reuse->plan_facts(rows.facts) : FactPublicationPlan{};
    generated.fact_count = static_cast<int>(plan.ranges.empty() ? rows.facts.size() : plan.published_rows);
    files.add((kGeneratedDir / "document-rows.json").generic_string(), render_document_row_index(rows, &plan));
    if (timings) timings->json_render_ms += elapsed_ms_since(phase_start);
    phase_start = SteadyClock::now();
    // A batch owns a contiguous row range. Keep the maps stable until the
    // encoder finishes streaming all terms, then release them before JSON.
    auto term_index = [&] {
        auto batches = build_term_postings(rows, timings, plan.fresh_ids, generated.term_posting_workers);
        if (timings != nullptr) timings->term_postings_ms += elapsed_ms_since(phase_start);
        phase_start = SteadyClock::now();
        const TermRowCounts counts{static_cast<std::uint32_t>(rows.sections.size()),
            static_cast<std::uint32_t>(generated.fact_count), static_cast<std::uint32_t>(rows.decisions.size()),
            static_cast<std::uint32_t>(rows.contracts.size()), static_cast<std::uint32_t>(rows.runbooks.size())};
        const bool incremental = reuse && !plan.old_to_new.empty();
        const auto prior = incremental ? reuse->previous_terms() : IncrementalSources::TermView{};
        auto rendered = incremental ?
            merge_generated_terms(prior.bytes, plan.old_to_new, batches, counts, timings) :
            encode_generated_terms(std::move(batches), counts, timings);
        if (incremental) {
            reuse->copied_postings = rendered.copied;
            reuse->remapped_postings = rendered.remapped;
            reuse->retained_term_records = rendered.retained_records;
            reuse->retained_term_bytes = rendered.retained_bytes;
        }
        if (timings != nullptr) {
            timings->term_render_ms += elapsed_ms_since(phase_start);
            timings->peak_rss_bytes["term_render"] = process_peak_rss_bytes();
        }
        return rendered;
    }();

    phase_start = SteadyClock::now();
    const auto index_start_ms = timings ? timings->row_index_render_ms : 0.0;
    generated.term_count = static_cast<int>(term_index.count);
    generated.decision_count = static_cast<int>(rows.decisions.size());
    generated.contract_count = static_cast<int>(rows.contracts.size());
    generated.runbook_count = static_cast<int>(rows.runbooks.size());
    generated.source_fact_candidate_file_count = rows.source_facts.candidate_file_count;
    generated.source_fact_scanned_file_count = rows.source_facts.scanned_file_count;
    generated.source_fact_skipped_large_file_count = rows.source_facts.skipped_large_file_count;
    generated.source_fact_capped_file_count = rows.source_facts.capped_file_count;
    generated.structured_data = rows.structured_data;
    generated.broken_local_link_count = rows.broken_local_link_count;
    auto terms = reuse ? reuse->seal_terms(term_index.bytes) : IncrementalSources::TermSeal{};
    files.add((kGeneratedDir / "terms.lex").generic_string(), std::move(term_index.bytes));
    files.add((kGeneratedDir / "documents.jsonl").generic_string(), documents_jsonl(rows.docs));
    indexed("sections", sections_jsonl(rows.sections), rows.sections.size());
    std::vector<SectionRow>{}.swap(rows.sections);
    files.add((kGeneratedDir / "topics.jsonl").generic_string(), topics_jsonl(profile, rows.topic_docs));
    indexed("decisions", decisions_jsonl(rows.decisions), rows.decisions.size());
    indexed("contracts", typed_references_jsonl(rows.contracts), rows.contracts.size());
    indexed("runbooks", typed_references_jsonl(rows.runbooks), rows.runbooks.size());
    // Consume the vocabulary before joining retained facts. Its per-file
    // strings can otherwise overlap both large lexical artifacts.
    if (rows.source_facts.file_routing) {
        std::string output;
        // The vocabulary and the serialized table coexist during this
        // pass. Avoid retaining a growing series of multi-megabyte buffers.
        std::size_t hint = 0;
        for (const auto& source : rows.source_facts.sources)
            hint += std::min(kSourceIndexBytes - hint,
                source.path.size() + source.content_hash.size() + source.routing_terms.size() + 16);
        output.reserve(hint);
        for (auto& source : rows.source_facts.sources) {
            const auto line = Json::array({source.path, source.content_hash, std::move(source.routing_terms)}).dump();
            if (line.size() + 1 > kSourceIndexBytes - output.size())
                throw_index_error("source-discovery-byte-limit", "The complete file routing table exceeds its byte limit.");
            output += line;
            output.push_back('\n');
        }
        files.add(std::string(kSourceRoutingFile), std::move(output));
    }
    auto fact_bytes = facts_jsonl(std::move(rows.facts), plan, profile.automatic_project_files);
    plan = {};
    if (reuse) reuse->seal_segments(fact_bytes, std::move(terms));
    indexed("facts", std::move(fact_bytes), generated.fact_count);
    if (timings != nullptr) {
        timings->json_render_ms += elapsed_ms_since(phase_start) - (timings->row_index_render_ms - index_start_ms);
    }

    phase_start = SteadyClock::now();
    files.add((kGeneratedDir / "manifest.json").generic_string(),
        manifest_json(profile, rows.docs, generated.section_count, generated.link_count, generated.topic_count,
                      generated.term_count, generated.decision_count, generated.contract_count,
                      generated.runbook_count, generated.fact_count, rows.source_facts, rows.structured_data,
                      files.integrity(), glossary_rows,
                      generated.broken_local_link_count, rows.document_lifecycle, rows.project_files));
    if (timings != nullptr) {
        timings->json_render_ms += elapsed_ms_since(phase_start);
    }
    if (timings) timings->peak_rss_bytes["render_complete"] = process_peak_rss_bytes();
}

static thread_local std::uint64_t generation_executions = 0;

std::uint64_t generation_execution_count() { return generation_executions; }

// A staged update needs both an independent expectation and a live audit.
// Derive both from the same post-build reads, before rendering releases the
// rows. No stamp, digest or body comes from the candidate or its manifest.
ValidationOutput ValidationGeneration::generate_opening(const RuntimeOptions& options, const WorktreeInventory& expected,
                                                       AuditedWorktree& observation) {
    ++generation_executions;
    auto* reuse = options.incremental_sources.get();
    BuildPhaseTimings timings;
    const auto start = SteadyClock::now();
    auto rows = build_generated_rows(options.profile, options.root, false, &timings, reuse, &expected);
    auto& inventory = observation.inventory;
    inventory.exclusions = ProjectIgnoreBinding::from_summary(rows.project_files);
    inventory.source_fact_candidate_files = rows.source_facts.candidate_file_count;
    inventory.source_fact_capped_files = rows.source_facts.capped_file_count;
    for (const auto& file : rows.source_facts.sources) {
        if (!file.has_metadata || file.status != "scanned" || file.byte_count != file.metadata.byte_count)
            throw_source_changed_during_verification("verify-source-metadata");
        inventory.source_facts.emplace_hint(inventory.source_facts.end(), file.path,
            WorktreeSourceState{file.path, file.status, file.content_hash, file.byte_count, file.metadata, true});
    }
    if (inventory.source_fact_capped_files ||
        inventory.source_facts.size() != static_cast<std::size_t>(inventory.source_fact_candidate_files))
        throw_source_changed_during_verification("enumerate-source-entry");
    // build_generated_rows already compared both reads of each document.
    for (const auto& doc : rows.docs) {
        auto state = inventory.source_facts.at(doc.path);
        state.status.clear();
        inventory.documents.emplace_hint(inventory.documents.end(), doc.path, std::move(state));
    }
    observation.audit.scanned_files = inventory.source_facts.size();
    const auto rows_ms = elapsed_ms_since(start);
    const auto fence = SteadyClock::now();
    require_worktree_stable(options, inventory);
    const auto fence_ms = elapsed_ms_since(fence);
    const auto rendering = SteadyClock::now();
    ValidationOutput output;
    render_generated_output(options.profile, rows, nullptr, reuse, output, RenderedFiles(output, reuse != nullptr));
    const auto select_ms = timings.read_sources_ms + timings.document_rows_ms;
    // The per-file interval is nested in row construction. Report disjoint
    // wall times, never the sum of individual readers' running times.
    input_timings_ = {{"input_select_ms", select_ms}, {"input_extract_ms", timings.source_extract_ms},
        {"input_assemble_ms", std::max(0.0, rows_ms - select_ms - timings.source_extract_ms)},
        {"input_fence_ms", fence_ms}, {"input_render_ms", elapsed_ms_since(rendering)}};
    return output;
}

void generate_candidate_files(const Profile& profile, const fs::path& root, IncrementalSources* reuse,
                              const CandidateReadProvider& candidate, const GeneratedFileConsumer& consume) {
    ++generation_executions;
    auto rows = build_generated_rows(profile, root, false, nullptr, reuse, nullptr, candidate);
    GeneratedCounts counts;
    render_generated_output(profile, rows, nullptr, reuse, counts, RenderedFiles(consume));
}

GeneratedOutput generate_outputs(const Profile& profile, const fs::path& root, BuildPhaseTimings* timings,
                                 IncrementalSources* reuse, const CandidateReadProvider& candidate) {
    ++generation_executions;
    const auto total_start = SteadyClock::now();
    auto rows = build_generated_rows(profile, root, /*retain_source_rows=*/false, timings, reuse, nullptr, candidate);
    GeneratedOutput output;
    render_generated_output(profile, rows, timings, reuse, output, RenderedFiles(output));
    if (timings != nullptr) {
        timings->total_generate_ms = elapsed_ms_since(total_start);
    }
    return output;
}

static void write_generated_output_files(const RuntimeOptions& options, const GeneratedOutput& generated) {
    shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, generated.files);
    prepare_freshness_cache(options);
}

static Json generated_counts_json(const GeneratedCounts& generated) {
    return {
        {"documents", generated.document_count},
        {"sections", generated.section_count},
        {"links", generated.link_count},
        {"topics", generated.topic_count},
        {"terms", generated.term_count},
        {"decisions", generated.decision_count},
        {"contracts", generated.contract_count},
        {"runbooks", generated.runbook_count},
        {"facts", generated.fact_count},
        {"json_key_candidate_sections", generated.structured_data.json_key_candidate_sections},
        {"json_key_indexed_sections", generated.structured_data.json_key_indexed_sections},
        {"json_key_capped_sections", generated.structured_data.json_key_capped_sections},
        {"jsonl_candidate_rows", generated.structured_data.jsonl_candidate_rows},
        {"jsonl_indexed_rows", generated.structured_data.jsonl_indexed_rows},
        {"jsonl_capped_rows", generated.structured_data.jsonl_capped_rows},
        {"generated_bytes", generated.generated_bytes}
    };
}

struct GeneratedFileComparison {
    bool equal = true;
    std::uintmax_t bytes = 0;
};

static bool matches_block(std::string_view expected, std::size_t offset, std::string_view block) {
    return offset <= expected.size() && block.size() <= expected.size() - offset &&
           expected.substr(offset, block.size()) == block;
}

static bool matches_block(const ExpectedFile& expected, std::size_t offset, std::string_view block) {
    return expected.matches(offset, block);
}

static GeneratedFileComparison compare_generated_file(const fs::path& path, const auto& expected) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    std::array<char, ExpectedFile::block_size> buffer{};
    GeneratedFileComparison result;
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count && result.equal && !matches_block(expected, result.bytes, {buffer.data(), count}))
            result.equal = false;
        result.bytes += count;
    }
    if (!input.eof() || input.bad()) throw std::runtime_error("Cannot read " + path.string());
    result.equal = result.equal && result.bytes == expected.size();
    return result;
}

bool generated_file_matches(const fs::path& path, std::string_view expected) {
    return compare_generated_file(path, expected).equal;
}

GeneratedDrift compare_generated_files(const RuntimeOptions& options, const ValidationOutput& generated,
                                       std::string* observed_id) {
    enum class Status { equal, missing, stale };
    struct Check {
        const std::string& path;
        const ExpectedFile& bytes;
        Status status = Status::equal;
    };
    std::vector<Check> checks;
    std::vector<std::uintmax_t> sizes;
    checks.reserve(generated.files.size());
    sizes.reserve(generated.files.size());
    for (const auto& [path, expected] : generated.files) {
        checks.push_back({path, expected});
        sizes.push_back(expected.size());
    }
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    if (observed_id) observed_id->clear();
    const auto compare = [&](std::size_t i) {
        auto& [path, expected, status] = checks[i];
        const auto file = options.out_root / path;
        if (!fs::exists(file)) {
            status = Status::missing;
            return;
        }
        const auto size = fs::file_size(file);
        if (observed_id && path == manifest) {
            // This unique entry owns the ID. Even after drift, consume the
            // entire observed stream, including a mismatching tail.
            std::string_view remaining = expected.plain();
            bool equal = size == expected.size();
            const auto actual = stream_snapshot_file(file, size, [&](std::string_view block) {
                if (!equal) return;
                equal = remaining.starts_with(block);
                if (equal) remaining.remove_prefix(block.size());
            });
            *observed_id = actual.content_hash;
            if (!equal || !remaining.empty()) status = Status::stale;
        } else if (size != expected.size() || !compare_generated_file(file, expected).equal) {
            status = Status::stale;
        }
    };
    // Respect a tighter enclosing budget and retain the serial order for
    // standalone commands. Large refresh artifacts can use two streams.
    if (options.validation_generation && options.profile.automatic_project_files) {
        const ScopedWorkerLimit limit(2);
        hash_snapshot_artifacts(sizes, compare);
    } else {
        for (std::size_t i = 0; i < checks.size(); ++i) compare(i);
    }
    GeneratedDrift drift;
    drift.broken_local_links = generated.broken_local_link_count;
    for (const auto& check : checks) {
        if (check.status == Status::missing) drift.missing_files.push_back(check.path);
        if (check.status == Status::stale) drift.stale_files.push_back(check.path);
    }
    return drift;
}

static GeneratedDrift inspect_generated_output_drift(const RuntimeOptions& options, const ValidationOutput& generated) {
    std::set<std::string> expected_files;
    for (const auto& [path, content] : generated.files) {
        (void)content;
        expected_files.insert(path);
    }
    verify_snapshot_filesystem(options.out_root, expected_files);
    return compare_generated_files(options, generated);
}

static void emit_build_result(const RuntimeOptions& options, const GeneratedOutput& generated, bool published) {
    const bool diagnostic_broken_links = options.profile.bootstrap_only;
    const bool broken_links_block = generated.broken_local_link_count > 0 && !diagnostic_broken_links;
    const bool ok = published && !broken_links_block;
    Json result = make_result_document("shin.build.v1", "build", ok);
    result["profile"] = options.profile.id;
    result["root"] = options.root.generic_string();
    result["out_root"] = options.out_root.generic_string();
    result["published"] = published;
    result["local_link_policy"] = diagnostic_broken_links ? "diagnostic" : "reject";
    result["counts"] = generated_counts_json(generated);
    result["issues"] = Json::array();
    if (generated.broken_local_link_count > 0) {
        result["issues"].push_back({
            {"code", "broken-local-links"},
            {"count", generated.broken_local_link_count},
            {"severity", diagnostic_broken_links ? "warning" : "error"},
            {"summary", diagnostic_broken_links
                            ? "Bootstrap output was published with broken local links recorded as diagnostics."
                            : "Generated output was rejected; the previous healthy snapshot remains active."}
        });
    }
    emit_json_document(std::cout, result);
}

static void emit_check_result(const RuntimeOptions& options,
                       const GeneratedCounts& generated,
                       const GeneratedDrift& drift) {
    const bool diagnostic_broken_links = options.profile.bootstrap_only;
    const bool current = drift.current(diagnostic_broken_links);
    Json result = make_result_document("shin.check.v1", "check", current);
    result["profile"] = options.profile.id;
    result["root"] = options.root.generic_string();
    result["out_root"] = options.out_root.generic_string();
    result["current"] = current;
    result["local_link_policy"] = diagnostic_broken_links ? "diagnostic" : "reject";
    result["counts"] = generated_counts_json(generated);
    result["drift"] = {
        {"missing_files", drift.missing_files},
        {"stale_files", drift.stale_files},
        {"broken_local_links", drift.broken_local_links}
    };
    emit_json_document(std::cout, result);
}

int run_build(const RuntimeOptions& options) {
    shin::generated_io::IndexLock writer_lock(options.out_root,
                                               shin::generated_io::LockMode::exclusive,
                                               shin::generated_io::LockTarget::writer);
    shin::generated_io::recover_snapshot(options.out_root, kGeneratedDir);
    GeneratedOutput generated = generate_outputs(options.profile, options.root);
    if (generated.broken_local_link_count > 0 && !options.profile.bootstrap_only) {
        emit_build_result(options, generated, false);
        return 1;
    }
    write_generated_output_files(options, generated);
    emit_build_result(options, generated, true);
    return 0;
}

int run_check(const RuntimeOptions& options) {
    if (shin::generated_io::publication_in_progress(options.out_root)) {
        throw_index_error("publication-incomplete",
                          "Generated snapshot publication is incomplete and requires writer recovery.");
    }
    const auto expected_generation = validation_generated_output(options);
    const auto& generated = *expected_generation;
    const GeneratedDrift drift = inspect_generated_output_drift(options, generated);
    emit_check_result(options, generated, drift);
    return drift.current(options.profile.bootstrap_only) ? 0 : 1;
}

long long file_size_or_zero(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return 0;
    }
    return static_cast<long long>(size);
}

static void emit_vacuum_summary_json(std::ostream& out, const VacuumSummary& summary) {
    out << "{"
        << "\"expected_files\":" << summary.expected_files
        << ",\"existing_files\":" << summary.existing_files
        << ",\"current_files\":" << summary.current_files
        << ",\"missing_files\":" << summary.missing_files
        << ",\"stale_files\":" << summary.stale_files
        << ",\"orphan_files\":" << summary.orphan_files
        << ",\"written_files\":" << summary.written_files
        << ",\"removed_files\":" << summary.removed_files
        << ",\"unchanged_files\":" << summary.unchanged_files
        << ",\"broken_local_links\":" << summary.broken_local_links
        << ",\"changes_needed\":" << (summary.changes_needed ? "true" : "false")
        << ",\"changes_remaining\":" << (summary.changes_remaining ? "true" : "false")
        << "}";
}

static void emit_vacuum_action_json(std::ostream& out, const VacuumAction& action) {
    out << "{"
        << "\"action\":" << json_string(action.action)
        << ",\"path\":" << json_string(action.path)
        << ",\"status\":" << json_string(action.status)
        << ",\"bytes_before\":" << action.bytes_before
        << ",\"bytes_after\":" << action.bytes_after
        << ",\"summary\":" << json_string(action.summary)
        << "}";
}

static std::vector<fs::directory_entry> sorted_generated_dir_entries(const fs::path& generated_root) {
    std::vector<fs::directory_entry> entries;
    std::error_code status_ec;
    const fs::file_status status = fs::symlink_status(generated_root, status_ec);
    if (status_ec || !fs::exists(status)) {
        return entries;
    }
    if (fs::is_symlink(status) || !fs::is_directory(status)) {
        throw std::runtime_error("Generated KB path is not a directory: " + generated_root.string());
    }
    for (const fs::directory_entry& entry : fs::directory_iterator(generated_root)) {
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
        return a.path().generic_string() < b.path().generic_string();
    });
    return entries;
}

static std::string generated_entry_key(const fs::directory_entry& entry) {
    return (kGeneratedDir / entry.path().filename()).generic_string();
}

static VacuumRequest parse_vacuum_request(const std::vector<std::string>& args) {
    VacuumRequest request;
    for (const std::string& arg : args) {
        if (arg == "--apply") {
            request.apply = true;
        } else if (arg == "--strict") {
            request.strict = true;
        } else {
            throw_usage_error("unsupported-option", "vacuum only accepts --apply and --strict.");
        }
    }
    return request;
}

static bool vacuum_can_publish(const VacuumResult& result) {
    return result.request.apply && result.summary.broken_local_links == 0;
}

static void write_missing_generated_file(VacuumResult& result,
                                  const std::string& path,
                                  long long expected_size) {
    ++result.summary.missing_files;
    result.summary.changes_needed = true;
    if (vacuum_can_publish(result)) {
        ++result.summary.written_files;
        result.actions.push_back({"write", path, "written", "Generated file was missing and has been written.",
                                  0, expected_size});
    } else {
        result.actions.push_back({"write", path, "planned", "Generated file is missing.", 0, expected_size});
    }
}

static void replace_symlink_generated_file(VacuumResult& result,
                                    const std::string& path,
                                    long long expected_size,
                                    const fs::path& full_path) {
    ++result.summary.stale_files;
    result.summary.changes_needed = true;
    const long long before_size = file_size_or_zero(full_path);
    if (vacuum_can_publish(result)) {
        ++result.summary.written_files;
        result.actions.push_back({"replace", path, "written",
                                  "Generated path was a symlink and has been replaced with a regular file.",
                                  before_size, expected_size});
    } else {
        result.actions.push_back({"replace", path, "planned",
                                  "Generated path is a symlink and must be replaced with a regular file.",
                                  before_size, expected_size});
    }
}

static void replace_non_regular_generated_entry(VacuumResult& result,
                                         const std::string& path,
                                         const fs::path& full_path,
                                         long long expected_size) {
    ++result.summary.stale_files;
    result.summary.changes_needed = true;
    const long long before_size = file_size_or_zero(full_path);
    if (vacuum_can_publish(result)) {
        ++result.summary.written_files;
        result.actions.push_back({"replace", path, "written",
                                  "Non-regular generated entry was replaced by the canonical snapshot.",
                                  before_size, expected_size});
    } else {
        result.actions.push_back({"replace", path, "planned",
                                  "Non-regular generated entry must be replaced by the canonical snapshot.",
                                  before_size, expected_size});
    }
}

static void rewrite_stale_generated_file(VacuumResult& result,
                                  const std::string& path,
                                  long long expected_size,
                                  long long actual_size) {
    ++result.summary.stale_files;
    result.summary.changes_needed = true;
    if (vacuum_can_publish(result)) {
        ++result.summary.written_files;
        result.actions.push_back({"rewrite", path, "written", "Generated file was stale and has been rewritten.",
                                  actual_size, expected_size});
    } else {
        result.actions.push_back({"rewrite", path, "planned", "Generated file is stale.",
                                  actual_size, expected_size});
    }
}

static void inspect_expected_generated_file(const RuntimeOptions& options,
                                     VacuumResult& result,
                                     const std::string& path,
                                     const auto& expected) {
    const fs::path full_path = options.out_root / path;
    const long long expected_size = static_cast<long long>(expected.size());
    std::error_code status_ec;
    const fs::file_status link_status = fs::symlink_status(full_path, status_ec);
    const bool path_exists = !status_ec && fs::exists(link_status);
    if (!path_exists) {
        write_missing_generated_file(result, path, expected_size);
        return;
    }
    if (fs::is_symlink(link_status)) {
        replace_symlink_generated_file(result, path, expected_size, full_path);
        return;
    }
    if (!fs::is_regular_file(link_status)) {
        replace_non_regular_generated_entry(result, path, full_path, expected_size);
        return;
    }
    const auto comparison = compare_generated_file(full_path, expected);
    if (!comparison.equal) {
        rewrite_stale_generated_file(result, path, expected_size, static_cast<long long>(comparison.bytes));
        return;
    }
    ++result.summary.current_files;
    ++result.summary.unchanged_files;
    result.actions.push_back({"keep", path, "unchanged", "Generated file already matches canonical output.",
                              expected_size, expected_size});
}

static std::set<std::string> inspect_expected_generated_files(const RuntimeOptions& options,
                                                       VacuumResult& result,
                                                       const auto& generated) {
    std::set<std::string> expected_paths;
    for (const auto& [path, expected] : generated.files) {
        expected_paths.insert(path);
        inspect_expected_generated_file(options, result, path, expected);
    }
    return expected_paths;
}

static void inspect_orphan_generated_entry(VacuumResult& result,
                                    const fs::directory_entry& entry,
                                    const std::set<std::string>& expected_paths) {
    const std::string key = generated_entry_key(entry);
    if (expected_paths.find(key) != expected_paths.end()) {
        if (entry.is_regular_file()) {
            ++result.summary.existing_files;
        }
        return;
    }
    ++result.summary.existing_files;
    ++result.summary.orphan_files;
    result.summary.changes_needed = true;
    const long long size = file_size_or_zero(entry.path());
    if (vacuum_can_publish(result)) {
        ++result.summary.removed_files;
        result.actions.push_back({"remove", key, "removed",
                                  "Orphan generated entry was removed by the canonical snapshot.", size, 0});
    } else {
        result.actions.push_back({"remove", key, "planned",
                                  "Orphan generated entry is not part of the canonical snapshot.", size, 0});
    }
}

static void inspect_orphan_generated_entries(VacuumResult& result, const std::set<std::string>& expected_paths) {
    for (const fs::directory_entry& entry : sorted_generated_dir_entries(result.generated_root)) {
        inspect_orphan_generated_entry(result, entry, expected_paths);
    }
}

static VacuumResult inspect_generated_vacuum(const RuntimeOptions& options,
                                      const VacuumRequest& request,
                                      const auto& generated) {
    VacuumResult result;
    result.request = request;
    result.generated_root = options.out_root / kGeneratedDir;
    result.summary.expected_files = static_cast<int>(generated.files.size());
    result.summary.broken_local_links = generated.broken_local_link_count;
    const std::set<std::string> expected_paths = inspect_expected_generated_files(options, result, generated);
    inspect_orphan_generated_entries(result, expected_paths);
    result.summary.changes_remaining = result.summary.changes_needed && !vacuum_can_publish(result);
    return result;
}

static bool vacuum_result_ok(const VacuumResult& result) {
    return !result.summary.changes_remaining && result.summary.broken_local_links == 0;
}

VacuumAssessment inspect_generated_kb_vacuum(const RuntimeOptions& options) {
    if (shin::generated_io::publication_in_progress(options.out_root)) {
        throw_index_error("publication-incomplete",
                          "Generated snapshot publication is incomplete and requires writer recovery.");
    }
    const GeneratedOutput generated = generate_outputs(options.profile, options.root);
    const VacuumResult vacuum = inspect_generated_vacuum(options, {false, true}, generated);
    const auto manifest = generated.files.find((kGeneratedDir / "manifest.json").generic_string());
    if (manifest == generated.files.end()) {
        throw std::runtime_error("Canonical generated output is missing manifest.json.");
    }
    return {vacuum.summary, fnv1a64(manifest->second)};
}

static void emit_vacuum_result_json(const RuntimeOptions& options, const VacuumResult& result) {
    const bool ok = vacuum_result_ok(result);
    std::cout << "{\n"
              << "  \"schema_version\": \"shin.vacuum.v1\",\n"
              << "  \"tool\": \"shin-context\",\n"
              << "  \"command\": \"vacuum\",\n"
              << "  \"profile\": " << json_string(options.profile.id) << ",\n"
              << "  \"root\": " << json_string(options.root.generic_string()) << ",\n"
              << "  \"out_root\": " << json_string(options.out_root.generic_string()) << ",\n"
              << "  \"generated_root\": " << json_string(result.generated_root.generic_string()) << ",\n"
              << "  \"apply\": " << (result.request.apply ? "true" : "false") << ",\n"
              << "  \"strict\": " << (result.request.strict ? "true" : "false") << ",\n"
              << "  \"ok\": " << (ok ? "true" : "false") << ",\n"
              << "  \"summary\": ";
    emit_vacuum_summary_json(std::cout, result.summary);
    std::cout << ",\n"
              << "  \"actions\": [\n";
    for (std::size_t i = 0; i < result.actions.size(); ++i) {
        std::cout << "    ";
        emit_vacuum_action_json(std::cout, result.actions[i]);
        if (i + 1 < result.actions.size()) {
            std::cout << ",";
        }
        std::cout << "\n";
    }
    std::cout << "  ]\n"
              << "}\n";
}

int run_vacuum(const RuntimeOptions& options, const std::vector<std::string>& args) {
    const VacuumRequest request = parse_vacuum_request(args);
    std::unique_ptr<shin::generated_io::IndexLock> writer_lock;
    if (request.apply) {
        writer_lock = std::make_unique<shin::generated_io::IndexLock>(
            options.out_root,
            shin::generated_io::LockMode::exclusive,
            shin::generated_io::LockTarget::writer);
        shin::generated_io::recover_snapshot(options.out_root, kGeneratedDir);
    }
    VacuumResult result;
    if (request.apply) {
        const auto generated = generate_outputs(options.profile, options.root);
        result = inspect_generated_vacuum(options, request, generated);
        if (vacuum_can_publish(result) && result.summary.changes_needed)
            write_generated_output_files(options, generated);
    } else result = inspect_generated_vacuum(options, request, *validation_generated_output(options));
    emit_vacuum_result_json(options, result);
    const bool strict_failure = result.request.strict && !vacuum_result_ok(result);
    return strict_failure ? 1 : 0;
}

} // namespace shin::context
