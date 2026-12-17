#include "source_discovery.h"
#include "context_internal.h"
#include "project_files.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "source_read.h"
#include "source_routing.h"
#include "source_syntax.h"
#include "source_cache.h"
#include "source_cache_sqlite.h"
#include "incremental_index.h"
#include <cstring>
#include "source_context.h"
#include "source_query_terms.h"
#include "source_relations.h"
#include "generation_admission.h"

#include <sqlite3.h>
#include <mutex>

namespace shin::context {
Json source_discovery_scope(const Profile& profile) {
    Json result = {{"schema_version", "shin.source-scope.v1"},
        {"selection", profile.automatic_project_files ? "automatic-project-text" : "profile-roots-and-extension-allowlist"},
        {"representation", "syntax-or-bounded-text-fallback"},
        {"whole_project_coverage", false}, {"compiler_semantics", false},
        {"max_files", profile.source_fact_max_files}, {"max_file_bytes", profile.source_fact_max_file_bytes},
        {"notice", profile.automatic_project_files
            ? "Source search covers eligible project text, including files without extensions. Project exclusions, safety checks and resource limits apply."
            : "Source search covers selected profile roots and extensions; exclusions, safety checks and limits still apply. Other files require a direct reader. Text fallback does not evaluate CSS cascade or render templates."}};
    const auto bounded = [&](const auto& values, const char* key, std::size_t count, std::size_t bytes) {
        Json items = Json::array();
        std::size_t used = 2;
        for (const auto& value : values) {
            if (items.size() == count || value.size() > 256) continue;
            const auto encoded = Json(value).dump().size() + 1;
            if (encoded > bytes - used) continue;
            used += encoded;
            items.push_back(value);
        }
        result[key] = std::move(items);
        result[std::string("omitted_") + key] = values.size() - result.at(key).size();
    };
    bounded(profile.source_fact_roots, "roots", 16, 1024);
    if (profile.automatic_project_files) {
        result["extensions"] = Json::array();
        result["omitted_extensions"] = 0;
    } else bounded(profile.source_fact_extensions, "extensions", 64, 2048);
    return result;
}

namespace {
constexpr std::size_t kFileBytes = 1024 * 1024;
constexpr std::size_t kSourceBytes = kSourceIndexBytes;
constexpr std::size_t kRows = kSourceIndexRows;
constexpr std::size_t kFileWindow = 16;
constexpr std::size_t kQueryTokens = 64;
constexpr std::size_t kExpandedTerms = 256;
constexpr std::size_t kSourceCandidates = 8;
constexpr std::size_t kOperationWindow = 160;
std::size_t source_file_budget(const RuntimeOptions& options) {
    const auto reviewed = options.profile.source_fact_max_file_bytes > 0 ?
        static_cast<std::size_t>(options.profile.source_fact_max_file_bytes) : kFileBytes;
    return std::min<std::size_t>(reviewed, 2U * 1024U * 1024U);
}
constexpr const char* kQueryVocabulary =
    "CREATE VIRTUAL TABLE temp.query_text USING fts5(body, tokenize='unicode61');"
    "CREATE VIRTUAL TABLE temp.query_vocab USING fts5vocab(query_text, 'row');";
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

void require(bool condition, const char* code) {
    if (!condition) throw CliError(code, "source-discovery", "Source discovery refused incomplete or over-budget input.",
                                   1, false, "Check the explicit source profile and discovery limits.");
}

Statement prepare(sqlite3* database, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(database, sql, -1, &raw, nullptr);
    Statement result(raw, sqlite3_finalize);
    require(rc == SQLITE_OK, "source-discovery-sql");
    return result;
}

[[noreturn]] void discovery_timeout(const char* stage) {
    throw CliError("source-discovery-timeout", "source-discovery",
                   std::string("Source discovery exceeded its time limit during ") + stage + ".",
                   1, false, "Check system load and retry the operation.");
}

void execute(sqlite3* database, const char* sql) {
    const auto rc = sqlite3_exec(database, sql, nullptr, nullptr, nullptr);
    // The only interrupt source on these private handles is the deadline
    // progress handler, including during the FTS integrity check.
    if (rc == SQLITE_INTERRUPT) discovery_timeout("SQLite execution");
    require(rc == SQLITE_OK, "source-discovery-sql");
}

void bind_text(Statement& statement, int column, const std::string& value) {
    require(sqlite3_bind_text(statement.get(), column, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK,
            "source-discovery-sql");
}

std::string column_text(sqlite3_stmt* statement, int column) {
    const auto* data = sqlite3_column_text(statement, column);
    return data ? std::string(reinterpret_cast<const char*>(data), static_cast<std::size_t>(sqlite3_column_bytes(statement, column))) : "";
}

Json rank_source_fragments(sqlite3* db, const std::string& table, const std::string& expression,
                           bool distinct_paths_first, const auto& locate, bool workspace_configuration,
                           const SourceOperationQuery* operation, const SourcePreference& preference, Json ranked) {
    const auto sql = "SELECT rowid,bm25(" + table + ") AS score FROM " + table +
        " WHERE " + table + " MATCH ? ORDER BY " + (workspace_configuration ? "configuration_rank," : "") + "score,rowid";
    auto search = prepare(db, sql.c_str());
    // Access bodies by row ID so sorting FTS hits never buffers source text.
    auto projection = operation ? prepare(db, ("SELECT body FROM " + table + " WHERE rowid=?").c_str())
                                : Statement(nullptr, sqlite3_finalize);
    bind_text(search, 1, expression);
    std::map<std::string, std::size_t> per_path;
    std::map<std::string, Json> operation_fragments;
    // A verified declaration replaces lexical excerpts from the same owner.
    for (const auto& row : ranked) per_path[row.at("path").get<std::string>()] = 2;
    // Look beyond the first eight locators for an explicitly requested file
    // type. This metadata-only pass does not enlarge the verification budget.
    const auto shortlist = preference.prefers_files() ? kSourceCandidates * 4 : kSourceCandidates;
    std::vector<Json> deferred;
    std::size_t inspected = 0;
    int rc;
    while ((rc = sqlite3_step(search.get())) == SQLITE_ROW) {
        if (inspected >= kOperationWindow && ranked.size() >= kSourceCandidates) break;
        const auto id = sqlite3_column_int64(search.get(), 0);
        Json candidate = locate(id);
        const auto& path = candidate.at("path").get_ref<const std::string&>();
        candidate["bm25"] = sqlite3_column_double(search.get(), 1);
        ++inspected;
        const bool selecting_paths = ranked.size() < shortlist;
        if (operation && inspected <= kOperationWindow && (selecting_paths || per_path.contains(path)) &&
            !operation_fragments.contains(path)) {
            require(sqlite3_bind_int64(projection.get(), 1, id) == SQLITE_OK && sqlite3_step(projection.get()) == SQLITE_ROW,
                    "source-discovery-row-binding");
            const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(projection.get(), 0));
            require(bytes != nullptr, "source-discovery-row-binding");
            const std::string_view indexed(bytes, static_cast<std::size_t>(sqlite3_column_bytes(projection.get(), 0)));
            const auto begin = candidate.at("byte_start").get<std::size_t>();
            const auto end = candidate.at("byte_end").get<std::size_t>();
            require(indexed.starts_with(path) && indexed.size() > path.size() && indexed[path.size()] == '\n' &&
                begin < end && end - begin <= indexed.size() - path.size() - 1, "source-discovery-row-binding");
            const auto text = indexed.substr(path.size() + 1, end - begin);
            if (source_fragment_matches_operation(*operation, text)) operation_fragments.emplace(path, candidate);
            require(sqlite3_reset(projection.get()) == SQLITE_OK, "source-discovery-sql");
        }
        if (!selecting_paths) continue;
        const auto occurrence = ++per_path[path];
        if (occurrence > 2) continue;
        if (distinct_paths_first && occurrence == 2) deferred.push_back(std::move(candidate));
        else ranked.push_back(std::move(candidate));
        if (!operation && ranked.size() == shortlist) break;
    }
    require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    for (auto& candidate : deferred) {
        if (ranked.size() >= kSourceCandidates) break;
        ranked.push_back(std::move(candidate));
    }
    if (preference.prefers_files()) {
        std::stable_partition(ranked.begin(), ranked.end(), [&](const Json& row) {
            return preference.prefers_path(row.at("path").get_ref<const std::string&>());
        });
        if (ranked.size() > kSourceCandidates) ranked.erase(ranked.begin() + kSourceCandidates, ranked.end());
    }
    if (operation_fragments.empty()) return ranked;
    // Keep the lexical file shortlist. Give each file's matching operation
    // the first opportunity to fit in the source-response budget.
    Json preferred = Json::array(), remainder = Json::array();
    for (auto& candidate : ranked) {
        const auto& path = candidate.at("path").get_ref<const std::string&>();
        if (auto replacement = operation_fragments.extract(path); !replacement.empty())
            preferred.push_back(std::move(replacement.mapped()));
        else remainder.push_back(std::move(candidate));
    }
    for (auto& candidate : remainder) {
        const auto duplicate = std::any_of(preferred.begin(), preferred.end(), [&](const Json& row) {
            return row.at("path") == candidate.at("path") && row.at("byte_start") == candidate.at("byte_start");
        });
        if (!duplicate) preferred.push_back(std::move(candidate));
    }
    return preferred;
}

void validate_queries(const std::vector<std::string>& queries) {
    require(!queries.empty() && queries.size() <= 32, "source-discovery-query-limit");
    for (const auto& query : queries)
        require(!query.empty() && query.size() <= 4096 && query.find('\0') == std::string::npos,
                "source-discovery-query-limit");
}

struct SourceQuery {
    std::vector<std::string> terms;
    bool distinct_paths_first;
    std::optional<std::vector<std::string>> incoming_terms;
    bool workspace_configuration;
    std::optional<SourceOperationQuery> operation;
    SourceFocus focus;
};

struct FileRefinementWork {
    std::size_t bytes = 0, chunks = 0, projected = 0;
    std::map<std::string, FileMetadata> observed;
};

struct IndexedFragment {
    const std::string* path;
    SyntaxChunk chunk;
    std::size_t first_line, last_line;
    std::string span_hash;

    Json locator(const std::string& source_hash) const {
        return {{"path", *path}, {"source_content_hash", source_hash}, {"span_hash", span_hash},
                {"byte_start", chunk.begin}, {"byte_end", chunk.end}, {"start_line", first_line}, {"end_line", last_line},
                {"range_origin", chunk.fallback ? "bounded-text-fallback" : "syntax-partition"}};
    }
};

IndexedFragment index_fragment(const std::string& path, SyntaxChunk chunk,
                               const std::vector<std::size_t>& offsets, std::string_view text) {
    const auto line_at = [&](std::size_t offset) {
        return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), offset) - offsets.begin());
    };
    return {&path, chunk, line_at(chunk.begin), line_at(chunk.end - 1), fnv1a64(text)};
}

// Start at the declaration rather than a partition that may end at
// its signature. Only whole lines of the verified, masked projection
// participate. Fall back to ordinary search for an oversized signature.
void append_declaration(Json& rows, const DeclarationTarget& target, const std::string& content,
                        const std::vector<std::size_t>& offsets, const std::string& hash) {
    if (target.line < 1 || target.end_line < target.line ||
        static_cast<std::size_t>(target.end_line) > offsets.size()) return;
    const auto first = static_cast<std::size_t>(target.line - 1);
    const auto last = std::min(first + 24, static_cast<std::size_t>(target.end_line));
    const auto begin = offsets[first];
    auto end = begin;
    for (auto line = first + 1; line <= last; ++line) {
        const auto next = line < offsets.size() ? offsets[line] : content.size();
        if (next - begin > 640) break;
        end = next;
    }
    const auto text = std::string_view(content).substr(begin, end - begin);
    if (!mentions_identifier(text, target.symbol)) return;
    auto row = index_fragment(target.path, {begin, end}, offsets, text).locator(hash);
    const bool value = target.usage == UsageKind::function_value, call = target.usage == UsageKind::call;
    row["range_origin"] = value ? "function-value-declaration-window" :
        call ? "call-declaration-window" : "jsx-declaration-window";
    row["target_symbol"] = target.symbol;
    if (target.usage == UsageKind::shared_jsx) row["cross_file_only"] = true;
    row[value ? "function_value_files" : call ? "caller_files" : "jsx_consumer_files"] = target.consumers;
    row[value ? "function_value_sites" : call ? "call_sites" : "jsx_reference_sites"] = target.sites;
    rows.push_back(std::move(row));
}

class FragmentTransaction {
public:
    explicit FragmentTransaction(sqlite3* db) : db_(db) { execute(db_, "BEGIN"); }
    ~FragmentTransaction() { if (db_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    void commit() { execute(db_, "COMMIT"); db_ = nullptr; }
private:
    sqlite3* db_;
};

SourceQuery prepare_source_query(sqlite3* db, const std::string& query) {
    execute(db, "DELETE FROM query_text;");
    auto input = prepare(db, "INSERT INTO query_text(body) VALUES (?)");
    bind_text(input, 1, query);
    require(sqlite3_step(input.get()) == SQLITE_DONE, "source-discovery-sql");
    auto vocabulary = prepare(db, "SELECT term FROM query_vocab ORDER BY term");
    std::vector<std::string> tokens;
    int rc;
    while ((rc = sqlite3_step(vocabulary.get())) == SQLITE_ROW) {
        if (tokens.size() == kQueryTokens)
            throw CliError("source-discovery-token-limit", "source-discovery",
                           "Query exceeds " + std::to_string(kQueryTokens) + " distinct search terms.",
                           1, false, "Split the question or keep the most relevant names and identifiers.");
        tokens.push_back(column_text(vocabulary.get(), 0));
    }
    require(rc == SQLITE_DONE, "source-discovery-sql");
    auto terms = source_query_terms(tokens);
    if (terms.size() > kExpandedTerms)
        throw CliError("source-discovery-token-limit", "source-discovery",
                       "Query exceeds " + std::to_string(kExpandedTerms) + " terms after expansion.",
                       1, false, "Split the question or keep the most relevant names and identifiers.");
    const bool distinct_paths_first = source_query_distinct_paths_first(tokens);
    const bool workspace_configuration = source_query_workspace_configuration(tokens);
    auto incoming = source_query_incoming_references(tokens)
        ? std::make_optional(std::move(tokens)) : std::nullopt;
    auto operation = distinct_paths_first && !workspace_configuration && !incoming ? source_operation_query(tokens) : std::nullopt;
    const auto focus = workspace_configuration || operation ? SourceFocus::lexical :
        source_query_focus(query, terms, incoming.has_value());
    return {std::move(terms), distinct_paths_first, std::move(incoming), workspace_configuration, std::move(operation), focus};
}
}  // namespace

void validate_source_discovery_query_budget(const std::string& query) {
    // Native RPC has already checked the frame's size and NUL bound. Keep
    // empty-query handling with the document query parser.
    if (query.empty()) return;
    validate_queries({query});
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open_v2(":memory:", &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    Database db(raw, sqlite3_close);
    require(opened == SQLITE_OK, "source-discovery-sql");
    execute(db.get(), "PRAGMA temp_store=MEMORY;");
    execute(db.get(), kQueryVocabulary);
    (void)prepare_source_query(db.get(), query);
}

struct SourceDiscoveryIndex::Impl {
    Impl(RuntimeOptions value, const fs::path& cache_directory, const GenerationAdmission* preparation_admission);
    Json query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
               std::optional<SourceContextScope> scope = {}, bool at_snapshot = false);
    void persist_published_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
                                 PublicationObservation* closing_read = nullptr);
    void persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits);
    void persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
                               const std::function<void()>& verify_before, const std::function<void()>& verify_after);
    void require_snapshot_binding(const RuntimeOptions& destination, const VerifiedSnapshot& snapshot) const;
    Json preparation_metrics() const;
    void configure(sqlite3* db);
    void build_file_routes(sqlite3* raw);
    void build_source_chunks(sqlite3* raw);
    void build_index(sqlite3* raw, bool update);
    bool retain_file(IncrementalSources::File* file, const std::string& path);
    bool incremental = false, partitioned = false;
    std::vector<std::int64_t> row_ids;
    bool known_row(std::int64_t id) const {
        return id > 0 && (partitioned ? std::binary_search(row_ids.begin(), row_ids.end(), id)
                                      : static_cast<std::size_t>(id) <= chunks);
    }
    std::size_t reused_files = 0, reused_chunks = 0;
    Json refine_file_routes(sqlite3* raw, const std::string& expression, const std::string& fragment_expression,
                            bool distinct_paths_first, bool workspace_configuration, const SourceOperationQuery* operation,
                            const SourcePreference& preference, FileRefinementWork& work, Json& coverage);
    bool restore(const SourceCache& cache, const Json& binding, const Json& schema,
                 const std::map<std::string, std::string>& sources);
    void persist(SourceCache& cache, const Json& binding);
    IndexFreshness validate_current(const GenerationAdmission* preparation_admission = nullptr);
    void check_time(const char* stage = "source search") const {
        if (SteadyClock::now() >= deadline) discovery_timeout(stage);
    }
    void check_profile() const {
        require_project_exclusions(options.root, exclusions);
        if (!options.profile.config_source.empty()) {
            const auto path = fs::absolute(options.profile.config_source).lexically_normal();
            (void)read_bound_source(path.parent_path(), path.filename().generic_string(), profile_hash, kFileBytes);
        }
    }

    RuntimeOptions options;
    std::string profile_hash;
    ProjectIgnoreBinding exclusions;
    bool file_routing = false;
    std::map<std::string, std::size_t> routed_sizes;
    std::size_t manifest_redacted_files = 0;
    std::uintmax_t selected_source_bytes = 0;
    std::string snapshot_id;
    mutable std::mutex mutex;
    SteadyClock::time_point deadline;
    Database database{nullptr, sqlite3_close};
    std::size_t chunks = 0;
    std::map<std::string, std::string> sources;
    bool has_jsx = false;
    std::size_t files = 0, total_bytes = 0, redacted_files = 0, fallback_chunks = 0;
    std::size_t indexed_text_bytes = 0;
    std::size_t successful_queries = 0;
    double preparation_ms = 0, read_scan_ms = 0, chunking_ms = 0, sql_index_ms = 0, persist_ms = 0;
    double transfer_ms = 0, transfer_verify_ms = 0, transfer_snapshot_ms = 0;
    bool invalidated = false;
    bool persisted_cache = false;
    std::string cache_status = "disabled";
};

namespace {
Json database_schema(sqlite3* db) {
    auto query = prepare(db, "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY name");
    Json rows = Json::array();
    int rc;
    while ((rc = sqlite3_step(query.get())) == SQLITE_ROW) {
        require(rows.size() < 32, "source-cache-invalid");
        rows.push_back({column_text(query.get(), 0), column_text(query.get(), 1),
                        column_text(query.get(), 2), column_text(query.get(), 3)});
    }
    require(rc == SQLITE_DONE, "source-cache-invalid");
    return rows;
}

Json source_cache_identity(const RuntimeOptions& options) {
    return {{"root", options.root.generic_string()}, {"index", options.out_root.generic_string()},
            {"profile", options.profile.id}, {"profile_source", options.profile.config_source}};
}

Json source_cache_binding(const RuntimeOptions& options, const std::string& profile_hash,
                          const std::string& snapshot_id) {
    return {{"identity", source_cache_identity(options)}, {"profile_hash", profile_hash}, {"snapshot", snapshot_id},
            {"format", SourceCache::format}, {"engine", kProductVersion}, {"sqlite", sqlite3_libversion()}};
}

std::map<std::string, std::string> source_bindings(const Profile& profile, const Json& manifest) {
    std::map<std::string, std::string> result;
    const auto maximum_files = profile.source_fact_max_files > 0 ?
        static_cast<std::size_t>(profile.source_fact_max_files) : 10000U;
    for (const auto& source : manifest.at("source_fact_sources")) {
        if (source.at("status") != "scanned") continue;
        require(result.size() < maximum_files, "source-discovery-file-limit");
        require(result.emplace(source.at("path"), source.at("content_hash")).second,
                "source-discovery-duplicate-path");
    }
    const auto& counts = manifest.at("source_fact_counts");
    require(json_int_value(counts, "capped_files", -1) == 0 &&
            json_int_value(counts, "skipped_large_files", -1) == 0 &&
            json_int_value(counts, "scanned_files", -1) == json_int_value(counts, "candidate_files", -2) &&
            result.size() == static_cast<std::size_t>(json_int_value(counts, "scanned_files", -1)),
            "source-discovery-incomplete-source");
    return result;
}
}

void SourceDiscoveryIndex::seed_update(const RuntimeOptions& options, const fs::path& directory,
                                       const std::string& snapshot, const std::string& seal) {
    if (!options.incremental_sources || !options.profile.automatic_project_files || seal.size() != 64) return;
    auto& delta = *options.incremental_sources;
    SourceCache cache(directory, fnv1a64(source_cache_identity(options).dump()).substr(8), false);
    auto seed = std::make_shared<SourceCacheSeed>();
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2("", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    seed->db.reset(raw);
    require(opened == SQLITE_OK, "source-discovery-sql");
    const auto deadline = SteadyClock::now() + std::chrono::seconds(30);
    const auto copied = copy_source_cache(cache, raw, deadline, [&](std::size_t size, const auto& read) {
        return source_image_seal(delta.digest, size, read) == seal;
    });
    if (copied != SourceCacheCopy::copied) return;
    try {
        sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, 16384);
        sqlite3_limit(raw, SQLITE_LIMIT_SQL_LENGTH, 16384);
        require(sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK &&
                sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK, "source-discovery-sql");
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        if (sqlite3_step(header.get()) != SQLITE_ROW) return;
        const auto saved = Json::parse(column_text(header.get(), 0));
        const auto mode = source_record_mode(raw);
        if (!mode || saved.at("binding") !=
            source_cache_binding(options, profile_config_hash(options.profile), snapshot)) return;
        seed->routed = *mode;
        load_source_records(raw, delta, options.out_root);
        require(delta.previous.size() == saved.at("files"), "source-cache-records");
        delta.seed = std::move(seed);
    } catch (const Json::exception&) { delta.previous.clear(); delta.release_segments(); }
      catch (const CliError& error) {
        delta.previous.clear(); delta.release_segments();
        if (error.code() != "source-cache-records" && error.code() != "source-discovery-sql") throw;
    }
}

void SourceDiscoveryIndex::Impl::configure(sqlite3* db) {
    // SQLite owns the temporary file and spills pages instead of retaining the
    // complete FTS image. This is a page-cache target, not a total RSS promise.
    execute(db, "PRAGMA cache_size=-4096; PRAGMA mmap_size=0; PRAGMA temp_store=FILE");
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 16384);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 16384);
    require(sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK &&
            sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK, "source-discovery-sql");
    sqlite3_progress_handler(db, 1000, [](void* pointer) {
        return SteadyClock::now() >= *static_cast<const SteadyClock::time_point*>(pointer) ? 1 : 0;
    }, &deadline);
    // Query vocabulary must never enter a serialized/published source cache,
    // including a prepared generation transferred after a validation query.
    execute(db, kQueryVocabulary);
    execute(db, "CREATE VIRTUAL TABLE temp.query_stems USING fts5(body, tokenize='porter unicode61');"
                "CREATE VIRTUAL TABLE temp.stem_vocab USING fts5vocab(query_stems, 'instance');");
}

bool SourceDiscoveryIndex::Impl::restore(const SourceCache& cache, const Json& binding, const Json& schema,
                                         const std::map<std::string, std::string>& sources) {
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2("", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    Database loaded(raw, sqlite3_close);
    require(opened == SQLITE_OK, "source-discovery-sql");
    configure(raw);
    const auto copy = copy_source_cache(cache, raw, deadline);
    cache_status = copy == SourceCacheCopy::missing ? "created" : "rebuilt";
    if (copy != SourceCacheCopy::copied) return false;
    try {
        require(database_schema(raw) == schema, "source-cache-schema");
        auto health = prepare(raw, "PRAGMA quick_check(1)");
        require(sqlite3_step(health.get()) == SQLITE_ROW && column_text(health.get(), 0) == "ok" &&
                sqlite3_step(health.get()) == SQLITE_DONE, "source-cache-integrity");
        execute(raw, "INSERT INTO chunks(chunks) VALUES('integrity-check')");
        auto header = prepare(raw, "SELECT payload FROM cache_meta WHERE id=0");
        require(sqlite3_step(header.get()) == SQLITE_ROW, "source-cache-binding");
        const auto saved = Json::parse(column_text(header.get(), 0));
        require(saved.at("binding") == binding, "source-cache-binding");
        const auto mode = source_record_mode(raw);
        const bool ranged = mode.has_value();
        auto order = ranged ? source_row_order(raw, sources) : std::vector<std::int64_t>{};
        if (ranged) require(order.size() == saved.at("chunks") && *mode == file_routing, "source-cache-records");
        auto records = prepare(raw, "SELECT id,payload FROM cache_meta WHERE id>0 ORDER BY id");
        auto search_rows = prepare(raw, "SELECT rowid FROM chunks ORDER BY rowid");
        std::size_t restored = 0;
        int rc;
        while ((rc = sqlite3_step(records.get())) == SQLITE_ROW) {
            require(restored < kRows && (!ranged || restored < order.size()), "source-cache-records");
            const auto expected = ranged ? order[restored] : static_cast<std::int64_t>(restored + 1);
            require(sqlite3_column_int64(records.get(), 0) == expected && sqlite3_step(search_rows.get()) == SQLITE_ROW &&
                    sqlite3_column_int64(search_rows.get(), 0) == expected, "source-cache-records");
            auto row = Json::parse(column_text(records.get(), 1));
            if (file_routing) {
                require(row.is_string() && sources.contains(row.get_ref<const std::string&>()), "source-cache-records");
                ++restored;
                continue;
            }
            require(row.is_object() && row.size() == 8 && row.at("path").is_string() &&
                    row.at("source_content_hash").is_string() && row.at("span_hash").is_string() &&
                    row.at("range_origin").is_string() && row.at("byte_start").is_number_unsigned() &&
                    row.at("byte_end").is_number_unsigned() && row.at("start_line").is_number_unsigned() &&
                    row.at("end_line").is_number_unsigned(), "source-cache-records");
            const auto source = sources.find(row.at("path").get<std::string>());
            require(source != sources.end() && row.at("source_content_hash") == source->second &&
                    row.at("byte_start").get<std::size_t>() < row.at("byte_end").get<std::size_t>() &&
                    row.at("byte_end").get<std::size_t>() <= source_file_budget(options) &&
                    row.at("start_line").get<std::size_t>() > 0 &&
                    row.at("end_line").get<std::size_t>() >= row.at("start_line").get<std::size_t>(), "source-cache-records");
            ++restored;
        }
        require(rc == SQLITE_DONE && restored == saved.at("chunks"), "source-cache-records");
        auto count = prepare(raw, "SELECT count(*) FROM chunks");
        require(sqlite3_step(count.get()) == SQLITE_ROW && sqlite3_column_int64(count.get(), 0) ==
                static_cast<sqlite3_int64>(restored), "source-cache-records");
        const auto saved_files = saved.at("files").get<std::size_t>();
        const auto saved_bytes = saved.at("source_bytes").get<std::size_t>();
        const auto saved_redacted = saved.at("redacted_files").get<std::size_t>();
        const auto saved_fallback = saved.at("fallback_chunks").get<std::size_t>();
        const auto saved_indexed = saved.at("indexed_text_bytes").get<std::size_t>();
        require(saved_files == sources.size() && saved_bytes <= kSourceBytes && saved_redacted <= saved_files &&
                saved_fallback <= restored && saved_indexed <= SourceCache::maximum_bytes, "source-cache-records");
        execute(raw, "PRAGMA max_page_count=65536");
        files = saved_files; total_bytes = saved_bytes; redacted_files = saved_redacted; fallback_chunks = saved_fallback;
        indexed_text_bytes = saved_indexed;
        chunks = restored;
        partitioned = ranged;
        row_ids = std::move(order);
    } catch (const CliError&) { return false; }
      catch (const Json::exception&) { return false; }
    database = std::move(loaded);
    return true;
}

bool SourceDiscoveryIndex::Impl::retain_file(IncrementalSources::File* file, const std::string& path) {
    if (!incremental) return false;
    const auto& old = options.incremental_sources->previous;
    const auto prior = old.find(path);
    if (prior == old.end() || !same_source_projection(prior->second, *file)) return false;
    file->bytes = prior->second.bytes;
    file->count = prior->second.count;
    file->indexed = prior->second.indexed;
    file->fallback = prior->second.fallback;
    require(file->count <= kRows - chunks && file->bytes <= kSourceBytes - total_bytes &&
            file->indexed <= SourceCache::maximum_bytes - indexed_text_bytes, "source-discovery-byte-limit");
    total_bytes += file->bytes;
    chunks += file->count;
    indexed_text_bytes += file->indexed;
    fallback_chunks += file->fallback;
    redacted_files += file->redacted;
    ++reused_files;
    reused_chunks += file->count;
    return true;
}

void SourceDiscoveryIndex::Impl::build_index(sqlite3* raw, bool update) {
    incremental = update;
    if (partitioned) {
        auto& delta = *options.incremental_sources;
        require(assign_source_ranges(delta, incremental), "source-cache-range-exhausted");
        // Delete obsolete text and postings only in the private working copy.
        execute(raw, "PRAGMA secure_delete=ON; INSERT INTO chunks(chunks,rank) VALUES('secure-delete',1);");
    }
    execute(raw, "BEGIN");
    if (incremental) {
        execute(raw, "DELETE FROM cache_meta WHERE id=0");
        remove_changed_rows(raw, *options.incremental_sources);
    }
    files = sources.size();
    if (file_routing) build_file_routes(raw);
    else build_source_chunks(raw);
    if (partitioned) save_source_records(raw, *options.incremental_sources, file_routing, incremental);
    execute(raw, "COMMIT;");
    if (partitioned) {
        row_ids = source_row_order(raw, sources);
        require(row_ids.size() == chunks, "source-cache-records");
        // Finish the optional layout while we can still discard this private
        // copy. Leave headroom for the binding and the final integrity gate.
        execute(raw, "INSERT INTO chunks(chunks) VALUES('optimize'); INSERT INTO chunks(chunks) VALUES('integrity-check');");
        auto pages = prepare(raw, "PRAGMA page_count");
        require(sqlite3_step(pages.get()) == SQLITE_ROW && sqlite3_column_int64(pages.get(), 0) < 61440,
                "source-cache-space");
    }
}

void SourceDiscoveryIndex::Impl::build_source_chunks(sqlite3* raw) {
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    const auto maximum_file_bytes = source_file_budget(options);
    for (const auto& [path, hash] : sources) {
        check_time("source indexing");
        auto* file = partitioned ? &options.incremental_sources->next.at(path) : nullptr;
        if (retain_file(file, path)) continue;
        const auto read_started = SteadyClock::now();
        auto content = read_bound_source(options.root, path, hash, maximum_file_bytes);
        if (file) {
            require(options.incremental_sources->digest(content) == file->sha256, "source-cache-source-mismatch");
            file->bytes = content.size();
        }
        total_bytes += content.size();
        require(total_bytes <= kSourceBytes, "source-discovery-byte-limit");
        if (!redact_source(content, path).reason.empty()) ++redacted_files;
        read_scan_ms += elapsed_ms_since(read_started);
        const auto chunk_started = SteadyClock::now();
        const auto plan = chunk_source_syntax(content, path);
        require(plan.coverage_complete, "source-discovery-incomplete-source");
        const auto offsets = source_line_offsets(content);
        chunking_ms += elapsed_ms_since(chunk_started);
        for (const auto& chunk : plan.chunks) {
            require(chunks < kRows, "source-discovery-row-limit");
            const auto text = content.substr(chunk.begin, chunk.end - chunk.begin);
            const Json metadata = index_fragment(path, chunk, offsets, text).locator(hash);
            ++chunks;
            const auto id = file ? file->first + static_cast<std::int64_t>(file->count++) :
                                   static_cast<std::int64_t>(chunks);
            const auto index_started = SteadyClock::now();
            require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK,
                    "source-discovery-sql");
            bind_text(record, 2, metadata.dump());
            require(sqlite3_step(record.get()) == SQLITE_DONE && sqlite3_reset(record.get()) == SQLITE_OK,
                    "source-discovery-sql");
            fallback_chunks += chunk.fallback;
            if (file) file->fallback += chunk.fallback;
            require(sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK,
                    "source-discovery-sql");
            const auto projected = source_search_projection(path + "\n" + text);
            indexed_text_bytes += projected.size();
            if (file) file->indexed += projected.size();
            require(indexed_text_bytes <= SourceCache::maximum_bytes, "source-discovery-byte-limit");
            bind_text(insert, 2, projected);
            require(sqlite3_step(insert.get()) == SQLITE_DONE, "source-discovery-sql");
            require(sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
            sql_index_ms += elapsed_ms_since(index_started);
        }
    }
}

void SourceDiscoveryIndex::Impl::build_file_routes(sqlite3* raw) {
    auto insert = prepare(raw, "INSERT INTO chunks(rowid,body) VALUES (?,?)");
    auto record = prepare(raw, "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    GeneratedInput input(options, options.out_root / kSourceRoutingFile);
    auto source = sources.begin();
    for (std::string line; std::getline(input, line);) {
        check_time("file routing");
        const auto row = Json::parse(line);
        require(source != sources.end() && row.is_array() && row.size() == 3 && row[0] == source->first &&
                row[1] == source->second && row[2].is_string(), "source-discovery-incomplete-source");
        auto* file = partitioned ? &options.incremental_sources->next.at(source->first) : nullptr;
        if (retain_file(file, source->first)) {
            require(file->bytes == line.size() + 1, "source-cache-source-mismatch");
            ++source;
            continue;
        }
        require(line.size() + 1 <= kSourceBytes - total_bytes, "source-discovery-byte-limit");
        total_bytes += line.size() + 1;
        if (file) file->bytes = line.size() + 1;
        const auto& words = row[2].get_ref<const std::string&>();
        for (std::size_t start = 0; start < words.size();) {
            constexpr std::size_t block_bytes = 8192;
            auto end = std::min(start + block_bytes, words.size());
            if (end < words.size()) end = words.rfind(' ', end);
            require(end != std::string::npos && end > start, "source-discovery-incomplete-source");
            require(chunks < kRows, "source-discovery-row-limit");
            ++chunks;
            const auto id = file ? file->first + static_cast<std::int64_t>(file->count++) :
                                   static_cast<std::int64_t>(chunks);
            require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK &&
                    sqlite3_bind_int64(insert.get(), 1, id) == SQLITE_OK, "source-discovery-sql");
            bind_text(record, 2, row[0].dump());
            bind_text(insert, 2, words.substr(start, end - start));
            indexed_text_bytes += end - start;
            if (file) file->indexed += end - start;
            require(sqlite3_step(record.get()) == SQLITE_DONE && sqlite3_reset(record.get()) == SQLITE_OK &&
                    sqlite3_step(insert.get()) == SQLITE_DONE && sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
            start = end + 1;
        }
        ++source;
    }
    require(input.eof() && !input.bad() && source == sources.end(), "source-discovery-incomplete-source");
    redacted_files = manifest_redacted_files;
}

Json SourceDiscoveryIndex::Impl::refine_file_routes(sqlite3* raw, const std::string& expression,
        const std::string& fragment_expression, bool distinct_paths_first, bool workspace_configuration,
        const SourceOperationQuery* operation, const SourcePreference& preference, FileRefinementWork& work, Json& coverage) {
    auto search = prepare(raw, "SELECT rowid FROM chunks WHERE chunks MATCH ? ORDER BY bm25(chunks),rowid");
    bind_text(search, 1, expression);
    auto record = prepare(raw, "SELECT payload FROM cache_meta WHERE id=?");
    std::set<std::string> seen;
    std::vector<std::string> selected;
    if (workspace_configuration) {
        // Build/workspace questions need the defining root configuration even
        // when references to workspace roots occupy the lexical file window.
        // Only already admitted files can use these slots in the same window.
        constexpr auto manifests = std::to_array<const char*>({"pnpm-workspace.yaml", "package.json", "turbo.json", "nx.json",
            "lerna.json", "rush.json", "go.work", "Cargo.toml", "settings.gradle.kts", "settings.gradle", "pom.xml", "CMakeLists.txt"});
        for (const auto* path : manifests) {
            if (!routed_sizes.contains(path)) continue;
            selected.emplace_back(path);
            seen.insert(path);
            if (selected.size() == 3) break;
        }
    }
    const auto configuration_files = selected.size();
    for (const auto& owner : preference.declarations) {
        if (routed_sizes.contains(owner.path) && seen.insert(owner.path).second) selected.push_back(owner.path);
    }
    const auto route_shortlist = preference.prefers_files() ? 2 * kFileWindow : kFileWindow;
    bool more_files = false;
    int rc;
    while ((rc = sqlite3_step(search.get())) == SQLITE_ROW) {
        check_time();
        require(known_row(sqlite3_column_int64(search.get(), 0)), "source-discovery-row-binding");
        require(sqlite3_bind_int64(record.get(), 1, sqlite3_column_int64(search.get(), 0)) == SQLITE_OK &&
                sqlite3_step(record.get()) == SQLITE_ROW, "source-discovery-row-binding");
        auto path = Json::parse(column_text(record.get(), 0)).get<std::string>();
        require(sqlite3_reset(record.get()) == SQLITE_OK && routed_sizes.contains(path), "source-discovery-row-binding");
        if (!seen.insert(path).second) continue;
        if (selected.size() == route_shortlist) { more_files = true; break; }
        selected.push_back(std::move(path));
    }
    require(rc == SQLITE_DONE || rc == SQLITE_ROW, "source-discovery-sql");
    if (selected.size() > kFileWindow) {
        std::stable_partition(selected.begin(), selected.end(), [&](const auto& path) { return preference.prefers_path(path); });
        selected.resize(kFileWindow);
        more_files = true;
    }
    Json declarations = Json::array();
    execute(raw, "CREATE VIRTUAL TABLE IF NOT EXISTS temp.route_fragments USING fts5(body, configuration_rank UNINDEXED, tokenize='porter unicode61');"
                 "DELETE FROM temp.route_fragments;");
    FragmentTransaction transaction(raw);
    auto fragment = prepare(raw, "INSERT INTO temp.route_fragments(rowid,body,configuration_rank) VALUES (?,?,?)");
    std::vector<IndexedFragment> ranges;
    std::size_t verified_files = 0;
    bool work_limited = false;
    for (const auto& path : selected) {
        check_time();
        const auto bytes = routed_sizes.at(path);
        if (bytes > kSourceBytes - work.bytes) { work_limited = true; break; }
        const auto before = source_file_metadata(options.root / path, "read-source-metadata");
        auto content = read_bound_source(options.root, path, sources.at(path), source_file_budget(options));
        const auto [observation, inserted] = work.observed.emplace(path, before);
        if ((!inserted && observation->second != before) ||
            source_file_metadata(options.root / path, "verify-source-metadata") != before)
            throw_source_changed_during_verification("verify-source-metadata");
        require(content.size() == bytes, "source-cache-source-mismatch");
        (void)redact_source(content, path);
        work.bytes += bytes;
        const auto plan = chunk_source_syntax(content, path);
        require(plan.coverage_complete, "source-discovery-incomplete-source");
        if (plan.chunks.size() > kRows - work.chunks) { work_limited = true; break; }
        work.chunks += plan.chunks.size();
        const auto offsets = source_line_offsets(content);
        for (const auto& owner : preference.declarations)
            if (owner.path == path) append_declaration(declarations, owner, content, offsets, sources.at(path));
        for (const auto& part : plan.chunks) {
            const auto text = content.substr(part.begin, part.end - part.begin);
            ranges.push_back(index_fragment(path, part, offsets, text));
            require(sqlite3_bind_int64(fragment.get(), 1, static_cast<sqlite3_int64>(ranges.size())) == SQLITE_OK,
                    "source-discovery-sql");
            require(sqlite3_bind_int(fragment.get(), 3, verified_files < configuration_files ? 0 : 1) == SQLITE_OK,
                    "source-discovery-sql");
            const auto projected = source_search_projection(path + "\n" + text);
            require(projected.size() <= SourceCache::maximum_bytes - work.projected, "source-discovery-byte-limit");
            work.projected += projected.size();
            bind_text(fragment, 2, projected);
            require(sqlite3_step(fragment.get()) == SQLITE_DONE && sqlite3_reset(fragment.get()) == SQLITE_OK,
                    "source-discovery-sql");
        }
        ++verified_files;
    }
    transaction.commit();
    coverage = {{"policy", "file-vocabulary-then-verified-fragments-v1"}, {"file_window", kFileWindow},
                {"verified_files", verified_files}, {"more_matching_files", more_files},
                {"query_work_limited", work_limited}, {"matching_files_complete", !more_files && !work_limited}};
    const auto match = configuration_files ? fragment_expression + " OR \"workspace\" OR \"package\" OR \"build\"" : fragment_expression;
    if (configuration_files) coverage["workspace_configuration_files"] = std::min(verified_files, configuration_files);
    return rank_source_fragments(raw, "route_fragments", match, distinct_paths_first, [&](auto id) {
        require(id > 0 && static_cast<std::size_t>(id) <= ranges.size(), "source-discovery-row-binding");
        const auto& range = ranges[static_cast<std::size_t>(id - 1)];
        return range.locator(sources.at(*range.path));
    }, configuration_files != 0, operation, preference, std::move(declarations));
}

void SourceDiscoveryIndex::Impl::persist(SourceCache& cache, const Json& binding) {
    check_time("cache preparation");
    auto insert = prepare(database.get(), "INSERT INTO cache_meta(id,payload) VALUES (?,?)");
    const Json header = {{"binding", binding}, {"files", files}, {"source_bytes", total_bytes},
                         {"indexed_text_bytes", indexed_text_bytes},
                         {"redacted_files", redacted_files}, {"fallback_chunks", fallback_chunks}, {"chunks", chunks}};
    execute(database.get(), "BEGIN");
    require(sqlite3_bind_int64(insert.get(), 1, 0) == SQLITE_OK, "source-discovery-sql");
    bind_text(insert, 2, header.dump());
    require(sqlite3_step(insert.get()) == SQLITE_DONE && sqlite3_reset(insert.get()) == SQLITE_OK, "source-discovery-sql");
    execute(database.get(), "COMMIT;");
    if (!partitioned) execute(database.get(), "INSERT INTO chunks(chunks) VALUES('optimize');");
    execute(database.get(), "INSERT INTO chunks(chunks) VALUES('integrity-check');");
    sqlite3_int64 size = 0;
    std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(database.get(), "main", &size, 0), sqlite3_free);
    require(bytes && size > 0 && static_cast<std::uint64_t>(size) <= SourceCache::maximum_bytes, "source-cache-size");
    check_time("cache serialization");
    const std::string_view image(reinterpret_cast<const char*>(bytes.get()), static_cast<std::size_t>(size));
    cache.save(image);
    if (partitioned) {
        auto& delta = *options.incremental_sources;
        delta.seal = source_image_seal(delta.digest, image.size(), [&](std::size_t offset, std::span<char> block) {
            std::memcpy(block.data(), image.data() + offset, block.size());
        });
    }
}

SourceDiscoveryIndex::Impl::Impl(RuntimeOptions value, const fs::path& cache_directory,
                                 const GenerationAdmission* preparation_admission)
    : options(std::move(value)), profile_hash(profile_config_hash(options.profile)) {
    const auto started = SteadyClock::now();
    require(options.root.is_absolute() && options.out_root.is_absolute() &&
            options.root.lexically_normal() == options.root && options.out_root.lexically_normal() == options.out_root &&
            (options.profile.config_source.empty() || fs::path(options.profile.config_source).is_absolute()),
            "source-discovery-invalid-binding");
    check_profile();
    if (options.generated_snapshot) {
        const auto& retained = options.generated_snapshot->options();
        require(options.root == retained.root && options.out_root == retained.out_root &&
                options.profile.id == retained.profile.id && profile_hash == profile_config_hash(retained.profile) &&
                options.profile.config_source == retained.profile.config_source && !options.force_source_scan,
                "source-discovery-binding-mismatch");
    }
    auto session = [&]() -> RetrievalSession {
        if (options.generated_snapshot)
            return RetrievalSession(options.generated_snapshot, RetrievalSessionOpenMode::verified_snapshot);
        return RetrievalSession(options, RetrievalSessionOpenMode::verified_snapshot);
    }();
    snapshot_id = session.freshness().snapshot_id;
    if (options.profile.automatic_project_files)
        exclusions = published_project_exclusions(options.profile, session.manifest());
    file_routing = session.manifest().value("source_routing", "") == "file-vocabulary-v1";
    if (file_routing) {
        require(options.profile.automatic_project_files, "source-discovery-binding-mismatch");
        for (const auto& source : session.manifest().at("source_fact_sources")) {
            const auto path = source.at("path").get<std::string>();
            const auto bytes = source.at("bytes").get<std::size_t>();
            selected_source_bytes += bytes;
            routed_sizes.emplace(path, bytes);
            if (!json_string_value(source, "redaction_reason").empty()) ++manifest_redacted_files;
        }
    }
    (void)validate_current(preparation_admission);
    const auto& source_counts = session.manifest().at("source_fact_counts");
    deadline = SteadyClock::now() + std::chrono::seconds(30);
    require(sqlite3_threadsafe() != 0, "source-discovery-sqlite-threading");
    const auto fresh_database = [&]() {
        sqlite3* raw = nullptr;
        const int opened = sqlite3_open_v2("", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
        database.reset(raw);
        require(opened == SQLITE_OK, "source-discovery-sql");
        configure(raw);
        execute(raw, "PRAGMA page_size=4096; PRAGMA max_page_count=65536;"
                     "CREATE VIRTUAL TABLE chunks USING fts5(body, tokenize='porter unicode61');"
                     "CREATE TABLE cache_meta(id INTEGER PRIMARY KEY, payload TEXT NOT NULL);");
        execute(raw, SourceCache::segment_schema);
        return raw;
    };
    auto* raw = fresh_database();
    std::unique_ptr<SourceCache> cache;
    sources = source_bindings(session.options().profile, session.manifest());
    has_jsx = std::any_of(sources.begin(), sources.end(), [](const auto& entry) {
        const auto& path = entry.first;
        if (path.size() < 4 || path[path.size() - 4] != '.') return false;
        const auto suffix = to_lower(path.substr(path.size() - 4));
        return suffix == ".tsx" || suffix == ".jsx";
    });
    require(sources.size() == static_cast<std::size_t>(json_int_value(source_counts, "scanned_files", -1)),
            "source-discovery-incomplete-source");
    const Json identity = source_cache_identity(options);
    const Json binding = source_cache_binding(options, profile_hash, snapshot_id);
    if (!cache_directory.empty()) {
        cache = std::make_unique<SourceCache>(cache_directory, fnv1a64(identity.dump()).substr(8));
        if (restore(*cache, binding, database_schema(raw), sources)) {
            cache_status = "restored";
            persisted_cache = true;
            (void)validate_current(preparation_admission);
            check_time("cache restore");
            preparation_ms = elapsed_ms_since(started);
            return;
        }
    }
    const auto delta = options.incremental_sources;
    partitioned = delta && !sources.empty() && delta->next.size() == sources.size() &&
        std::equal(sources.begin(), sources.end(), delta->next.begin(), [](const auto& a, const auto& b) {
            return a.first == b.first && a.second == b.second.content_hash && b.second.sha256.size() == 64;
        });
    try {
        if (partitioned && delta->seed && delta->seed->routed == file_routing &&
            assign_source_ranges(*delta, true)) {
            auto seed = std::move(delta->seed);
            configure(seed->db.get());
            require(database_schema(seed->db.get()) == database_schema(raw), "source-cache-schema");
            execute(seed->db.get(), "PRAGMA max_page_count=65536");
            build_index(seed->db.get(), true);
            database = std::move(seed->db);
        } else {
            build_index(raw, false);
        }
    } catch (const CliError& error) {
        // Never turn an optional acceleration into a lower project limit.
        // Source, permission, safety, deadline and coverage errors propagate.
        if (!partitioned || (error.code() != "source-cache-space" && error.code() != "source-cache-records" &&
            error.code() != "source-cache-schema" && error.code() != "source-discovery-sql")) throw;
        check_time("index preparation");
        partitioned = false;
        row_ids.clear();
        chunks = total_bytes = redacted_files = fallback_chunks = indexed_text_bytes = 0;
        reused_files = reused_chunks = 0;
        build_index(fresh_database(), false);
    }
    if (delta) {
        if (!partitioned) delta->retained_segments = 0;
        delta->seed.reset();
        delta->previous.clear();
        delta->next.clear();
    }
    (void)validate_current(preparation_admission);
    if (cache) {
        const auto persist_started = SteadyClock::now();
        persist(*cache, binding);
        persist_ms += elapsed_ms_since(persist_started);
        persisted_cache = true;
        (void)validate_current(preparation_admission);
    }
    check_time("index preparation");
    preparation_ms = elapsed_ms_since(started);
    // Do not retain the publication lock while idle; a writer must be able to
    // publish a new generation, which the next query then refuses to reuse.
}

IndexFreshness SourceDiscoveryIndex::Impl::validate_current(const GenerationAdmission* preparation_admission) {
    require(!invalidated, "source-discovery-invalidated");
    try {
        check_profile();
        const auto* admission = preparation_admission ? preparation_admission : options.generation_admission.get();
        auto freshness = admission ? admission->assess(options) : assess_source_discovery_freshness(options);
        require_current_index_or_throw(freshness);
        require(freshness.snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
        check_profile();
        return freshness;
    } catch (...) {
        invalidated = true;
        throw;
    }
}

void SourceDiscoveryIndex::Impl::require_snapshot_binding(const RuntimeOptions& destination,
                                                           const VerifiedSnapshot& published) const {
    require(published.out_root == destination.out_root && published.snapshot_id == snapshot_id &&
            published.generator_version == kGeneratorVersion, "source-discovery-snapshot-changed");
    const auto rules = published_project_exclusions(destination.profile, published.manifest);
    require_project_exclusions(destination.root, rules);
    require(source_bindings(destination.profile, published.manifest) == sources,
            "source-discovery-binding-mismatch");
    require_project_exclusions(destination.root, rules);
}

void SourceDiscoveryIndex::Impl::persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits) {
    // Bootstrap has one admitted tree under one publication lock. The bounded
    // snapshot read verifies every output against both manifest and admission.
    // Each byte pass ends with a complete inventory, even on a quiet watch.
    persist_checked_cache(options, cache_directory, [&] {
        check_profile();
        const auto lock = lock_index_for_read(options.out_root);
        require(!options.generated_snapshot && generated_index_available(options), "source-discovery-binding-mismatch");
        const auto started = SteadyClock::now();
        const auto published = options.generation_admission->verify_and_load_snapshot(
            options, limits.maximum_payload_bytes, limits.maximum_file_bytes);
        transfer_verify_ms = elapsed_ms_since(started);
        const auto binding_started = SteadyClock::now();
        require_snapshot_binding(options, published);
        transfer_snapshot_ms = elapsed_ms_since(binding_started);
        check_profile();
    }, [&] {
        options.generation_admission->verify_content(options);
    });
}

void SourceDiscoveryIndex::Impl::persist_published_cache(const RuntimeOptions& destination,
                                                          const fs::path& cache_directory,
                                                          PublicationObservation* closing_read) {
    persist_checked_cache(destination, cache_directory, [&] {
        const auto candidate_freshness = validate_current();
        require(destination.generation_admission->assess(destination).snapshot_id == snapshot_id,
                "source-discovery-snapshot-changed");
        const auto verification_started = SteadyClock::now();
        options.generation_admission->verify_content_together(options, *destination.generation_admission, destination);
        transfer_verify_ms = elapsed_ms_since(verification_started);
        const auto snapshot_started = SteadyClock::now();
        require(candidate_freshness.snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
        if (closing_read) {
            // Both checks independently hash both copies. This manifest
            // comes from the bounded load that bound the destination.
            require_snapshot_binding(destination, closing_read->snapshot);
        } else {
            RetrievalSession published(destination, RetrievalSessionOpenMode::verified_snapshot);
            require(published.freshness().snapshot_id == snapshot_id, "source-discovery-snapshot-changed");
            require(source_bindings(destination.profile, published.manifest()) == sources,
                    "source-discovery-binding-mismatch");
        }
        transfer_snapshot_ms = elapsed_ms_since(snapshot_started);
    }, [&] {
        options.generation_admission->verify_content_together(options, *destination.generation_admission, destination,
            closing_read ? &closing_read->sources : nullptr);
    });
}

void SourceDiscoveryIndex::Impl::persist_checked_cache(const RuntimeOptions& destination, const fs::path& cache_directory,
        const std::function<void()>& verify_before, const std::function<void()>& verify_after) {
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    require(!persisted_cache, "source-cache-already-persisted");
    require(options.generation_admission && destination.generation_admission &&
            options.root == destination.root && options.root.is_absolute() &&
            options.root.lexically_normal() == options.root && options.out_root.is_absolute() &&
            options.out_root.lexically_normal() == options.out_root && destination.out_root.is_absolute() &&
            destination.out_root.lexically_normal() == destination.out_root &&
            options.profile.id == destination.profile.id && profile_hash == profile_config_hash(destination.profile) &&
            options.profile.config_source == destination.profile.config_source,
            "source-discovery-binding-mismatch");
    deadline = SteadyClock::now() + std::chrono::seconds(30);
    transfer_ms = transfer_verify_ms = transfer_snapshot_ms = 0;
    const auto transfer_started = SteadyClock::now();
    // A failed bootstrap check concerns this index itself. A refusal of a
    // different destination before writing need not retire the candidate.
    bool invalidate_on_failure = &destination == &options;
    try {
        verify_before();
        check_time("pre-write verification");
        const auto binding = source_cache_binding(destination, profile_hash, snapshot_id);
        SourceCache cache(cache_directory, fnv1a64(source_cache_identity(destination).dump()).substr(8));
        const auto persist_started = SteadyClock::now();
        invalidate_on_failure = true;
        persist(cache, binding);
        persist_ms += elapsed_ms_since(persist_started);
        persisted_cache = true;
        cache_status = "persisted";
        check_profile();
        const auto verification_started = SteadyClock::now();
        verify_after();
        transfer_verify_ms += elapsed_ms_since(verification_started);
        check_profile();
        transfer_ms = elapsed_ms_since(transfer_started);
        check_time("post-write verification");
    } catch (...) {
        if (invalidate_on_failure) invalidated = true;
        throw;
    }
}

Json SourceDiscoveryIndex::Impl::preparation_metrics() const {
    std::lock_guard metrics_lock(mutex);
    return {{"files", files}, {"source_bytes", total_bytes}, {"chunks", chunks},
            {"cache_status", persisted_cache && cache_status == "disabled" ? "persisted" : cache_status},
            {"index_builds", cache_status == "restored" || incremental ? 0 : 1},
            {"incremental", incremental}, {"reused_files", reused_files}, {"reused_chunks", reused_chunks},
            {"reused_extractions", options.incremental_sources ? options.incremental_sources->reused() : 0},
            {"reused_documents", options.incremental_sources ? options.incremental_sources->reused_documents : 0},
            {"read_scan_ms", read_scan_ms}, {"chunking_ms", chunking_ms},
            {"sql_index_ms", sql_index_ms}, {"persist_ms", persist_ms},
            {"preparation_ms", preparation_ms}, {"transfer_ms", transfer_ms},
            {"transfer_verify_ms", transfer_verify_ms}, {"transfer_snapshot_ms", transfer_snapshot_ms}};
}

Json SourceDiscoveryIndex::Impl::query(const RuntimeOptions& binding, const std::vector<std::string>& queries,
                                       std::optional<SourceContextScope> scope, bool at_snapshot) {
    const bool materialize = scope.has_value();
    validate_queries(queries);
    require(!materialize || queries.size() == 1, "source-context-query-limit");
    require(binding.root == options.root && binding.out_root == options.out_root &&
            binding.profile.id == options.profile.id && profile_config_hash(binding.profile) == profile_hash &&
            binding.profile.config_source == options.profile.config_source &&
            (at_snapshot ? options.generated_snapshot && binding.generated_snapshot == options.generated_snapshot
                         : !binding.generated_snapshot || binding.generated_snapshot == options.generated_snapshot),
            "source-discovery-binding-mismatch");
    std::unique_lock request_lock(mutex, std::try_to_lock);
    require(request_lock.owns_lock(), "source-discovery-busy");
    require(!invalidated, "source-discovery-invalidated");
    const auto started = SteadyClock::now();
    deadline = started + std::chrono::seconds(30);
    std::unique_ptr<shin::generated_io::IndexLock> publication_lock;
    try {
        publication_lock = lock_index_for_read(options.out_root);
    } catch (...) {
        invalidated = true;
        throw;
    }
    if (at_snapshot) check_profile();
    else (void)validate_current();
    const auto admission_ms = elapsed_ms_since(started);
    sqlite3* raw = database.get();
    auto record = prepare(raw, "SELECT payload FROM cache_meta WHERE id=?");
    Json results = Json::array();
    FileRefinementWork work;
    std::optional<std::vector<std::string>> incoming_terms;
    std::shared_ptr<const SourceGraph> graph;
    for (const auto& query : queries) {
        check_time();
        const auto query_started = SteadyClock::now();
        auto [terms, distinct_paths_first, incoming, workspace_configuration, operation, focus] = prepare_source_query(raw, query);
        incoming_terms = std::move(incoming);
        SourcePreference preference{focus, {}};
        const bool values = incoming_terms && source_query_function_values(*incoming_terms);
        if (incoming_terms && scope != SourceContextScope::selected && !preference.prefers_files() &&
            (focus != SourceFocus::components || values) &&
            !workspace_configuration) {
            if (!graph) graph = reader_source_graph(options);
            const auto usage = values ? UsageKind::function_value : UsageKind::call;
            preference.declarations = call_targets(*graph, query, usage);
        }
        if (!values && has_jsx && preference.declarations.empty() && scope != SourceContextScope::selected &&
            (focus == SourceFocus::components || focus == SourceFocus::named)) {
            if (!graph) graph = reader_source_graph(options);
            preference.declarations = component_targets(*graph, focus, query, terms);
            if (!preference.declarations.empty() && focus == SourceFocus::components && !incoming_terms)
                incoming_terms = terms;
        }
        int rc;
        // Several spellings may stem to one word (cancelled / cancelling).
        // FTS counts repeated OR phrases repeatedly; keep one representative
        // per stem so inflections cannot multiply that concept's BM25 weight.
        execute(raw, "DELETE FROM query_stems;");
        auto stem_input = prepare(raw, "INSERT INTO query_stems(rowid,body) VALUES (?,?)");
        for (std::size_t i = 0; i < terms.size(); ++i) {
            require(sqlite3_bind_int64(stem_input.get(), 1, static_cast<sqlite3_int64>(i) + 1) == SQLITE_OK,
                    "source-discovery-sql");
            bind_text(stem_input, 2, terms[i]);
            require(sqlite3_step(stem_input.get()) == SQLITE_DONE && sqlite3_reset(stem_input.get()) == SQLITE_OK,
                    "source-discovery-sql");
        }
        auto stems = prepare(raw, "SELECT min(doc) FROM stem_vocab GROUP BY term ORDER BY term");
        std::string expression;
        bool route_documentation = false;
        while ((rc = sqlite3_step(stems.get())) == SQLITE_ROW) {
            const auto index = sqlite3_column_int64(stems.get(), 0);
            require(index > 0 && static_cast<std::size_t>(index) <= terms.size(), "source-discovery-sql");
            const auto& term = terms[static_cast<std::size_t>(index) - 1];
            // Keep the file-routing hint, but rank fragments on the subject.
            // Porter also matches "documentation" to unrelated "document".
            if (focus == SourceFocus::documentation && terms.size() >= 3 && term == "documentation") {
                route_documentation = true;
                continue;
            }
            if (!expression.empty()) expression += " OR ";
            expression += '"';
            for (const auto c : term) {
                expression += c;
                if (c == '"') expression += c;
            }
            expression += '"';
        }
        require(rc == SQLITE_DONE, "source-discovery-sql");
        // File routing has a sorted vocabulary rather than source word order.
        // Apply phrase evidence only to actual source fragments.
        auto fragment_expression = expression;
        if (file_routing && route_documentation && !expression.empty()) expression += " OR \"documentation\"";
        if (distinct_paths_first) {
            const auto identifiers = source_query_compound_identifiers(query);
            if (identifiers.size() > 1)
                for (const auto& identifier : identifiers) fragment_expression += " OR \"" + identifier + "\"";
        }
        Json candidates = Json::array();
        const auto append_candidate = [&](Json candidate) {
            if (!file_routing && (at_snapshot || cache_status == "restored")) {
                const auto& path = candidate.at("path").get_ref<const std::string&>();
                auto content = read_bound_source(options.root, path,
                                                       candidate.at("source_content_hash"), source_file_budget(options));
                (void)redact_source(content, path);
                const auto begin = candidate.at("byte_start").get<std::size_t>();
                const auto end = candidate.at("byte_end").get<std::size_t>();
                const auto offsets = source_line_offsets(content);
                require(end <= content.size() && fnv1a64(content.substr(begin, end - begin)) == candidate.at("span_hash").get<std::string>() &&
                        static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), begin) - offsets.begin()) == candidate.at("start_line").get<std::size_t>() &&
                        static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), end - 1) - offsets.begin()) == candidate.at("end_line").get<std::size_t>(), "source-cache-source-mismatch");
            }
            candidate["rank"] = candidates.size() + 1;
            candidates.push_back(std::move(candidate));
        };
        Json file_coverage;
        Json ranked = Json::array();
        if (file_routing && !expression.empty()) {
            ranked = refine_file_routes(raw, expression, fragment_expression, distinct_paths_first,
                workspace_configuration, operation ? &*operation : nullptr, preference, work, file_coverage);
        } else if (!expression.empty()) {
            for (const auto& owner : preference.declarations) {
                if (!sources.contains(owner.path)) continue;
                auto content = read_bound_source(options.root, owner.path, sources.at(owner.path), source_file_budget(options));
                (void)redact_source(content, owner.path);
                append_declaration(ranked, owner, content, source_line_offsets(content), sources.at(owner.path));
            }
            ranked = rank_source_fragments(raw, "chunks", fragment_expression, distinct_paths_first, [&](auto id) {
                require(known_row(id), "source-discovery-row-binding");
                require(sqlite3_bind_int64(record.get(), 1, id) == SQLITE_OK && sqlite3_step(record.get()) == SQLITE_ROW,
                        "source-discovery-row-binding");
                auto candidate = Json::parse(column_text(record.get(), 0));
                require(sqlite3_reset(record.get()) == SQLITE_OK, "source-discovery-sql");
                return candidate;
            }, false, operation ? &*operation : nullptr, preference, std::move(ranked));
        }
        for (auto& candidate : ranked) append_candidate(std::move(candidate));
        results.push_back({{"query", query}, {"candidates", candidates}, {"query_ms", elapsed_ms_since(query_started)},
                           {"distinct_paths_first", distinct_paths_first},
                           {"answer_complete", false}, {"source_inspection_required", true}});
        if (!file_coverage.is_null()) results.back()["file_coverage"] = std::move(file_coverage);
    }
    const auto collection_started = SteadyClock::now();
    Json context;
    if (materialize) {
        context = collect_source_context(options, snapshot_id, results[0].at("candidates"), sources,
                                         incoming_terms, queries.front(), *scope, graph ? &*graph : nullptr);
        if (*scope == SourceContextScope::with_relations && results[0].contains("file_coverage")) {
            context["file_coverage"] = results[0].at("file_coverage");
            if (context.at("file_coverage").at("matching_files_complete") == false)
                context["collection_complete"] = false;
            require(context.dump().size() <= context.at("limits").at("max_serialized_bytes").get<std::size_t>(),
                    "source-discovery-output-limit");
        }
    }
    const auto collection_ms = elapsed_ms_since(collection_started);
    // Explicit snapshot calls verify returned sources above; the owner supplies
    // final source/authority checks. Regular calls still recheck the corpus.
    const auto revalidation_started = SteadyClock::now();
    IndexFreshness freshness;
    if (at_snapshot) {
        check_profile();
        freshness = RetrievalSession(options.generated_snapshot, false).freshness();
    } else freshness = validate_current();
    check_time();
    Json result = {{"schema_version", "shin.source-candidates.v1"}, {"ok", true},
        {"profile", options.profile.id}, {"root", options.root.generic_string()},
        {"source_scope", source_discovery_scope(options.profile)},
        {"snapshot_id", freshness.snapshot_id}, {"index_freshness", index_freshness_json(freshness)},
        {"policy", "source-software-terms-en-ru-porter-bm25-diversity-v5"},
        {"admission", at_snapshot ? "immutable-publication-and-selected-source-hashes" :
            "verified-publication-and-uncached-source-hashes-not-output-regeneration"},
        {"sqlite_version", sqlite3_libversion()}, {"model_runs", 0}, {"default_brief_changed", false},
        {"files", files}, {"chunks", chunks}, {"source_bytes", total_bytes},
        {"indexed_text_bytes", indexed_text_bytes},
        {"redacted_files", redacted_files}, {"fallback_chunks", fallback_chunks},
        {"limits", {{"max_source_bytes", kSourceBytes}, {"max_file_bytes", source_file_budget(options)},
                    {"max_chunks", kRows}, {"records_per_query", 8}, {"records_per_file", 2}}},
        {"preparation_ms", successful_queries == 0 ? preparation_ms : 0.0},
        {"index_preparation_ms", preparation_ms}, {"admission_ms", admission_ms},
        {"batch_ms", elapsed_ms_since(started)},
        {"total_ms", elapsed_ms_since(started) + (successful_queries == 0 ? preparation_ms : 0.0)},
        {"reuse", {{"index_builds", cache_status == "restored" ? 0 : 1}, {"query_sequence", successful_queries + 1},
                    {"reused", successful_queries > 0}, {"persistent", cache_status != "disabled"}}},
        {"cache", {{"status", cache_status}, {"derived", true}, {"maintenance", "immutable-replacement-no-wal"}}},
        {"revalidation_ms", elapsed_ms_since(revalidation_started)},
        {"process_peak_rss_bytes", process_peak_rss_bytes()}, {"sqlite_process_memory_bytes", sqlite3_memory_used()},
        {"results", std::move(results)}};
    if (file_routing) {
        result["preparation_input"] = "verified-file-vocabulary";
        result["selected_source_bytes"] = selected_source_bytes;
        result["refinement_source_bytes"] = work.bytes;
        result["refinement_chunks"] = work.chunks;
        for (const auto& [path, observed] : work.observed) {
            if (profile_path_contains_symlink(options.root, path) ||
                source_file_metadata(options.root / path, "verify-source-metadata") != observed)
                throw_source_changed_during_verification("verify-source-metadata");
        }
    }
    if (materialize) {
        result["schema_version"] = "shin.source-context.v1";
        result["context"] = std::move(context);
        result["collection_ms"] = collection_ms;
    }
    require(result.dump().size() <= (materialize ? 128 : 512) * 1024, "source-discovery-output-limit");
    ++successful_queries;
    return result;
}

SourceDiscoveryIndex::SourceDiscoveryIndex(RuntimeOptions options, const fs::path& cache_directory,
                                           const GenerationAdmission* preparation_admission)
    : impl_(std::make_unique<Impl>(std::move(options), cache_directory, preparation_admission)) {}
SourceDiscoveryIndex::~SourceDiscoveryIndex() = default;
Json SourceDiscoveryIndex::query(const RuntimeOptions& binding, const std::vector<std::string>& queries) {
    return impl_->query(binding, queries);
}
Json SourceDiscoveryIndex::context(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::with_relations);
}
void SourceDiscoveryIndex::persist_prepared_cache(const fs::path& cache_directory, SnapshotLoadLimits limits) {
    impl_->persist_prepared_cache(cache_directory, limits);
}
void SourceDiscoveryIndex::persist_published_cache(const RuntimeOptions& destination,
                                                   const fs::path& cache_directory) {
    impl_->persist_published_cache(destination, cache_directory);
}
std::shared_ptr<const GenerationAdmission> SourceDiscoveryIndex::persist_published_copy(
    RuntimeOptions destination, const std::string& expected_snapshot, SnapshotLoadLimits limits,
    const fs::path& cache_directory, PublicationObservation& closing_read) {
    const auto& candidate = impl_->options;
    require(candidate.generation_admission && !destination.generated_snapshot && generated_index_available(destination),
            "source-discovery-binding-mismatch");
    PublicationObservation observed;
    observed.snapshot = load_verified_snapshot(destination.out_root, limits.maximum_payload_bytes, limits.maximum_file_bytes);
    require(observed.snapshot.snapshot_id == expected_snapshot, "source-discovery-snapshot-changed");
    destination.generation_admission = candidate.generation_admission->bind_published_copy(
        candidate, destination, observed.snapshot);
    impl_->persist_published_cache(destination, cache_directory, &observed);
    closing_read = std::move(observed);
    return destination.generation_admission;
}
Json SourceDiscoveryIndex::preparation_metrics() const {
    return impl_->preparation_metrics();
}
Json SourceDiscoveryIndex::query_at_snapshot(const RuntimeOptions& binding, const std::vector<std::string>& queries) {
    return impl_->query(binding, queries, {}, true);
}
Json SourceDiscoveryIndex::context_at_snapshot(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::with_relations, true);
}
Json SourceDiscoveryIndex::selected_context_at_snapshot(const RuntimeOptions& binding, const std::string& query) {
    return impl_->query(binding, {query}, SourceContextScope::selected, true);
}

Json discover_source_candidates(const RuntimeOptions& options, const std::vector<std::string>& queries) {
    validate_queries(queries);
    for (const auto& query : queries) validate_source_discovery_query_budget(query);
    SourceDiscoveryIndex index(options);
    return index.query(options, queries);
}
}  // namespace shin::context
