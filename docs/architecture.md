# Architecture and scope

This guide describes the search and indexing architecture in dev.171.
For installed behavior, check the [published preview](README.md#current-preview)
and the component versions in your kit. The [glossary](../GLOSSARY.md)
distinguishes qualification, availability and coverage.

| Follow a request | Implementation and checks |
| --- | --- |
| Select a project | [Authority](#authority-and-state-boundaries) and [source scope](#source-scope-and-output-limits) |
| Find an answer | [Lexical candidates](#lexical-candidates-and-scoring), [English questions](#english-questions-and-static-relationships) and [source excerpts](#selecting-source-excerpts) |
| Follow a dependency | [Static relationships](#declarations-and-dependencies) and [numbered reads](#fragment-delivery-and-follow-up-reads) |
| Observe an edit | [Worker scheduling](#refresh-scheduling), [resource limits](#cpu-memory-and-disk-admission) and [incremental indexing](#incremental-indexing) |
| Read during an update | [Verified sources](#source-access-during-an-automatic-refresh), [reader preparation](#reader-preparation) and [publication handoff](#publication-handoff) |
| Diagnose a wait | [Refresh deadlines](#refresh-deadlines-and-diagnostics), [freshness timings](#freshness-timings) and [service scheduling](#service-event-loop) |
| Recover a task | [Checkpoint and resume](#checkpoint-and-resume) and [activity history](#activity-history) |
| Locate the UI | [Desktop and terminal ownership](#source-layout-and-ui-ownership) |

## Components

**Core** owns file discovery, indexing, retrieval, evidence formatting and its
standalone CLI. Managed projects discover eligible text under their selected
folder. Standalone profiles can select explicit inputs and strict developer
checks. Supply an external `--out-dir` on standalone builds. Core reads grant
no publication or execution authority.

**Observer** owns local project observation, bounded local state, and persisted observation formats. Optional native tools include the `shin-ce` project CLI and terminal monitor, the stdio `shin-mcp` adapter, usage collection, and the desktop Monitor. Observer can use Core source discovery for local source queries. The optional macOS local kit is described in its packaged `local-kit.md` and `native-client-setup.md`.

**Shared code** contains versioned protocols and operating-system support. It does not grant project, publication, or execution authority by itself.

## Authority and state boundaries

Managed discovery uses the project root, the kit's safety and resource limits,
and project ignore rules from `.gitignore` files and the optional root `.shinignore`. Generated indexes and caches live
outside source. Observer connections are explicit and project-bound. The user
registers projects and chooses the agents with access. Existing output owned
by another publisher requires an explicit ownership decision.

Extracting a kit does not configure client credentials, edit client settings, or register an operating-system service. The macOS installation and service commands are explicit per-user operations. The Windows MSI design uses an elevated machine host to supervise separate unelevated user runtimes; its installation and lifecycle qualification are separate from source testing. Project authority remains with the user runtime, not with the UI or installer.

## Platform and release scope

Core and Observer provide CMake source routes for macOS, Linux and native Windows x64. Windows adds adapters to the same engine, profile registry, freshness checks and versioned protocols. Private storage uses Windows file identities and ACL checks, local transport authenticates named-pipe peers, and worker lifetime is bounded through Job Objects. These adapters preserve the shared authority and refusal contracts.

Published previews provide a macOS Apple Silicon kit and Windows x64 ZIP/MSI
packages. The project-owned Homebrew tap builds the complete macOS application
from source; Linux/WSL2 provides an Ubuntu 24.04 x86_64 terminal archive and source
builds without a native desktop host. The unified CI qualifies each platform
independently: its own Core and Observer jobs and exact-package checks must pass
before that platform's assets are published. Hosted package tests remain
separate from interactive desktop and installed SCM lifecycle checks. See the
[platform capability matrix](README.md#capabilities-by-platform),
[Windows scope](windows-desktop.md) and [build guide](building.md).

[Core](../VERSION) and [Observer](../observer/VERSION) have independent
source versions. The [product manifest](machine/shin-context-engine.manifest.json)
describes the source. Each published platform requires a separate package receipt.

## Current capabilities and agent integration

The architecture exposes search, bounded Brief and task-oriented Pack retrieval,
snapshot-pinned batches, source inspection and reading, and change-aware evidence.
These capabilities share Core's provenance, freshness and output-budget contracts.
Brief, Pack, Eval and Diagnose use the same retrieval decision to report how
the query matched. The decision identifies the search mode and matching policy
independently of the result's presentation.
Agent integration uses native MCP or an explicit CLI adapter. The agent still owns
task execution and conversation memory; a retrieved instruction cannot grant it
publication or filesystem authority.

The kit follows changes to files in a registered folder automatically. Shin
owns algorithm and resource regressions. Standalone Core fixtures can use
`mustEvidence`/`mustNotEvidence` checks to inspect selected display fragments in
both Eval and Pack-eval. Paths and lexical coverage alone do not prove an answer.

### Lexical candidates and scoring

A request-owned retrieval plan accounts for repeated and rejected attempts and
bounds optional work. Declared document replacements/amendments qualify individual
fragments and add related current owners under existing output and safety budgets.
Cycles, drafts and incomplete relation inventories remain explicit uncertainty.
The [lexical contract](machine/lexical-retrieval-v1.json) owns these rules.

Core stores sorted UTF-8 terms in groups of 16 in `terms.lex`. Each group
starts with a full key. Later entries encode the shared byte prefix and the
remaining bytes. The reader reconstructs the full key before validating UTF-8.
A length lets a lookup skip long posting lists, and a five-bit mask identifies
which lists have rows. Each request can advance within a group using a 1 KiB
window. Full validation reads the stream again and checks every key, offset,
row number and logical byte limit. This representation preserves the graph,
source ranges and candidate budgets.

For a query that requires matches in at least `k` groups, the candidate
planner chooses an execution strategy separately for each row store.
An alias or phrase can contribute at most one vote per group. With `n`
nonempty lists, every qualifying row must appear in at least one of the
`n - k + 1` shortest lists. If probing those rows costs fewer estimated
comparisons than visiting every posting, the reader checks their membership
in the other lists. Otherwise it counts votes in a bounded byte array for
a dense ID range or a hash table for scattered IDs. The estimate changes
how the reader computes the set. Group coverage, candidate counts, cutoffs
and the fallback for incomplete postings stay the same.

On a verified resident snapshot, a lookup beyond the first 64 rows of an
offset table of at least 32 KiB can prepare a directory of byte positions.
One reader checks the row sequence and records every 64th position, up to
4,096 entries per table. Readers of that snapshot share the directory and
keep separate cursors. Smaller, irregular or over-budget tables retain
the bounded sequential reader. Every selected row still needs an offset
and a valid byte range. A new snapshot owns new directories. The generated
files and the disk reader require no format change.

When replacing a preceding generation, the integrity check can hash its
opaque lexical artifact and verify the complete output inventory. A reader
requires the current generator and dictionary format. Automatic preparation
rebuilds from the project's files and records the kit identity together with
the new snapshot after qualification.

Core also recovers ordinary prose split across Markdown sections
when a shorter query initially returns incomplete context from one document.
With one record per file, an allowed section representing a more complete
document unit can replace its shorter typed summary. The selected unit keeps
its own status, authority and provenance; independent source facts and restricted
evidence types cannot borrow its coverage. The engine handles this layout change
without aliases, repeated query headings or profile edits.
When a summary and section duplicate query context, a complementary section
from the same qualified document unit can use the existing slot. Already selected
fragments move forward without duplication, preserving useful evidence when a
Pack has a smaller final budget. Compact excerpts
focus on matching published body text under their byte bound. Full-coverage Pack
checks still require the words in actual delivered records; document corroboration
alone cannot make an incomplete answer complete.

Each indexed Brief execution owns bounded scoring reuse across its retrieval
passes. Exact row contents and prepared query groups identify reusable work;
the original minimum-group threshold still applies at each call. Retention is
limited to 1024 rows and a conservative 4 MiB payload estimate per query.
Exhaustion continues normal scoring. Nothing survives the query or substitutes
for admission, source verification or safety checks. Full Brief/Eval diagnostics
separate computed and reused scores from the unchanged logical visit counters.
The estimate describes retained scoring data, not process RSS.

The document coverage planner reuses complete fact scores from earlier
passes. Preliminary plans retain new scores for later ranking passes.
The final coverage pass can score standalone source facts with the field
table alone on a cache miss. Document facts still use the row cache
because following lifecycle relations can revisit them.

Brief also prepares a small exact-key plan for the same immutable query
groups. It deduplicates raw, normalized and compact spellings using the
indexer's signal rules. When a fresh field needs a vocabulary, the normal
lexical extractor streams keys into a 64-bit match set. It can skip adjacent
word pairs when none of the requested spellings contain a space. For each
eligible byte length the plan records a mask of first bytes. A missing bit
rules out that key. Every possible hit still requires exact comparison.
The scorer verifies phrases and paths and applies the original thresholds, aliases
and tie order. Prefix queries, more than 64 distinct eligible keys, changed
groups and caller-owned fields use the full matcher. This limit selects an
implementation and never drops a query term. The plan and its projected
field vocabularies expire with the request. They contain no reusable project
or snapshot access decision.

The plan can rule out a field for one query group before matching it.
For each of the first 64 groups it intersects the byte masks of every
spelling of every alias. An ASCII field of at most 96 bytes can skip that
comparison only when it lacks a required bit. ASCII case pairs share bits.
Collisions leave the exact matcher in charge. Longer fields, non-ASCII
fields, groups with a non-ASCII spelling and later groups bypass this filter.
If every group is impossible, Brief skips constructing the field's scoring
state. The remaining fields keep their relative order for tie breaking.
Indexing and callers that prepare their own fields still see every field.

Several aliases can share one necessary substring. For example, a field
that lacks `client` cannot contain `clients` either. The plan can test the
shortest compact spelling once when every alternative contains it and
all use the same bounded ASCII probe. This applies to groups of 2–255
alternatives among the first 64 groups, with nonempty compact spellings
up to 32 bytes and fields up to 16 KiB. Only a miss rules out the group.
Hits still require the original word, phrase or path checks in alias order.
Unicode fields and prepared vocabularies keep the ordinary matching rules.

For bounded compact probes, the reader tests two bytes at 16 possible
starting positions together. It checks the first byte and initially
prefers the rightmost byte that differs from it. A possible match
triggers an exact search across just those 16 starts, including the full
key at the last start. If none matches, the reader rotates the second
offset for the next block. Short tails use individual comparisons.
A separate check for a complete ASCII word scans both cases of the
initial letter in one pass over the original field. It verifies both
word boundaries, including identifier transitions, and the full spelling
before accepting a direct match.

The 16 KiB limit bounds temporary folded text per field. Larger fields
use streaming checks for each spelling, so multiple lookups can cost
more than repeated searches in one folded string. Neither route truncates
the field at this threshold.

Different rows often repeat a path, record type or identifier reference.
After the first eligible row computation, the exact-key plan can reuse these
comparisons in a 64-slot table charged to the same 4 MiB budget. The table
owns up to 96 bytes per spelling and records scores, including zero, by
query group. A hash selects a slot. The field kind, weight and every byte
must match before reuse. If a comparison prepared a vocabulary for later
groups, a hit restores the same projected keys. Longer fields, more than
64 groups, caller-prepared fields and queries without an exact-key plan
use ordinary scoring. The table never retains a source row or a query
result across requests.

Brief checks up to 256 identifiers per fact for duplicates in a fixed table
of positions into the decoded row. Equal hash slots require exact string
comparisons. For each fact category, Brief counts matches and duplicates
before comparing the borrowed row with the last retained hit and the
per-path limit. Only contenders need an owned copy of the ranked evidence.

For indexed Brief and coverage planning, a resident reader checks the
offset, byte limit and end of file before decoding a slice of its immutable
snapshot. Empty slices are rejected. Within one pass, the first matching
fact for an ID retains a reference to its encoded bytes and the decoder for
its store. A repeated ID triggers decoding of that first row once. All
rows sharing the ID are then compared by full decoded value, including
source ranges and provenance. File reads and sequential scans use owned
rows because their input buffers are temporary. These references expire
before the pass returns. Selected evidence owns its contents.
The ordinary indexed pass releases its duplicate keys before subsequent
coverage checks. All rows still count toward the same admission and resource
limits.

#### Matching terms and covering documents

Indexing and retrieval share word normalization. In mixed text the
normalizer can process runs of at least 128 ASCII bytes separately at
ASCII whitespace boundaries. Identifiers, combining marks and mixed words
stay together through Unicode normalization and case folding. Normalized
words are rejoined before phrase matching and adjacent key extraction.
Adjacent pairs use views into that single normalized string. During
projected scoring, fields up to 16 KiB can keep it for phrase and identifier
checks on the same row. Larger fields still receive the full checks on
demand. The scoring cache retains scores and their provenance, without
the temporary normalized strings.

The coverage planner maps posting rows to their owning documents with
`document-rows.json`. A forward-only simdjson reader checks the schema,
unique keys, ordered paths, contiguous per-store ranges and totals before
returning the typed index. The input remains bounded at 16 MiB and 65,536
owners. A session can reuse a parsed index only for identical input bytes
up to 1 MiB. Larger inputs are parsed on demand. No parsed owner index
survives its retrieval session.

The generated fact decoder walks the parsed object in the writer's field
order. Each field name must match before the decoder consumes its value.
At the first mismatch it looks up that field and all remaining fields
from the start of the object. This preserves first-key lookup for duplicate
keys, optional fields and reordered rows. Both paths use the same range,
identifier and provenance checks. The cursor lives for one row.

The planner tracks matching term groups for every unit. Section pruning
needs the best evidence by both type and term group. Once the section pass
ends, the planner keeps fact representatives only for the selected route.
Preserving row ranking uses the best fact per type. Extending coverage
uses the best fact per term group. Both routes retain the same scoring,
tie order, provenance and candidate budgets.

A source fact below the ordinary match threshold cannot gain coverage from
another row. When extending coverage, the planner compares such facts with
the same set of matched term groups. Their relative order stays fixed as
other terms are covered. Once one wins, the others add no new groups.
For a request selecting at most K units, the best fact on each of the best
K distinct paths is sufficient. At most K−1 paths can have filled their
per-file allowance before the last selection. Ties use the full unit key.
The planner still scores and counts every match. Ordinary hits and document
units keep their existing selection rules. When the temporary table reaches
its bound, new group sets use exhaustive selection.

### Source scope and output limits

Discovery, publication and retrieval share a 4,096-byte limit on project-relative
UTF-8 paths. Automatic discovery applies exclusions first, then skips overlong
files and prunes overlong directories before reading their contents. Each such
file or subtree counts once in `project_files.overlong_paths`. A rule file may
still govern shorter siblings. Publication rejects an overlong document owner
from any other input, and the reader reports a specific integrity error if it
encounters one in an existing index.

Core also bounds planned section scores before normalizing large
bodies. Complete posting groups establish a conservative membership superset.
A section may skip full scoring only when it cannot enter ordinary/near-complete
ranking or improve any group/type representative in its exact provenance unit,
including the original tie order. Missing/capped posting proof uses normal
scoring. Candidate discovery and optional-work ceilings still account for the
whole admitted row set; full diagnostics report `section_score_prunes` separately.

An oversized fact selection keeps the sequential scan. For a verified
snapshot with complete postings and indexable terms, Brief can reject
impossible fact scores using a request-local bit mask. Each selected fact
sets a bit before the oversized candidate lists are discarded. Distant
row IDs can share a bit, which only adds scoring work. The mask occupies
at most the byte budget of one candidate ID list. Every row still passes
its decoder. Incomplete coverage, prefix matches and unindexed exact paths
keep full scoring. Row counts and resource assertions stay unchanged.
Fields longer than 96 bytes can be indexed in segments. A long path with
whitespace, including a space generated from a hyphen or underscore, can
still score by whole-path equality. These aliases prevent posting-only
selection and rejection by the scan mask.

Compact Pack output uses unindented JSON. The CLI, Pack
evaluation, benchmark and telemetry share its serializer, so byte ceilings measure
the emitted representation before the record-terminating newline. Evidence,
verification, completion and receipts remain identical to the full projection.

The MCP adapter can pin a follow-up snapshot for one real session and project after
a successful query. An explicit snapshot remains strict; overlapping queries,
unknown identities and a new connection require a snapshot or fresh query.
`context_result` distinguishes delivered evidence from availability, with measured
latency and process-scoped memory. These features are included in the
[current preview](README.md#current-preview). Answer correctness is assessed separately.

The stdio adapter uses the SDK response worker for both successful tools
and errors. On completion, the tool signals that worker. The worker checks
the pending futures under the queue mutex before sleeping, so completion
before enqueue or during a scan cannot cost a polling interval. The SDK
timer remains available for other asynchronous handlers. Delivery, cancellation
and the release of admission slots still use the original response path.
The [SDK build](../shared/cmake/Mcp.cmake) applies this change to the pinned
sources in the build directory. It participates in the adapter contract.

For a repeatable latency check, pass `--mcp-samples 20` to the
[installed service probe](../tests/tooling/probe_installed_local_service.py).
It times extra diagnostic calls on the first project's warm connection.
The probe rejects refusals and snapshot changes. The optional `warm_mcp`
summary stores p50 and p95 in milliseconds. Wall time includes the local
RPC and the cost of writing and decoding MCP frames. The time outside
the RPC also includes client scheduling. Percentiles are computed for
each metric independently and cannot be added together.

Managed projects admit eligible text regardless of extension. A CSS, SCSS,
HTML or Razor result identifies a bounded source range. Use the browser,
template engine or compiler to verify its runtime effect. Check `source_scope`
for omissions before inferring that an implementation is missing.

### English questions and static relationships

Shin uses English for agent questions and documentation.
Users can speak to their agent in any language. UI locale does not affect
retrieval. Identifiers, paths, diagnostics and source literals keep their
original spelling, including non-ASCII text.

The source reader invokes SQLite's built-in FTS5 tokenizers directly.
It consumes `unicode61` tokens in source order for search direction and
adjacent technical terms. For BM25 it selects the first spelling of each
Porter stem and orders the stems consistently. The request owns the query
text and its expansion. It creates no temporary vocabulary tables.
When scoring descriptive fragments, a query-local mask rejects stems
whose initial byte and length cannot match a query term or an alias.
Collisions still require an exact stem lookup. Identifier matching consumes
tokens in order, including unmatched tokens that break adjacency.

The immutable chunk table uses an FTS5 auxiliary function for unweighted
BM25. It counts each phrase directly from its positions and scores the
phrases in SQLite order. A reader can reuse the token count of each row.
Each reader fills them on demand from FTS5, using the verified row order
for sparse incremental IDs. The table costs two bytes per chunk, at most
128 KiB charged against the 4 MiB SQLite page-cache target. Counts that
do not fit are read directly. Temporary routing fragments use SQLite’s built-in BM25
because a subsequent question can assign the same row ID to different text.

For up to 16 single ASCII alphanumeric terms the reader can rank a first
window from in-memory posting lists. FTS5 supplies each missing list in
row order. Only complete, nonempty lists enter the dictionary. A posting
stores a dense row ordinal and the term frequency in four bytes. The
reader maps the ordinal back to the verified row ID before delivery.
Weights, scores, cursors and the 128-row scoring block are request-local.
The dictionary and postings share at most 1 MiB charged to the same
page-cache target. Capacity is checked against the worst case before
scanning. Recycling happens between requests. Phrases, additional compound
identifier expressions and over-budget requests use the SQL ranking path.

The durable FTS5 table still receives incremental changes. Every published
reader starts with an empty posting cache, including after a one-file
change. No cached list crosses a snapshot boundary or goes to disk. The
first lookup reads only the requested postings from the updated table.

Both paths keep a bounded prefix of the BM25 results. If too
many high-scoring rows come from the same files, the reader continues in
SQL in the same order, using the row ID to break ties. The continuation can reach
the last match. The limits on scored excerpts and delivered results still
apply. See [lexical code search research](https://aclanthology.org/2021.nlp4prog-1.10/).

For large projects the immutable table holds file vocabulary. Several
rows can point to one file. The reader counts distinct paths and checks
for another match beyond the shortlist before reporting complete coverage.
The first 65 ranked rows are an optimization, not a coverage limit. The
reader still verifies at most 16 files per question.

Each selected file is reopened, checked against the published hash and
verified before refinement. Within one snapshot the reader can reuse a
verified file's partition by storing each chunk length and fallback flag
in two bytes. The directory and lengths share 64 KiB of the page-cache
target. When a completed parse reports a syntax error, the reader can
reuse the full text partition with its fallback labels. A parser failure,
cancellation, traversal limit or incomplete partition cannot supply these
cached ranges. Changed sources must pass qualification again.

The reader expands compound identifiers in a path once per file. Each
fragment gets the original path, original bytes, path terms and fragment
terms in the same order, including repeated spellings. The scratch buffer
belongs to that file and is overwritten for each fragment. When a name
is optional, the scorer checks for independent evidence in masked code
before scoring declarations. A required name still gates selection unless
a verified alias supports the match.

The reader ranks fresh projections in a temporary FTS5 transaction. Rolling back those
inserts after ranking leaves the empty table ready for the next question.

The distinction between [grammatical subject](https://universaldependencies.org/u/dep/nsubj.html)
and [agent in a passive clause](https://universaldependencies.org/u/dep/obl-agent.html)
matters for a call graph. “Who calls X?” looks up uses of X. “What does X
call?” and “Which functions are called by X?” look for edges owned by X.
Shin recognizes a bounded set of patterns. It does not run a general
dependency parser. An ambiguous owner cannot establish an outgoing call.
Negated questions receive lexical results without a positive usage count.

For a named script definition with resolved edges, a query can select a
declaration and a second window around a requested member or route.
For example, a question about `router.get` and `/items` can prefer the line
containing both to an earlier call for another route. These excerpts use
the existing per-file and overall budgets. The selected-only refresh
route cannot introduce graph-derived windows.

For descriptive implementation questions, the reader inspects at most 96
distinct verified fragments for ranking. It first checks adjacent words in a
function name using the index's Porter tokenizer. For example, “Where are
invoice rows compared?” can find `compare_invoice_rows` among many callers.
A diagnostic needs support in the surrounding code. Up to two files with
strong evidence can lead the lexical results.

For a question about a single operation, the same inspected fragments can
also supply one supporting statement. The reader uses the question's
existing word stems to distinguish the action from its object. For example,
“Where is the retry count incremented after clearing the queue?” favors
`++` on a retry counter. Clearing the queue describes when to increment.
The reader skips ambiguous actions and top scores tied across files.

The reader scores both sides of the operation in masked code and checks
nearby terms for independent support. A loop condition cannot supply the
operand of a separate update. For a call or comparison, a simple assignment
immediately above it can explain a bare argument. A nearby guard such as
`if (items.empty())` can help when the question asks about an empty
collection. If the question names no stronger operation, an explicit
empty or zero test can support a match. An assignment of a named bound
to a setting can also explain a limit. These two hints refine only the
leading file. A guard at the very start of a fragment can use a bare
variable's adjacent initializer from the preceding fragment only when
both were already inspected and meet at exactly the same byte in that
file. No extra files or fragments are read.

An eligible fragment can take the second position while the first stays
in place. Overlapping ranges are skipped. If a secondary lexical result
already covers exactly that fragment, its text can get delivery priority
without changing the order of the candidates. The same eight-candidate,
two-per-file and delivery limits apply, so lower-ranked context can change.
This is a ranking hint. It cannot prove a dependency or a runtime effect.
Questions about a callback count or budget can ask for a guard in the implementation.
Explicit requests for sites passing callbacks retain the function-value route.

For JavaScript and TypeScript, declaration hints also cover named functions
with destructured or default object arguments and arrow bindings with simple
type parameters or return types. A short binding that covers only the object
of a longer question gets less weight than a matching operation. The reader
masks comments and strings, including multiline templates, for these hints.
Only the original verified source span can be returned. Hints add no graph
edges or usage counts.

When that check finds no strong match, a bounded second search can recover
an implementation that uses different terms. For example, a question about
deleting duplicate parcels may refer to `depot.erase(cloneParcel())`.
This form of [query expansion](https://www.cambridge.org/highereducation/books/introduction-to-information-retrieval/669D108D20F556C5C30957D63B5AB65C/relevance-feedback-and-query-expansion/5E091B8DB4CFEC80BEFE240208EDFB70)
groups English engineering terms by meaning. A family contributes once per
field. Original stems have more weight than alternatives, and terms common
in the matching rows have less influence.

A [SQLite FTS5 auxiliary function](https://www.sqlite.org/fts5.html#custom_auxiliary_functions)
reads posting lists without copying source bodies. Nearby matches within
the same file help find a candidate. Its own masked code must still match
two different groups, including at least one original stem. Names, terms in
the same statement and the filename can strengthen the score. The first
lexical excerpt stays in place and up to four other files can compete for
the remaining slots. Large projects use the same grouping to choose up to
four of the 16 files when their initial file window overflows.

For identical text and code fields the scorer can tokenize once and keep
both field weights. A comment or string removed from the code field still
requires independent evidence in the remaining code. On POSIX, a group
of reads within a verification phase can share an open root directory.
The reader checks the root identity and access again, opens each file,
checks its current bytes against the snapshot and releases the directory
when the phase ends. No file body or permission decision carries over
to another request.

A simple type alias such as `using Hub = Harbor;` or a named import such as
`import { Harbor as Dock }` can help a question about a harbor find code that
uses the local name. The reader collects up to eight bindings per file from
the lexical fragments it has already inspected. Conflicting definitions
disable the affected hint. Overflow disables hints for that file. Another
original query stem must appear in the candidate code. This is a local ranking
hint with no effect on symbol resolution, caller counts or access.

#### Project terminology

During indexing, Shin extracts project terminology from the same verified
sources that produced the syntax records. A guide that spells out
“Deferred Boarding Permit (DBP)” can help a later question about issuing a
permit find `issueDbp`. The initials must agree. Conflicting expansions
cancel each other. Other clues include an inline name in a current guide,
a comment directly above a declaration and a test title whose subject
resolves to the same name and line in the source graph. A setup call alone
cannot identify what a test checks. Separate test titles vote independently.

The optional `source-glossary.tsv` belongs to one verified publication.
It contains source ordinals, declaration ranges, names, normalized terms
and a compact set of operations observed in the first 1,024 bytes of a
function. For example, a check on the first character and comparisons
against digit boundaries can help locate a rule about leading numbers.
The extractor masks comments and strings. It can retain the kind of a
character compared in code, without storing the original literal.
A function declaration by itself cannot establish a call to that function.

If multiple functions perform similar work, the name of a resolved direct
caller can help distinguish them. The lookup discards this clue when two
callers have different locations, even if they share a name. It ignores
calls from tests in this step. No operation is attributed to another
function through a call.

An incremental build observes the current original bytes even when
reusing extracted declarations. It rebinds clues against the current
documents and graph. A cached reader uses the glossary from the admitted
snapshot. The glossary has a shared limit of 48,000 rows and 4 MiB.
The writer first drops the optional declaration locations as a group.
If the vocabulary alone exceeds either limit, it omits the glossary.
The reader discards the hint if its word index would exceed 240,000
postings. No project configuration is required.

In `source-glossary-v3`, rows starting with `@` follow the vocabulary.
They bind a file ordinal and a declaration line to a syntax range, span
hash and name. The reader keeps offsets into the verified publication.
These rows have no vote in term matching. A short action and object
question can identify a unique two-part name in the vocabulary if the
action belongs to the same word family and the object stem matches
exactly. On a routed project this cannot bring another file into scope.

For descriptive questions, a compact lookup can nominate one declaration
before files are opened. The primary name or description match needs at least three
concepts including two original stems. A complete short name can borrow
one additional original stem from its filename. A term occurring in more
than 512 entries cannot nominate a declaration. A tie between declarations
or a shortlist above 2,048 entries cancels the hint.

When neither the primary lookup nor the behavior checks identify a target,
the reader can use an ordered phrase in a single declaration name. For
example, a question about weighing lunar crates can suggest
`inspectLunarCrates` for inspection. The phrase must cover at least two
distinct original stems, at least half the query concepts and all but one
outer word of the name. Reversing the words or combining separate phrases
cannot supply this evidence. Competing matches cancel the suggestion.
The name provides a location. It cannot prove what the function does.

An implementation description can end at a partition boundary. The reader
can include the next declaration line with the matching comment when two
distinct question stems occur in the comment and one indexed declaration
starts immediately below it. The original bytes must be contiguous in the
same file and snapshot. Both spans pass hash checks and the complete line
must fit alongside the original excerpt in 1,024 bytes. The reader reserves
at most one of the 96 fragment inspections for this step. It keeps the
original rank and skips a declaration already covered by a later excerpt.

#### Python definitions and tests

For Python, an exact definition question can reach a function with no
resolved incoming calls. If the graph has no matching target, the reader
checks a complete posting for the exact, case-sensitive name in the
published glossary. Multiple indexed locations cancel this hint. The
reader verifies the name and signature with Tree-sitter in the verified
source at the recorded line. A decorator can occupy that line. Typed
signatures, nested defaults and async functions use the same syntax check.
The glossary is selective, so this lookup cannot establish global uniqueness.

When a selected excerpt matches a Python docstring, the reader can show
the missing header and the first statement after the docstring as separate
excerpts. Only a leading literal text expression qualifies. Assigned,
formatted and byte strings cannot supply this hint. A later selection
needs a unique best match with at least three original concepts covering
half the question. The reader parses up to 4,096 bytes per prefix.
Header and statement excerpts each use at most 24 whole lines and
640 bytes. Two related parts must belong to the same declaration.

After graph evidence, an overlapping function can also supply a missing
range of whole lines within 1,024 bytes. The reader probes at most 64
location records and checks at most four overlapping ranges in already
opened files. Each range must match its source hash and fit in
4,096 bytes, or 16,384 for Python. A condition question keeps its lexical
ranking. Selected-only refreshes skip this enrichment. If space remains,
a selected implementation excerpt may finish a clipped boundary line
within 1,024 bytes. The delivered body carries its own coordinates and
hash. The ranked locator remains unchanged.

A complete selected test can point to an implementation through an
existing resolved call. The question must contain the full test title
and the callback must identify a single asserted producer. Competing
examples, ambiguous targets and explicit requests for tests skip this
step. The graph and delivery limits still apply.

#### Matching behavior to declarations

Behavioral matching runs when there is no terminology winner or dedicated
API lookup. The reader separates the subject of a question from the
operations in the code. The word “caller” in a description of what a
caller receives does not by itself request a list of incoming calls.

The ordinary ranking requires two distinct operation groups, including
a specific operation. With only two, both must be specific. The reader
examines names for up to 64 candidates. A specific operation in the
function name can confirm a candidate. A general verb such as
`enumerate` only suffices when the code covers all requested operation
groups and there are at least three. An independent subject in the
function, filename or unique caller can also corroborate three groups.
An exact term in the name has more weight than a synonym. Multiple
spellings in one name count once. A lead of less than four points or an
oversized shortlist cancels the hint. These clues can locate source for
inspection. They cannot establish a runtime result.

Two additional checks use evidence local to the declaration.

- A compound name can identify a subject when two of its categories
  match the question and the body confirms at least three groups. At
  least two body groups must be independent of the name. For example,
  a validator for a structured identifier can check emptiness, length
  and rejection. The name alone establishes none of these operations.
- If ordinary ranking finds no qualifying shape, a single requested
  specific operation and a distinct predicate can qualify together.
  The declaration or filename must independently name an exact subject
  from the question. Two data types alone cannot establish a predicate.

Each check requires a unique match. The reader still verifies the
operations in the returned bytes and retains the same result limits.

The lookup shares the existing file and fragment budgets. The reader
verifies the exact declaration in masked code at the proposed line. It may
complete a split signature from the next contiguous partition within the
same 1,024-byte window. When the exact incomplete partition is already
selected, the verified window takes its place at the same rank unless it
overlaps another result. A behavioral excerpt ends within the declaration
and must still contain all the operations that justified selection after
clipping. If a lexical result already contains those bytes, the reader can
promote it without duplicating the source. Selected-only reads skip this
lookup.

The reader also gathers clues for one question from the current project's
indexed text. For example, a guide may say that departing
travelers receive a paper voucher through `issueStub`. A question about
paper vouchers can reach that exact definition even if the function body
uses different words. A two-column Markdown table can pair a marked name
with its description. The reader keeps rows separate and skips tables
with multiple data columns.

Test descriptions can supply the same kind of evidence. For example,
`expect(attachTag(item)).toEqual(buildResult())` points at `attachTag`.
The reader can also follow a local constant to its producer, a single
callback assignment to an asserted local, or a direct assertion in a
Python test whose name describes the behavior. Tied
subjects cancel the hint. A nearby input producer can appear in the same
verified excerpt. These are lexical hints about a possible implementation.
They do not add graph edges or indicate that a test passed.

A matching assertion can point to an exact call in the current source
graph. For example, a test might import `applyCredit` as `allowClaim`.
When the alias and the call are visible together, the reader checks the
resolved name, file and declaration line. An unrelated declaration named
`allowClaim` cannot satisfy that binding. A descriptive query can also
identify a caller by at least three matching words in its name. If the
question gives all three to six words of a compound name in order, one
separate dependency word can be left out of the coverage denominator.
The reader must still verify the name and declaration line in the verified
fragment. If that owner has one distinct resolved call or constructor target, its definition
can contribute a verified excerpt. Before assigning the last file slot,
the reader can open the proposed caller inside the same window. It checks
for homonymous owners across the published graph and declaration index,
including outside that window. A competing owner, multiple targets or more
than 512 outgoing records on the file disable this hint. For a typed script
binding with a complex signature, the reader can parse the complete verified
declaration again within the 1,024-byte window. The exported name and line
range must agree with the resolved call. The reader uses only the current
snapshot and skips graph hints on selected-only refresh reads.

A description can rank a use site above a definition whose name does not
appear in the question. After collecting the regular context, the reader
can follow one distinct resolved cross-file call from the leading
excerpt. The call site must be inside that excerpt. Its graph record must
identify a syntax declaration by file, name and exact line range. Repeated
calls to that declaration count once. Competing targets, a file with over
512 outgoing edges, incoming queries and partial refresh reads disable this
step. An import alone cannot supply the declaration.

This candidate uses the remaining relation and related-body budgets. It
keeps the original eight-candidate order and carries the actual source line
in the outgoing relation. The reader reuses a file already verified for
the query when possible. A new read must pass the same snapshot, byte and
range checks. A large declaration can still be omitted.

#### Caller and callee direction

Direction matters for direct calls. “What does `issueTravelPass` depend
on?” asks for calls made inside that function. “What depends on
`issueTravelPass`?” asks for call sites that resolve to its declaration.
The reader also recognizes passive forms and a complete compound name
written as three to six words in order. A vocabulary match must agree
with the graph on the declaration file and line. If the vocabulary omits
a typed binding, an incoming call from another file and an outgoing
owner at that exact location can establish its spelling. A tie cancels
the hint. For an exact identifier with an unused homonym, a
`path-scoped-call-owner` window reports the single proven owner's calls.
Calls from two different owners are never combined. Incoming sites bind
their target by name, path and declaration line.

If the owner calls a single helper in another file, the reader can rank
the helper's declaration alongside the caller. When the verified ranges
are identical, the selected body carries the call location once. Separate
edges remain available in the graph. The same file, fragment and response
limits apply. Direct source calls do not establish transitive or runtime
dependencies.

For native sources an assertion can give a direct call a descriptive
message. A second, file-local lookup can follow a compound function name
that matches at least two concepts in a relevant statement. It requires
a single observed definition within the same file. A signature at the end
of a partition may borrow an opening brace from the next contiguous
partition after both byte ranges pass verification. The excerpt still
fits in 1,024 bytes. Local spelling matches provide search context and
cannot establish runtime dispatch or resolve overloads like a compiler.

The surrounding explanation must match at least three concepts, including
two original query stems. Up to four compound names can be checked against
the same snapshot. A quoted field or diagnostic code needs another matching
term in code. Ties across files, incomplete target probes and unsupported
spellings produce no extra result. The check is a lexical hint. It cannot
prove which overload runs or whether the description is current.

At most six descriptive fragments from tests, guides or callers and ten
additional reference probes share the existing 96-fragment ranking limit. The reader keeps
all previously selected lexical descriptions and fills any remaining slots
from existing posting lists for terms that appear together. This can recover a
guide buried under repeated keywords. Large projects can use one of the
16 file slots for a guide, test or caller and another for its suggested
implementation. For helper questions the file vocabulary can match
three to six adjacent query terms joined into an identifier.
Each selected file still passes normal live source verification.

If a popular name has too many occurrences to inspect, the reader asks
the positional index for declaration prefixes such as `function` or
`class` next to the strongest names. The narrower lookup must fit in
full. Code must still contain a matching case-sensitive declaration after
removing comments and string literals. Equally strong candidates in different files cancel promotion.
These additional clues expire with the question.

### Selecting source excerpts

A question can describe an operation without naming its API. For example,
“How do multiple threads share a lazy resource?” can find a call to
`std::call_once`. The reader checks a small engineering glossary for both
the subject and a constraint. If exactly one mechanism fits, it looks for
both a marker and supporting terms in the same source fragment. The term
search uses at most 32 locators and opens at most eight additional fragments
within the same 96. A large project can spend one of its 16 file slots on
this check. A reference discovered in project documentation takes priority.

Yes/no questions about behavior use the same implementation search as
questions starting with “how”. Explicit dependency requests, short lookups
and exclusions keep their own routes. If no mechanism matches directly,
a phrase such as “several workers” can supply one missing concept. A
separate term must still support the other side of the operation. These
cues never expand the literal query or create a relationship. Previously
observed predicates can rule out a candidate before opening its text.
A missing observation carries no such information.

Some descriptions, such as reading a stream in pieces, need evidence
inside a single function. The reader checks the declaration range in the
published glossary, skips parameter defaults and looks for a matching
operation in the masked body. For a rejection, the condition and the
failure branch must agree. A path check can also return the predicate
directly. The reader can recognize a separator comparison while keeping
the literal text masked. A name or a filename can help rank a match only
after these checks. Ambiguous ranges and tied declarations supply no hint.

For compound operations the reader also compares operands. For example,
checking that a map contains a key and comparing a value must refer to
the same map and key. A lookup across two collections must use the same
key in distinct collections. If the glossary records only the start of
a declaration, selected operations can still qualify from its named
signature and visible body. The reader stops at the closing brace, the
next declaration or the excerpt boundary. These are source clues and
provide no guarantee about runtime values or control flow.

When the signature and operation fall in adjacent partitions, the reader
can spend one of the same eight probes on the preceding partition or
on the continuation of a known declaration. Both partitions
must have matching file and content identities, contiguous offsets and
valid span hashes. The reader keeps complete lines within 1,024 bytes.
If the result already contains one of the two original partitions, the
joined excerpt can replace it at the same rank. This adds no graph edge.

For a question about extracting named fields, the visible window must
include the writes to the same object or the read from a lookup result.
The latter can follow one local alias. A reassignment to an unrelated
value ends that association. A verified detail can replace a longer
partition outside the first three results. This leaves room for the
requested lines when the client applies its own byte budget.

The reader checks the code with comments and strings masked. A short
explanation next to a statement can strengthen a match. When the only API
clue is in that explanation, the statement itself must contain an original
query term. The reader returns the complete comment lines together with the
statement line as an `implementation-detail`. The hint can contribute one
of the eight results, after the first three if present. Equally strong
matches in different inspected files cancel the hint.

When no specific operation fits, the same probe can look for a subject
and a qualifier together. For example, a question about cancelling a worker
may point to an identifier containing `abort` and `thread`. A project term
outside the glossary can serve as a subject when the question also supplies
two qualifiers. Descriptive questions can start with “why”. Explicit graph,
literal and negative requests keep their existing precedence.

The reader counts distinct neighboring subject and qualifier pairs in up
to 128 matched positions per FTS row. A repeated pair earns one vote.
The probe uses the existing 32 locators, eight extra fragments and 96 total
fragments. For large projects it works inside the verified file selection.
The code must support multiple concepts. The reader checks for repetition
in code, a guard with a matching diagnostic, or agreement between fragments
such as a declaration and a use of its exact name. Text fallback also needs
a guard in a recognized programming language. A path, comment or diagnostic
alone cannot qualify a fragment.

A complete block can keep a comment with the corresponding code or show
two checks that report the same diagnostic. Two contiguous fragments of
one file can supply a single excerpt when both sides carry evidence.
These excerpts keep their verified byte range, line numbers and span hash
within 1,024 bytes. Compact views give them the same priority as other
implementation details. The probe can contribute one result after the
leading three. Equally strong candidates in different files cancel the
hint. These associations affect ranking only and establish no call edges.

When the question asks about more than the matched name, the reader can
compare other declarations in the same bounded set. It can also return one
`implementation-detail` from a leading file. For example, the name can
identify a boarding queue while a separate statement releases a seat when
a ticket expires. The reader looks for a cluster of additional terms in
the code. It can join contiguous verified partitions and trims the result
before an existing excerpt. The two excerpts share the ordinary eight
slots. A detail can belong to a different function in the file. It supplies
no evidence of a call between the two regions.

#### Member and implementation windows

For a question about a specific member, the reader can refine the leading
file using the published syntax ranges. A qualified name such as
`WeatherStation.measure` can identify a method even when the file has a
different name. For a descriptive question, the type must also match the
file name. The reader compares the code that fits in each excerpt, including
operations and field keys. It can put a matching helper before the method
that calls it and show the call arguments in a second excerpt. Overloads,
hidden spans and incomplete declaration probes retain lexical ranking.
These excerpts share the existing source budget and add no graph edges.

A repeated record constructor can expose a compound key matching a phrase
in the question. In the leading file the reader can show the matching
entry and its nearby initializer before the code consuming the collection.

These hints apply to descriptive English requests. Quoted literals, explicit
paths, test requests and named graph requests keep their own routes.
A question such as “How do we split a long line without cutting a multibyte
character?” can use the operation hint on the literal route. A test title
can help here only when its subject matches independently and its words
after “without” have the same stems in the same order. This can locate a
loop for inspection. It cannot prove absence of a call or a safety property.
Ranking never writes query text, inferred aliases or usage history back
into the project glossary. A lexical match can still point at the wrong implementation.

An `implementation-window` can start at a function signature near the end of
a partition. The reader can use the following contiguous partition from the
same verified file to finish the excerpt within 1 KiB. The ranking hint alone
cannot establish the function's extent. If the published syntax records give
a unique matching range and its hash agrees, one spare related excerpt can
show the next whole lines inside it. Graph evidence keeps its slots. The
selected-only refresh route never appends this continuation.

### Declarations and dependencies

Core extracts file-local declarations and uses from the accepted syntax tree.
Each generation binds local and imported calls, JSX tags, constructor sites
and function values against its scanned files.
Configuration inputs come from already observed project bytes.
The binder supports relative imports, literal `paths`, `baseUrl`, local
`extends`, direct workspace exports and bounded named or star forwarding.
Type-only bindings, shadowing, competing targets and cycles can prevent
resolution. A changed configuration or barrel updates dependent edges even
when the importer reuses cached syntax. No package manager or compiler runs.

A 64-bit mask per module skips impossible names in a star export. A hit
requires exact binding. For incomplete modules and further star exports
the filter stays open. The resolver examines up to 96 edges, visits up to
64 module/name pairs and follows at most eight forwarding steps per site.
An unknown competing branch prevents a unique result. When every syntax
error is the known TypeScript grammar gap in an optional generic call
such as `const action = factory.withTypes<T>?.()`, the file stays marked
incomplete. Shin records uses in intact top-level statements, even on
the same line. It checks bindings in affected statements for shadowing
but excludes their uses and skips re-export forwarding for the module.

The immutable reader lazily decodes its graph once per publication. Edges
share source and destination paths with the graph's adjacency tables.
The graph shares up to 64 distinct classification strings across edges,
including kinds, statuses, range origins, resolution reasons and the
empty string. Uncommon values beyond that limit retain their exact text
in graph-owned storage. Repeated caller names can share their spelling.
Each edge keeps its own path and declaration line, including for callers
with identical names. The checked relation limit fits in a 32-bit index
for both incoming and outgoing edges.
Unconnected paths have separate storage so they cannot introduce a false
neighbor. The reader validates each row before replacing its display text
with a reference to the shared empty string.
The complete record remains in the verified artifact. Readers
still check live evidence, source exclusions, access and snapshot identity
on every request. Where candidate selection checks a live file hash,
materialization still rereads the file and checks its hash. It masks the
file once and verifies each span and line number before applying response
limits. A candidate-only query performs those checks during selection.
The compact view prioritizes incoming sites for usage
questions, matching declarations for definition queries and the first
ranked excerpt ahead of unrelated whole files. An implementation question
can show a verified referenced definition before secondary lexical windows.
When a question names a related symbol, a selected fragment containing
its use at the recorded location takes priority over other secondary hits.
The view preserves SOURCE numbering and reports any displaced text.

A constrained caller question can show up to two `call-site-window`
examples from one already ranked file. These illustrate a static call
without claiming a complete inventory. The planner rejects compound,
negative and indirect targets for this refinement. Disjoint windows from
the same file remain eligible for delivery. CSS state questions can focus the
leading stylesheet on a single cluster of matching selector rules within
the same excerpt limit. An explicit class or ID attached to the state must
match outside quoted attributes. This requires complete syntax for a stylesheet of
at most 64 KiB. It does not evaluate the cascade.

For a question such as “How does the formatter build labels used by the
calendar?”, the reader looks for the implementation. “Where is the
formatter used?” still asks for usage sites. In JavaScript and TypeScript,
including JSX and TSX, a resolved call in the same file can pair a selected
function with an excerpt showing its arguments. A selected call can also
lead back to a named function. The reader checks the declaration hash,
the verified source and the selected range before spending one of the four
related slots. The compact view favors this pair over whole imported files.
An ambiguous match or a selected-only refresh skips this expansion.

For multi-part implementation questions, Core compares stems in calls
and declarations within the files already selected. It checks the original
lexical spans before refining the excerpts and chooses graph edges from the
delivered ranges. The comparison shares a 64 KiB work budget across verified
sources, with at most 640 lines per code file. It can spend one related
slot on a second requested operation. A unique documentation line listing
two identifiers quoted in these excerpts can provide a compact reference.
The original candidate ranking remains available for audit.

An oversized import may supply an operation window. Its file relationship
does not establish a call to a particular symbol. Four additional file
probes and four related bodies remain separate ceilings. A failed probe
can leave room for evidence from an already verified file. Selected-only
reads during refresh skip operation refinement.

`SourceQueryPlan` binds the requested relation and its target once for
ranking and delivery. An explicit project-relative file limits the declaration
lookup, even when only a different file has callers. A missing target, a tie,
an exclusion or an unsupported combination of targets leaves lexical candidates
available without a direct call count. A file with no observed sites supplies
no evidence of non-use.

Import questions select matching static imports where a declaration is known.
Passing a function as an argument or JSX prop requests value references.
Direct call examples must agree with their declaration's path, symbol and
start line. Selected-only reads still cannot infer links from an older graph.

When a selected body exactly covers a complete related file, Core can mark
the shared body with `also_related`. The compact view keeps its dependency
priority without copying the bytes twice. The marker counts against the
serialized body budget. Locator numbering, omission receipts and byte
limits remain independent of text order.

### Fragment delivery and follow-up reads

In a compact query, `locator_columns` lists the fields actually used in
the response. An optional relationship field is omitted only if no body
contains it. The renderer reserves space for the whole fragments that fit
with full metadata before spending saved bytes on additional fragments.
If grouping adjacent lines makes room for another complete fragment,
Observer can place up to eight lines in one JSON segment of at most 256
source bytes. Each label identifies the starting physical line and byte
offset in the body. Count decoded newlines within the segment to recover
subsequent line numbers. Previously admitted bodies remain visible.
Direct file reads keep individual line labels.
For printable ASCII segments without quotes or backslashes, the renderer
can write the JSON quotes and an optional escaped final newline directly.
The JSON library handles all other segments, including UTF-8 validation.
The receipt still lists every displayed and omitted body. Source coordinates
and hashes remain attached to the same evidence.
Consecutive path-only omissions with the same role and reason can share
one `OMISSION` line. The `paths` array retains complete paths in order,
including repetitions. Omissions with symbol or range details stay
individual. The upstream count covers the original items.

The MCP adapter retains only the numbered locator metadata alongside its
short-lived session binding. A numbered read requires a matching parent.
Core admits all paths against the same snapshot, reads each distinct file
once during materialization and masks it before extracting the requested
ranges. Observer verifies the paths, offsets and both hashes against the
query and checks all participating files before returning the result.

One-shot and resident queries share the context delivery module. It owns source
view projection, response fields and delivery summaries. The bounded renderer
borrows the native evidence during projection and returns its structured
receipt alongside the text. Internal summaries consume that receipt directly.
Callers retain admission, publication locks and final
source/authority verification. Retained partial context keeps its distinct
verification and unknown-delivery semantics.

The resident worker encodes its RPC reply once. The byte limit and worker
metric cover that encoding plus one line terminator, excluding the private
worker envelope. The coordinator validates the incoming frame and adds
reader reuse information before enforcing the outgoing limit independently.
The client checks request identity, versions and outcome before taking
ownership of the result.

Ordinary queries and follow-up reads on a fully qualified resident reader
skip the scheduler journal. Status and explicit diagnostic requests still
sample it. The journal is separate from the live change monitor, authority
checks and source verification required for every retrieval.

### JSX usage and file inspection

For a shared-control question, the source reader can reserve up to four of
eight candidates for matching declarations. It ranks reuse by distinct
importing files with observed tags. Large projects use the same sixteen-file
verification window for those owners and lexical matches. Returned excerpts
start at the declaration and retain the ordinary hash checks.
The compact view can also show two exact usage lines. Observer counts only
examples delivered in that view. Core counts distinct resolved consumer lines
separately from the number of importing files. Both counts exclude test and
spec TSX/JSX files.

For file inspection, Core shares the first eight priority positions across
components, one example per component per round. Symbol inspection selects
direct calls, JSX sites, constructor sites and supported references to a
declaration. The declaration file can be its own consumer. Both modes page the same immutable
graph in bounded groups of up to 16 links. When the compact view trims a
page, Observer derives the next cursor from the last link actually delivered.
Each page requires the usual project access and freshness checks. A cursor
records a position and grants no access.

For JS and TS, a named owner is a top-level function or a directly bound
function expression or arrow. Traversal checks its path, name and declaration
line at every hop. Row offsets group named callers by target spelling, path
and declaration line. Outgoing offsets group calls by the same owner identity.
Unrelated symbols in the same file consume no traversal budget.
Nested anonymous callbacks stop the chain. Static call,
JSX and constructor edges can extend a chain. Passing a function to another
call or JSX prop is a separate observation with no execution claim.
Inspection reports file neighbors separately for broader review. The CLI
impact pack uses the published graph for changed historical declarations
and labels that evidence with its basis. Typed Java fields and same-class calls, C#
partial types and route handlers, C ABI entry points, local Maven modules
and literal CMake links add structural evidence. Explicit HTTP comparisons
operate on two authorized, independently verified inspection results. They
do not merge the projects or establish runtime reachability.

### Snapshot-bound analysis views

Optional `inspect` views run on demand. They use the existing scanned source
bindings, syntax parsers and immutable relation graph. The service checks
the accessed module files and paths in the delivered evidence before return.
The ordinary inventory stays independent of these requests.

- `surface` walks relative JS/TS module exports, including imported aliases,
  type-only exports and ordinary star re-exports. Explicit names shadow stars.
  Star exports omit default. Different origins for one name are ambiguous.
  Each request has eight module levels, at most 16 opened modules and 1,024
  export steps. Star expansion establishes the name set before paging.
  Named re-exports outside the selected entry page require no module reads.
  Package resolution, CommonJS evaluation and compiler semantics are outside
  this view.
- `context` selects a declaration by spelling and optionally its name line.
  The definition comes first. Previews use complete physical lines in the
  target and up to three other files. Locators survive text clipping.
- `impact` maps current line ranges to syntax declarations. A method edit
  does not automatically select its class. Up to 16 affected declarations
  share a bounded scan of incoming links and a separate 2,048-edge budget
  for named chains of up to three hops. Deletions need previous evidence.

Each source is at most 1 MiB and the request reads at most 4 MiB of text
for analysis. The page carries at most 16 rows (15 for exports) within a
6 KiB analysis budget inside the client's 8 KiB view. Cursors bind the
root, snapshot, file, symbol and analysis options. Counts describe observed
evidence. A missing reference cannot establish that the caller does not exist.

Java methods can refer to a unique method of the same type through
an implicit receiver or `this`, including inside a lambda. A different
arity, overload, varargs declaration, explicit inheritance or nested class prevents that
inference. Implicit Object overloads also constrain `equals` and `wait`.
Calls inside lambdas retain their location without claiming the enclosing
method as their direct caller. Dispatch remains a static approximation.

Same-class Java calls share the file observation budget. Repeated sites
with the same caller, target and line collapse before admission. Declarations,
routes and cross-file links take priority. The incremental cache stores
file-local binding positions and replays admission on each generation.
Remaining graph rows and bytes are shared one site per file per pass.
Inspection reports `local-call-limit` when local observations were capped.
Ordinary source search remains available for the indexed text.

### JavaScript and TypeScript method calls

A call on a known receiver can point to the method declaration. The
syntax walk records lexical scopes, construction, parameter annotations
and writes before binding receivers. A typed variable may receive a
matching constructor in a separate setup callback. Arrows capture
`this`, including inside a field initializer. A named arrow field can own
its direct sites in context inspection. An ordinary function starts
a new scope for it. An abstract class can own a concrete method.
A field with a simple literal computed key hides that key alone.
Unknown computed keys block instance resolution conservatively.

Shin resolves imports and re-exports against the current files, then
checks instance and static members separately. It follows up to eight
`extends` links and selects the nearest implementation. A `super` call
starts at the parent. Cycles and overlong chains stop resolution.
A field or accessor can hide a method. An incomplete class cannot
establish the absence of an override.

A named function, a function held in a constant or a static method can
supply a receiver when its sole result is an explicit `new` expression.
This covers both `make().flush()` and `const q = make(); q.flush()`.
Branching returns, async factories and return annotations alone do not
identify the instance. Speculative factory sites use remaining slots
after direct calls. A same-line chained call can share its factory's
existing observation.

A visible prototype change can invalidate calls in other modules.
Simple local aliases, assignments, deletes and common `Object` and
`Reflect` writes invalidate the affected member. Unknown keys can affect
all methods. Binding the same method back to `this` preserves it. For a
fresh instance, a single adjacent assignment of a known local function
followed immediately by a call can instead point to that function.
Shin checks the original method first to avoid treating a setter as
a replacement. It skips an uncertain call rather than guessing by name.

File-local syntax can be reused. Each generation binds parents, factories
and mutations again, even when the caller is unchanged. The graph keeps
the implementation's syntax range and, for methods, its `target_class`.
An optional `call_resolution` explains `inherited`, `super`, `factory`,
`factory-inherited` and `assigned-function` sites. Direct sites omit it.
The last case targets a function without a class. Nested callbacks stop
caller attribution. The `member-dispatch-not-exhaustive` advisory remains
important for annotations, proxies, decorators, unseen mutations and
data flow beyond these static checks.

### Direct calls and declaration evidence

Java call sites inside a lambda keep their enclosing method and use
`source-deferred-call`. Symbol inspection reports them separately from direct
sites. Call paths and direct-caller totals use direct edges. C# calls can link
ordinary and partial methods by declaring type and exact arity. Calls on an
explicitly typed field or parameter can point to its indexed method declaration
with `call_resolution: declared-receiver`. Explicitly declared interface
implementations have separate type-level links. Competing types and overloads
leave the method unresolved.

Retool workflow blocks link to predecessors declared in
`blockData.incomingPorts` through `source-workflow-predecessor`. Inspecting
the predecessor exposes the reverse direction. Resource UUIDs can link
requests to indexed resource descriptors. The workflow folder scopes block
UUIDs, and duplicated UUIDs leave those relations unresolved.

An exact call path with verified source fragments returns its source evidence
without running document Brief. Incomplete, ambiguous or missing paths retain
the normal source and document search. Both routes use the same freshness
and selected-source verification.

For C++ the syntax pass records free functions, namespace-qualified calls and
directly bound local `const auto` lambdas. A lambda owns its own calls.
The binder runs over the current file set after both full and incremental
extraction. It requires a unique matching definition. A cross-file call
also needs a directly included definition or an explicit common header with
a matching prototype. It skips competing overloads, shadowed names and
unsupported forms. Class dispatch, type inference, transitive includes and
macro expansion are outside this analysis. The grammar can insert a missing
type before `{}` in a default parameter. This narrow gap preserves independent
call evidence without clearing the incomplete-syntax flag. The impact pack
can follow callers of a changed or removed C++ function in the historical
snapshot, including a function template beginning above its name.

[C translation units](machine/source-member-ranges-v1.json) use the same call
evidence. A definition can resolve inside its file with C static linkage or
across two C files with a matching prototype in a directly shared header.
Known macros, unresolved object calls and conditional project headers can
block a C link. Build flags, system headers and macro expansion remain outside
the static observation.

[Path queries](cli.md#follow-a-path-between-two-functions) bind names in the
observed graph. Paths, exact declaration lines and verified qualified spellings
can disambiguate endpoints. Only an observed path with bound source lines can
skip lexical source ranking. Ambiguous caller counts stay grouped by
declaration.
Breadth-first traversal visits at most four hops and probes at most 512 outgoing
entries after endpoint lookup. Only resolved direct calls with syntax targets
can extend a path. Each call line and the terminal declaration must pass the
usual source binding and byte checks. A failed path leaves ordinary
search evidence available. A missing path never establishes absence.

For descriptive implementation questions a spare related slot can carry one
additional declaration excerpt. The selector inspects up to 2,048 postings
for distinct name terms, skips dense postings and declines ties. The excerpt
must contain the proposed identifier in verified code. It ends before the next
known declaration and uses at most 21 lines and 960 bytes inside the existing
view budget. A name match cannot create a graph edge.

## Quality gates and performance limitations

The background service schedules verification independently of foreground
requests. [Refresh deadlines](#refresh-deadlines-and-diagnostics) govern
background progress. [Request limits](cli.md#requests-during-contention)
govern how long callers can wait. Expiring one timer does not extend another.

### Refresh scheduling

Windows, macOS and Linux share the idle refresh path. The service keeps
one primary refresh process for repeated work. When another project needs
attention, the coordinator can start a second process for one refresh.
Only the primary retains idle checkpoints. Each worker generation has a
distinct identity. A worker change still requires independent verification
before the reader can reuse a previously qualified result.

On macOS the service launches refresh workers and resident readers with
the allocator hint `MallocSpaceEfficient=1` to reduce the memory retained
after qualification. The parent and one-shot workers keep their existing
allocator policy. Correctness and resource admission are independent of
allocator support. POSIX refresh workers
sleep on the control socket between requests. Incoming frames and a
parent disconnect wake them directly. Active requests keep their deadlines.

Both processes report progress to the same event loop. Each has its own
framing limits, sleep detection, stage deadline and operation deadline.
The coordinator accepts only one active writer per root and workspace.
An incomplete exchange retires that process without cancelling the other
project. Registered projects enter the same queue for initial preparation
and later checks. Standalone `watch` keeps its serial execution policy.

#### Refresh deadlines and diagnostics

Refresh progress records qualification cache, snapshot, generation, profile,
doctor, adoption, fingerprint and full-readiness stages. These fixed identifiers
and their durations survive a worker timeout in bounded service/history
diagnostics. The [watchdog](../observer/src/local_refresh_deadline.h) allows 60 seconds
per stage and 180 seconds for the whole operation. Only a change between
[recognized stages](../observer/include/shin/observer/local_refresh_stages.h)
can renew the stage timer. All observation substeps share one stage.
A heartbeat, an unknown label or a regressing elapsed time cannot extend
either deadline. Sleep and cancellation checks remain active. System sleep
between completed operations starts a new operation clock.

Refresh diagnostics include the trigger,
queue delay, interactive demand, temporary worker use, watch write latency
and CPU usage when available. These measurements confer no authority.
The 2 KiB work record marks compacted detail with `truncated`. If needed,
the service rounds timings and keeps the highest recorded worker RSS
and the final stage's RSS when sampled. The project diagnostic also keeps
the last timeout stage during the current service run. History keeps a
separate 512-byte timing summary with rounded durations, the last gate
and the most expensive stages.

#### Reader demand and fairness

Short checks get 250 ms to finish before ordinary background work can use
the second process. A waiting reader can bypass that delay. Periodic checks
without reader demand wait for the primary so they can use its checkpoints.
The service alternates reader demand and background work when both are
eligible for dispatch. While the primary is occupied, a timer that requires
its checkpoint keeps its original queue age. A second waiting reader can
use the spare process after the first reader finishes qualification. Both
capacity checks and the one-writer rule still apply. Within the due queue,
changes, retries and initial work can pass a periodic turn for up to five
seconds. After that, the oldest eligible turn has priority across the whole
queue. A spare worker can take a change while the primary is busy without
resetting the timer's place. Five seconds is a priority threshold. An active
writer can take longer and the service still respects retry backoff.

While a reader warms the newly qualified snapshot, the first periodic
reconciliation for that same project can yield until the reader is ready
or the timer reaches its original five-second priority threshold. The check
keeps its queue position and still runs in full. A source event, retry or
reader request can proceed immediately under the existing admission rules.
Other projects remain eligible.

#### CPU, memory and disk admission

The coordinator samples CPU counters through libuv when work is pending.
It uses deltas between recent samples, discarding resets and stale readings.
At 85% aggregate CPU use or after a watch-state write taking at least 50 ms,
the service defers overlap and spaces ordinary periodic work by up to 500 ms.
While either signal is active, a newly dispatched refresh uses at most four
workers per parallel Core pass. Large snapshot streams share this allowance
with source verification. The coordinator records `parallelism_limit` in
refresh diagnostics. Later jobs and independent readers keep their own limits.
The write signal expires after five seconds. It measures elapsed time for
required IO, including scheduling delays. No extra disk probes run. Fully
occupied query workers also defer secondary background work. The service
checks capacity again after saving watch state and processing client requests.
If capacity has changed, the queued turn keeps its age and saved state.
It does not repeat the write or renew the pressure interval on each attempt.

Overlap requires
at least four available logical CPUs and a combined reservation of at most
one quarter of effective physical memory, capped at 6 GiB. Each job reserves
at least 2 GiB for admission. The estimate for a running job also covers
its current RSS and highest observed stage RSS. Available memory must cover
the outstanding reservations plus 2 GiB of headroom. These estimates guide
admission, with serial fallback when measurements are missing or capacity
is insufficient. They impose no new size limit on any project.

When the primary is idle and its retention fits the same two-worker memory
reservation, the service can put a publication, a retry or a change under
pressure in a disposable process. A timeout then leaves the primary's other
checkpoints intact. If the primary itself is lost, its entire in-memory proof
is lost. A retry always starts a fresh audit of the failing project even if
the primary still holds an earlier checkpoint for it.

Disk admission serializes the inventory and reservation checks. Two
OS-owned locks under `storage` can each reserve 1 GiB for private index
publication. The next check counts outstanding claims against the same
storage quota and free-space floor, conservatively including any files
already staged. The locks expire on process exit. Initialization, external
publication, larger reservations and cleanup still require exclusive access.
Project-specific writer, lifecycle and publication checks apply throughout.

#### Idle reconciliation

A continuously watched private index can step from
15 to 30 and 60 seconds between reconciliations after consecutive unchanged
checks with a healthy native watcher. File events and pending reader demand
can advance the next check. Loss of observation restores the short cadence,
and periodic reconciliation covers missed events and external dependencies.
The scheduler prunes a directory only when both automatic discovery and
the source profile filter exclude it. Edits in `bin/` and `.mvn/` can
therefore wake an idle automatic project.

On local APFS, periodic reconciliation can verify a previously classified
leaf directory directly. The entry count must match the complete set of
known names. Core checks the exact on-disk spelling, regular-file type,
current exclusions and metadata of every file, with a stable directory
identity, generation, timestamps and count around those checks. Missing
attributes, unexpected entries or any mismatch restore normal enumeration.
The closing metadata and exclusion checks still run. Initial scans and
content reads always enumerate the tree.

After full qualification, a process-local checkpoint can avoid full corpus reads
and content rehashing while native source/output observation is healthy. Each
idle pass still checks complete input membership, file metadata, generated layout,
profile, external dependencies and current project authority. The checkpoint
holds a SHA-256 digest of the observed paths, roles, metadata and exclusions,
plus the output metadata and link dependencies. Files used as both documents
and facts contribute one metadata record. Any change, lost events, invalid
authority or process restart restores full qualification. The service keeps
checkpoints in memory for up to 16 scopes and charges their allocated metadata
and cached replies to a byte budget based on the former 8192-row capacity.
When it runs out of space, admission favors the checkpoints that save more
repeated verification work.
The worker also checks the qualification receipt's identity and timestamps
before and after reuse, even when no change notification has arrived.
A missing receipt requires fresh verification. If the eligible files
are unchanged but the manifest alone has drifted (for example, the count
of ignored directories changed), the private worker confirms the observation
again and stages a full rebuild. All candidate checks still apply.
Small policy and authority files are still read; the diagnostic verification
flags describe the work performed, not raw operating-system I/O counters.
When native observation fails, refresh diagnostics retain its bounded reason
with the checkpoint miss. A lost or oversized macOS event batch invalidates
the native stream for all its subscribers. A new subscription cannot reuse
that stream. A fresh full qualification is required for each affected scope.

On macOS, starting a new FSEvents stream can block behind delivery on a
different stream. Optional executable, checkpoint and source inventory
watches allow 20 ms for native startup. Only one optional startup can be
in flight per process. A late stream has no subscribers and never enters
the shared pool. Initial event delivery has its own 20 ms budget. A missed
budget restores direct verification. The worker cannot create a checkpoint
or confirm a candidate through a deferred observation. After a successful
full check without a checkpoint, a retained session for the same binding
retries observation synchronously before another full check, subject to
the descriptor reserve. Under descriptor pressure the worker can keep
the binding digest for this retry. It releases the watcher, checkpoint
and cached reply.
This keeps short idle passes from repeatedly missing the opening budget.
Changed or unsuccessful projects discard the session. Refresh diagnostics
record `native-start-deferred` for a deferred checkpoint watch and
`observation-deferred` for an incomplete opening drain. Existing checkpoint
reuse still requires both synchronous delivery checks. The service and
resident readers keep their mandatory watches.

#### Candidate validation and source integrity

Before candidate validation, the generation fingerprint checks its fresh source
inventory against the one admitted for the build. Core hashes the inventory
in compact JSON key order, one row at a time. The local and portable
fingerprints share the hash state through the link dependencies. Only the
local fingerprint includes the output directory. Each observation starts
from fresh inputs and retains no per-file JSON tree. Automatic validation can
recheck that inventory between gates when it observes a source change.
A mismatch abandons the candidate, and other scopes keep their checkpoints.
The refresh worker releases the generated buffers once the private candidate is
written. It verifies the qualified artifacts in publication staging and
rechecks source and authority before swapping the active index.
Refresh diagnostics include gate durations, sampled peak RSS per stage and
worker elapsed time on idle checkpoint hits.

For automatic projects, the refresh worker hands the observed inventory,
source audit and verified snapshot directly to qualification under the same
publication lock. Independent reads use at most two workers and 512 KiB
of queued file data, with larger files handled individually under the
existing file limit. The caller hashes each verified buffer in traversal
order. If the file cap changes the selection, the audit runs again on the
final sorted set.
During an automatic scan on macOS or Linux, concurrent reads in one batch
share a directory descriptor. Each read checks the named root identity
before and after reading, rechecks access and opens the file afresh. macOS
rejects symlinks in a single relative open. Linux opens each component with
no-follow semantics. Windows keeps its native handle checks. No open source
file or directory is cached between scans.

Content selection operates at the file boundary. Text in admitted files
can appear in the index, search results, reads and optional local exports.
Shin does not inspect values for credentials. Checkpoints and execution
reports follow the same policy. Path safety, authorization, schema checks,
size limits and source hashes apply independently.

Doctor parses the publication manifest once per invocation. It keeps the
original bytes, row counts and exclusion binding, then
releases the parsed tree before scanning the large artifacts. It checks
the manifest on disk against those bytes before using the retained fields
and again after the source audit. Even an edit that preserves the JSON
values invalidates that check.

For large automatic indexes, doctor can validate the lexical dictionary
and the fact rows concurrently within the worker limit. Both checks must
finish. Diagnostics retain their serial order, including a corrupt dictionary
and duplicate IDs within the same store. The source audit follows these
checks. The cache transfer still performs all four complete inventory walks
and independently verifies the candidate and published bytes.
Large metadata passes split the ordered paths between at most two readers.
Both document and source expectations must agree for a shared path. Each
pass reads fresh file stamps and joins its workers before continuing.
The byte checks merge the two ordered selections before building the list
of files to verify. Shared paths must agree on both metadata and content
hash. The insertion hint can save a tree search, but native path ordering
still decides equality. Each pass fingerprints every distinct path again.

Automatic generation puts document facts first and moves each file's rows
directly into that same array. The source graph only sees the source portion.
The document offsets remain valid until the decisions pass. A standalone
source scan still retains its separate source rows.

### Incremental indexing

An automatic project can reuse work from its last qualified snapshot within
the same kit. A new kit always rebuilds from source. The refresh worker
checks the binding, policy, executable, snapshot and manifest before opening
the previous private search image. The qualification receipt binds the image
length and ordered SHA-256 block digests. The worker verifies the pinned
file before copying it into a temporary SQLite database. Missing or damaged
derived data takes the ordinary full path. Unsafe paths and changes during
verification still fail closed.

When saving the search image, the writer reads the main database through
SQLite's pager in defensive mode. It checks every 4 KiB page number and
length, then writes at most 1 MiB at a time into the private pending slot.
Incremental publication hashes those same blocks in order. The writer
must reach the exact end of the image and flush the complete file before
replacing the active cache. Temporary query tables stay outside the image.
Interrupted writes leave the previous cache intact until a complete replacement.

Core enumerates the effective project and reads the selected bytes again.
It compares per-file SHA-256 digests and checks
the presence **and absence** of paths used to resolve owners or imports.
Unchanged files can reuse their syntax facts, unresolved references and
search rows. Documents can reuse their sections and local facts. Core
resolves cross-file references, links, decisions, global limits and ordering
against the current inventory. A rename is a removal and an addition.

When one scan needs both syntax facts and file search windows, Core parses
the verified file once. The two traversals have independent node budgets and
completion flags. A complete set of text windows can still cover a file
with incomplete syntax. Adjacent declarations with the same header line
range can share the last bounded preview within that file. Each declaration
retains its own symbol, byte offset and source range.

Each file owns a stable range in the private SQLite image. The writer
retains unchanged extraction blocks in `source_segments` and replaces
changed ones in the same transaction as the search rows. A deleted file
loses its descriptor, extraction blocks and search entries. Gaps in row
IDs preserve path and span order for equal scores. A representation
change, exhausted gap or insufficient space for optional records triggers
a full search build. Reusable extraction records share a 64 MiB budget
within the existing 256 MiB search-image limit. The macOS build also
compresses records with the system Compression library. A record outside
the budget is parsed again. No extra cache directory is required.

#### Reuse and memory during generation

After resolving cross-file relationships, Core groups the sorted facts by
owning path. The private directory stores each group's row count, byte
length and SHA-256 identity over its final fields. Whole-file digests bind
the directory to the exact published `facts.jsonl` and `terms.lex`. The
writer verifies both in memory under the previous publication lock. It
falls back to ordinary rendering when the pair exceeds 256 MiB, an identity
is unavailable or a checksum differs. File safety and I/O failures still
stop publication.

After verification, macOS can hold large segments in private copy-on-write
clones on volumes that support them. The worker opens each clone in its
private staging directory, checks the file identity, unlinks the name and
compares the entire read-only view with the verified bytes before releasing
the heap buffer. Neither pass maps a live project or publication file.
Without cloning or on a byte mismatch, both passes keep the verified heap
bytes. The mapping ends after validation, before cache transfer.

Each generation pass can release large text fields early for a source-only
file after reading the current bytes, checking extraction
dependencies and collecting descriptions. The full ordered group must match
the sealed SHA-256 identity. Documents, workflow decorations, ambiguous sort
keys and groups subject to window removal keep their full rows. The remaining
fields stay available for provenance, graph and glossary work. A second
invocation-local digest catches changes to those fields or their order at
the final merge. Missing or changed groups cannot publish partial rows.

Both passes serialize and release the sorted links before constructing
the document row index and matching the fact groups. Unchanged groups
contribute their original JSON lines. Only fresh rows keep their C++
objects during term collection. A dense list maps each fresh row back to its final row
number. The renderer sizes the joined JSON lines from the verified spans
and newly rendered ranges, then checks that it consumed every fresh byte.

The lexical merge translates retained fact row numbers, discards deleted
references and merges fresh rows by key. It decodes and checks every old
posting. Sections, decisions, contracts and runbooks always supply fresh
postings. A payload can be copied when every fact keeps its row number,
there are no new fact rows for that key and the other lists exactly match
the newly computed kinds and row numbers within the new bounds. Prefixes
and group offsets are rebuilt because an insertion can move every later
group boundary. The output has the same order, offsets and size limits as
a clean generation.

Each worker owns a contiguous range of rows. For each term it compares
the last row kind and number to suppress repetitions across fields. The
first two entries fit inside the posting list itself. Once a worker has
at least 16,384 distinct keys in its active map, it finishes the current
row, sorts the keys and packs them with their postings into a contiguous
run. This threshold never limits coverage. A run from one store can use
16-bit offsets from the smallest row number when every offset fits and
the key and posting ends fit in 32 bits. Other runs retain full numbers
and kinds. During the merge the cursor expands one list at a time before
the usual ordering and bounds checks. The on-disk format stays unchanged.
On macOS, large run buffers use
anonymous pages released after the merge. The encoder keeps one key per run
in a heap and merges equal keys in source range order. Clean builds and
incremental merges validate every row number before writing. The benchmark
records collection and run construction under `term_postings`, then merging
and serialization under `term_render`.

#### Independent verification

The independent validation pass can consult the previous sealed records
only. It cannot reuse the candidate's newly computed records. A fresh read
after generation compares all sources with the initial inventory.
While native observation stays healthy and quiet, intermediate gates can
share this read. They still check the live profile, file identities, ignore
rules and link dependencies. Lost or dirty observations restore complete
checks. A closing pass always rechecks the full selection and source bytes
before admission, even if the event stream missed a change.


On macOS an optional membership check waits up to 20 ms for a synchronous
event drain on a separate queue. Each shared stream allows one pending
drain. A timeout forces full verification for that check. If a later
intermediate check finds the drain still pending, incremental validation
can spend that check's wait on the refresh worker's existing stream for
the same project. This stream must cover the sources from before the
opening inventory, report no source changes throughout the attempt and
complete a fresh drain. Staging writes still invalidate idle checkpoints.
The original stream must remain healthy at its original sequence. Any
uncertainty restores full verification. A late completion never certifies
a later request. Publication still requires synchronous fences and the
final source byte check.

An automatic refresh can keep the same source subscription through
candidate staging. It releases the observation lock before building and
keeps the subscription's original event sequence. A missing, unhealthy or
changed subscription at handoff triggers a fresh attempt to subscribe.
Events queued during staging still have to pass the normal drain checks.

An incremental refresh always reads the opening inventory independently,
even if the initial drain timed out. The read compares the full selection,
metadata and content with the input used to build the candidate. A slow
stream can recover during that read. Each later gate must obtain fresh
evidence before sharing the audit. An unavailable stream or a changed
sequence cannot supply that evidence.

After the closing byte check, the private cache builder may borrow the
same two streams for its own before and after checks. Each check requests
fresh delivery. It still verifies every selected file's metadata, ignore
rules, links, profile and output binding. A failed probe restores a full
directory walk. This temporary callback ends with cache construction.
The reader, cache transfer and publication retain their original checks.

Core still assembles and checks the complete artifact set. Where the filesystem
supports private copy-on-write clones, the worker compares each candidate
artifact with the independently generated bytes in 64 KiB blocks. It writes
changed blocks and adjusts the length on the private copy. Publication
verifies the cloned staging files before the atomic swap. Other filesystems
use regular writes and a verified streaming copy. The active head never
shares writable file identities with staging.

The worker checks the manifest, both size limits and the exact set of
declared artifacts before scheduling any artifact reads. For refreshes
with at least 8 MiB of artifact data, up to four readers verify independent
files, starting with the largest. Each streams one file at a time. The
worker checks the layout and file identities again after all readers join.
Consumers that need an ordered byte stream still receive the manifest
first and the artifacts in path order.

Manifest generation and independent admission also hash large artifacts
in size order when at least one reaches 8 MiB. Up to four workers write
separate digest slots. Each pass computes its own hashes and assembles
the result in the original path order. Joint verification schedules large
files first within its existing reader budget and still checks both output
trees and the full source inventory.

A refresh or an automatic reader preparing a generation can share the
verified manifest bytes with its admission. Each such output check walks
the actual layout, compares the live
manifest byte for byte with the admitted copy and rechecks all file
identities. This avoids parsing the same large manifest at every gate.
The idle checkpoint retains neither the manifest bytes nor a parsed copy.

Admission streams `links.jsonl` through the snapshot verifier. It decodes
every row, buffering only a row split across reads, with the same generated
row limit as the index reader. Only distinct local link targets survive
the scan. Their existence is checked after the graph size, identity and
content hash match the observation, then again at the closing fence.
Both resolved and broken references remain dependencies. The graph never
needs a second full in-memory copy for admission.

The worker loads the published snapshot within the configured size limits.
It verifies both output trees and their common inputs before and after
saving the search image under its new binding. For a destination bound
directly to the candidate under both locks, the first joint verification
also performs the input and output checks for admission. Independent
destinations still need separate admission. Each joint byte pass opens
and closes with a complete input inventory. A document indexed as source
code too must match both expected identities on every pass.
On a quiet automatic project,
the closing read also captures the verified source inventory. When a large
artifact reaches 8 MiB and the budget allows four readers, two can hash
outputs while up to two read and audit source batches. Both operations must
finish before the final inventory and identity checks. The observer
can consume that inventory, audit and verified manifest once under the same
uninterrupted read lock. It rechecks file identities, membership, exclusions
and dependencies. A lost observation or a different output route requires
a fresh read. Saving the qualification checks the live sources again and
verifies output bytes as it loads the final manifest. A one-file update
still pays for these project-wide checks, global ordering and serialization.

#### Cache transfer and first indexing

Generation completion shares source-cache preparation and the final current
snapshot check. A returned publication qualification includes the completed
cache transfer, so completion does not rebuild that cache. Canonical and
bootstrap routes retain their own authority fences, binding saves and
qualification-recording order; granted route version pins remain immutable.

Initial indexing and a fresh kit build a new search image against one
admitted publication under its read lock. Before writing, Core checks every
source and loads the generated snapshot within the configured byte limits.
The snapshot must match the admission, generator, exclusions and complete
source map. After writing, Core rechecks source and output bytes. Both passes
end with a full inventory and dependency check. A healthy, quiet native watch
can save intermediate directory walks. Missing or dirty observations restore
those walks. Verification uses at most eight readers, including the snapshot
streams. When at least eight hardware threads are available and a single
output reaches 8 MiB, the combined check reserves four of those slots for
the snapshot. Other combined checks reserve one slot. Index preparation
and cache persistence each retain a 30-second
deadline. Transferring a candidate between distinct output trees still
requires independent checks of both trees.

During a cache transfer on macOS, the publisher can open the same source
tree concurrently with a resident reader. For automatic projects with at
least 512 selected source files, the joint fingerprint pass that reads both
sources and outputs uses at most four workers. A lower worker limit still
applies. This bounds contention on file opens. Both passes keep their
opening and closing inventory walks, content checks and output checks.

#### Reading reuse counters

In refresh diagnostics, `source_reused_files` and `source_reused_chunks`
count retained search entries. `source_reused_extractions` and
`source_reused_documents` count reused parsing results. A zero
`source_cache_builds` means no full FTS build was needed. Generation
counts describe complete output sets, including incremental ones.
`retained_source_segments` counts file payloads kept in SQLite.
`reused_fact_segments`, `reused_fact_rows` and `reused_fact_bytes` measure
reuse in the final JSON lines. `copied_term_records` counts unchanged
dictionary entries. `remapped_fact_postings` counts individual references
whose row numbers changed.
`validation_full_passes` counts complete byte passes during validation.
`validation_verified_source_files` counts individual file rehashes across
these passes. `validation_metadata_only_files` counts intermediate file
checks that shared the live observation. `validation_drain_timeouts` counts
expired waits on the project stream. `validation_drain_pending` counts
checks that found a prior drain in progress. Of those,
`validation_peer_checks` counts fresh confirmations by the worker stream.
`validation_peer_busy` counts busy or timed-out worker drains and
`validation_peer_changed` counts invalidations. The corresponding
`source_peer_busy` and `source_peer_changed` counters describe cache
construction. Neither outcome provides a confirmation.
`validation_source_events` and `validation_watch_unavailable` count checks
that saw a changed sequence or an unavailable project stream.
`validation_watch_reused` indicates that the original subscription survived
staging. The pass counters show how much verification actually ran.
`candidate_reused_files` counts unchanged
clones. `candidate_reused_bytes` includes matching blocks in changed files.
`publication_cloned_files` counts verified staging clones. These are
logical counts. Physical disk allocation depends on the filesystem.
`transfer_observation_reused` reports whether the observer consumed the
closing read. In that case `source_transfer_verify_ms` includes the source
audit that would otherwise run separately after the image transfer.
Within this interval, `source_transfer_inputs_ms` covers the shared
inventory, metadata and dependency checks. `source_transfer_walks` counts
the complete opening and closing inventory walks for the two joint passes.
It excludes the byte reads.

For a detached project, storage cleanup requires an owned directory, the
matching project, index, cache key and schema, and a successful SQLite
integrity check. An unverified image has a 100,000-instruction budget. If
that budget interrupts the check on a v4 cache, only the exact image
bound to the current kit and qualified snapshot can retry. The retry
runs the full check with a five-second deadline. A failed check, changed
image or uncertain ownership keeps the file. The deletion step verifies
the plan and the locked file again.

### Source access during an automatic refresh

The service can retain one already prepared reader in its existing
slot. A source event withdraws project readiness immediately. Only a successful
observation of a complete but changed worktree against that same published
snapshot permits a limited selection. This path applies to managed automatic
projects. Startup, recovery, externally managed routes, explicit profile review
and blocked projects keep their existing admission rules.

The service can ask that reader for direct source matches or for an explicit
file read bound to the published snapshot. If a query names a file through
a path qualifier, an answer drawn from unchanged sources must include
that file. Otherwise the service keeps the request pending for a fresh
generation within its original deadline. It compares the qualifier with
observed names and never opens a user-supplied query path. It suppresses document conclusions,
relationship claims and whole-project coverage. An import can suggest a
file to probe for an exact, unambiguous declaration named in the question.
The reader verifies that file and span independently and returns the text
without asserting that the import still resolves. A request takes a fresh event token
without advancing the reader's original token. It checks project authority,
the active lifecycle, ignore rules, publication and cache identities, link
dependencies and monitor health. Every selected file must match its published
hash. Byte limits and the final metadata and event checks apply
before delivery.

A request gets at most one selection attempt. It reserves a waiting slot and
uses an execution slot while checking evidence. If there is no verified match,
the request retains its original deadline and FIFO position for the replacement
reader. Meanwhile, the old reader can take the next eligible selection in
arrival order. An earlier request that needs the replacement still counts
towards the waiting limit. No request can pass a running operation on the
same reader. A cancellation, failed check or empty selection cannot become a
successful empty answer. If publication owns the index lock, the optional
selection yields before retrieval. The request keeps its place and deadline.
The retry time belongs to the reader. All eligible requests behind the head
wait for the same lock without issuing competing retries. The 500 ms
contention budget counts only time queued for an occupied reader or execution
slot. Returning to preparation preserves the unused portion of that budget.
The preparation deadline always runs from the original request receipt.
An MCP status probe reports a busy project or a preparing reader immediately.
For an idle current reader, the probe can use the same 500 ms budget and
bounded queue when other projects occupy all execution slots. Each wakeup
rechecks admission. A timeout returns `service-busy` before execution.
During the first 500 ms, admission can retry the lock every 20 ms. Longer
waits use the ordinary 100 ms interval. Each admission rechecks scope
and freshness. Neither timer extends the request or execution deadline.
An attempted selection without verified evidence still waits for the new head.
If a peer disconnects during selection, the service releases its waiting
slot immediately and discards the pending reply. The reader keeps its
execution slot until that reply arrives, for at most 500 ms and never past
the original deadline. This lets a reader returning a busy lock serve
the next request. A stalled reader is retired.
The old reader retires when the head changes. A new reader
still needs full qualification. During an active check, the project row
in service telemetry exposes its most recent `active_refresh_stage` without
paths or query text.

### Reader preparation

For an automatic project, each uncached standalone reader check selects
eligible text once. Document paths come from the same sorted, capped
inventory as source paths. Each projection still verifies its content
hashes. Admission, closing verification and verification after writing
the cache use separate observations. A cold classification batches reads
within 512 KiB and 256 files. A larger eligible file is read alone.

Within one check the reader parses the admitted manifest once. It checks
the complete layout against the manifest and any bound snapshot, including
optional routing and glossary files. After reading source bytes it verifies
the layout again and compares the complete manifest byte for byte. File
timestamps cannot establish freshness on this route.

File fingerprint batches use at most eight readers per pass, including
the batches used by generation admission. When the size limit requires a
metadata check immediately before reading a source, that observation also
anchors the fingerprint. The reader still hashes the complete file and
compares the final identity, size and timestamps with the opening values.

A retained snapshot can share the parsed list of directories and the
expected exclusion digest between sessions. Opening a session verifies
the live rules. Each Brief checks them again at admission, even when the
caller reuses a session. If the publication lists document relations or
reports omitted relations, the reader rechecks the rules after primary
retrieval and before processing that context. An empty inventory needs no
expansion. Each public result has its own closing check. Raw executions
are checked after evidence selection. Compact and full responses are
checked after projection, before the caller receives any output.

Every pass includes directories where a new `.gitignore` could appear.
On POSIX systems each pass can use one open project directory
to check for missing rules with relative paths. It repeats every lookup,
reads existing rules through the ordinary bounded reader and verifies
that the project path still names the opened directory. A negative result
never carries over to another pass.

For at least 4,096 nested directories on a multicore POSIX host, the
caller can overlap the first half of the scan with presence checks for
the second half. One helper slot is shared across the process. Busy
callers continue serially. The helper shares the pinned directory and
returns one absence bit per path in its half. The caller reads existing
files and hashes them in directory order. Probe errors propagate to the
caller. Passes with an observation callback always run in order so a
callback can change a later rule before its lookup.

The final check uses the original snapshot binding without opening
another session. A snapshot query reports `not-assessed` for whole-project
freshness. The caller remains responsible for current project authority.

#### Freshness timings

During refresh, `source_freshness_ms` totals the reader's preparation
checks. When a generation admission is available, its components include
`source_membership_ms` for the optional native hint, `source_inputs_ms`
for the live source inventory or metadata and dependency checks, and
`source_outputs_ms` for the published layout, manifest and artifact stamps.
The total also includes profile and binding checks. For a prepared
candidate, `source_membership_walks` counts complete selection walks
in these cache checks. `source_peer_checks`, when present, counts fresh
confirmations from the worker stream during construction. These counters
exclude the opening audit and mandatory publication fences.

The refresh phase `qualification-doctor` extends to the next progress
event. For a published candidate, `qualification_doctor_ms` measures the
doctor call itself.
`qualification_freshness_ms` measures the separate readiness check after
doctor. A reused verdict has no doctor call to time. The counters use the
same bounded diagnostic record and do not extend the refresh deadline.

`source_terminology_ms` measures loading the publication glossary
and `source_routing_ms` measures building file routes. These counters
describe work inside preparation. The resident's request wait and the
worker's full lifetime are measured separately.

#### Service startup and recovery

On service startup, an existing automatic project with a matching kit,
published snapshot and qualification receipt can run its first full check
in a read-only resident. Up to two such checks can overlap within the five
resident slots. Waiting queries take priority in the startup queue. Until a
reader verifies the generation, runs doctor and confirms the binding and
active lifecycle, the project is still waiting for qualification. The service
reports a successful check as `startup_qualification` in reader preparation.
The refresh workers handle standby projects, new kits, manual routes,
pending publications and recovery. The primary also reconciles the first reader's
result against fresh source bytes before retaining an idle checkpoint.
If the first check falls back and the worker reports a blocker, registered
startup exposes its code in `enrollment_errors` until the project qualifies.

For a new automatic kit or a missing receipt, full qualification still
computes an independent expected generation. With an uninterrupted publication
lock and healthy native observation it can take the opening source audit and
verified snapshot from the same worker's post-generation observation. Each
gate checks live metadata. The closing pass verifies the complete inventory
and source bytes, including when no change event arrived. The worker verifies
the published files again before saving a new receipt. The reader can then
compare its own live audit with this exact decision. An unavailable observation
falls back to independent checks.

Registry polling can retry at most one failed enrollment per scan, in
deadline order. Each retry belongs to the same root and workspace identity.
Due watches keep their turn before the retry. A pending worktree observation
can also finish its second check, with the ordinary coalescing delay. A
fixed cutoff limits each watch to two turns ahead of that retry, even if
files keep changing. This orders work before dispatch. It neither interrupts
a running publication nor grants access to an unqualified index.

#### Cold readers

A cold on-demand reader starts a separate process. Before serving its first
request, it rechecks the qualified generation, including a fresh worktree
inventory through `GenerationAdmission::reuse`, then opens its query session.
The first background reconciliation for an already qualified project uses
the four-worker limit so that concurrent reader requests have CPU and IO
headroom. The same inventory, metadata and byte checks still run.

The service holds a separate in-memory comparison digest for each successfully
checked automatic project. A cold reader or a replacement refresh worker can
reuse the structural doctor result only after independently observing the same
binding, lifecycle, policy, receipt, inputs, outputs, link dependencies and
source counts. The profile check, live audit and final byte verification
still run. The digest never enters a project, public request, history or disk
cache. A normal worker refusal drops only that project's idle checkpoint.
A hard timeout invalidates the worker's native watches and requires fresh
content checks. A service restart also clears every comparison digest.
While a project has a `refresh-timeout` blocker, its oldest waiting fresh
query can request priority for the retry. Only one such query per affected
root can occupy the four shared waiting slots. Extra queries for the same
root receive the timeout immediately. The deadline remains anchored to the
original request. A status probe can report the opportunity without reserving
a slot. The service still requires qualification before dispatch and never
replays executed work. Snapshot-bound reads and authority refusals remain immediate.

If the refresh worker disconnects before replying, the service discards
that worker and reports a project-local failure. The project remains
unavailable until verification succeeds. Retry delays start at five seconds
for worker failures and one minute for a snapshot size refusal. Before a
watch exists, the service tracks retries by project and directory identity,
with a five-minute ceiling. Other projects retain their normal schedule.

When an initial import failed before recording a prepared snapshot, the
next kit can finish preparation in its automatic slot. Enrollment verifies
that slot against the original binding, both directory identities, the
current kit and the exact generation receipt. The original record remains
available for rollback. A preparation receipt alone cannot authorize a read.

#### Publication handoff

When an automatic reader first observes an edit or receives a selection
request, it asks SQLite to release unused pages of its private search
image once. This is a best-effort operation on an idle handle. The reader
keeps the image, source bindings and observation epoch. Only the service
can authorize a selection, and each read still checks the current policy,
snapshot and selected bytes.

Once the publisher reports the post-swap cache transfer, the previous
reader accepts no new selections. After its last request drains, the
service releases the process even when it cannot start a replacement
yet. The active refresh retains the previous usage time for eviction
ordering. A late waiter can start a preload in a free slot. It cannot
evict another project to do so. This hint expires with the refresh and
confers no read authority.

After a publication the worker runs doctor on the destination and derives
the comparison digest from the saved receipt, including its timestamp and
image seal, and the updated binding. The next reader and the first
background reconciliation after the swap can compare their independent
observations immediately. The swap invalidates the idle checkpoint. The
worker must recheck the content before creating another one. A reader
opening a different snapshot is discarded. Pending requests keep their
original deadlines.

After an automatic head swap, the service can start the replacement reader
in the retired reader's slot during cache transfer. A waiting source request
can trigger this work. If a live byte check detects an edit before the
filesystem notification arrives, the old reader may already have exited.
The pending retry of that automatic reader can use a free slot at transfer
without evicting another project. Its queue position and deadline stay fixed.

A successful read or query of verified, unchanged sources on a parked reader
in the last 30 seconds can also trigger early preparation. This second option
requires an unconstrained refresh and no active or queued requests. It
preserves the reader's eviction order. Status polls, failed selections and
session operations do not renew the hint. It expires with the reader and
cannot schedule another refresh.

Both paths require memory and CPU headroom, one active refresh and no
other reader starting. The replacement uses at most two threads for its
early snapshot and source checks. It independently reads the new artifacts,
the full source inventory and its content hashes under one shared
publication lock. The reader cannot serve requests at this point.

The reader acknowledges its observation on its private channel. Once the
publisher finishes cache transfer and starts qualification, the service may
ask the waiting reader to copy the existing SQLite image and check its schema,
pages and full-text index. This optional step cannot create the cache directory
or lock file, recover pending writes or serve queries. It releases the image
lock before waiting again. The copy uses SQLite's bounded page cache and
temporary storage. Both acknowledgements share one 20-second deadline.

The service sends the new snapshot and live check identity only after the
reader acknowledges all requested work and publication succeeds. The reader
compares the committed binding, lifecycle, settings, receipt and verified
inputs. The prepared copy requires matching seals from its initial read, the
committed receipt and a fresh pinned read. The reader checks the header and
source rows against the committed snapshot. A missing prefetch uses ordinary
cache opening. Profile, authority and final byte checks still
apply. A mismatch discards the speculative reader. Waiting requests can
use ordinary admission within their original deadlines. A cancelled or
failed publication never activates the reader.

Successful preparation reports `publication_preloaded` with separate
`preload-snapshot`, `preload-sources` and `publication-wait` durations.
An optional `preload-cache` phase measures the attempt.
`source_cache_preloaded` is true only when the reader consumed that copy.
These phases overlap publication and are included in reader wall time.
Use the request's `wait_ms` to measure admission latency.

The reader's `live_checks_reused` flag reports reuse of the structural
doctor decision. The worker's `idle_checkpoint_hit` reports a separate
shortcut based on uninterrupted observation.
The resident's `preparation_ms` measures query-session construction only. The
published reader also reports `reader_preparation.total_ms` and bounded
`phase_ms` from worker entry through qualification and reader construction;
request `wait_ms` and `service_duration_ms` include service-side queueing.
A short search duration alone does not establish a fast cold response.

The reader path holds a process-local source observation while it
prepares. An unchanged healthy observation avoids repeated intermediate
membership enumeration; selected-file metadata, links and environment checks
still run. Missing, changed or unhealthy observation restores the full walk.
An automatic qualification fingerprints each eligible file in a bounded,
verified read. Any mismatch requires the ordinary checks.
The qualification pass streams the verified artifacts into the reader's
private backing and transfers ownership of the parsed manifest. Both use the
same bounded read of each artifact.
Admission begins with a complete inventory and always ends with complete
membership checks around source/output byte verification. This observation is
not a persisted qualification certificate. Source bindings point into the held
immutable manifest rather than copying its metadata rows.

### Checkpoint and resume

Explicit checkpoint and resume operations use a single-use worker after
project qualification. The worker binds the loaded snapshot to its own
generation admission. It compares the complete worktree inventory, verifies
source and output bytes, and checks membership again. A matching private
qualification identity can save a repeated structural audit. Neither the
saved note nor a reader snapshot can supply that identity. Missing qualification
evidence still requires normal validation. Standalone Core sessions retain
their independent generated-output comparison.

Reads and session operations have
separate per-project FIFO ordering among eligible requests. A search can run during a checkpoint,
and a resume stays behind an earlier checkpoint for that project. The service
still admits two executions in total. At most one can be a session operation.
Cancelling a search retires its reader independently of the session worker.
If a session reports `project-updating`, the service withdraws new full
reads of that generation and requests background qualification. An in-flight
search still performs its own checks. A session refusal cannot authorize
a partial answer or invalidate a newer published snapshot.
Both remain subject to project authority, freshness and lifecycle checks.

### Activity history

Idle service history checks compare SQLite data versions on the same
connection. The shared MCP journal closes its connection after each short
writer lease, so it compares the SQLite change counter through the checked
file handle in rollback journal mode. These hints apply only to numerical
summaries. File identity, ownership and sidecar checks continue on each poll.
New writes, changed host activity, clock rollback, retention boundaries and
moving chart windows invalidate reuse. A missing change counter forces a full
summary. Adapter writers never compute installation-wide reports.

### File events and final verification

The final byte check of a current automatic project covers sources and
generated files together. On an ambiguous mismatch, Core rechecks the
profile binding, link targets, output inventory, metadata and bytes under
the same publication lock. A fresh source inventory must independently
confirm the edit before Observer can retry it as a superseded refresh.
An unexplained mismatch, changed publication or lost authority still blocks
the project. The failed attempt cannot qualify a generation.

When a source edit supersedes a refresh, Observer withdraws readiness
and access to selected fragments. It can keep an idle automatic reader
in memory while waiting for the next observation. Only a successful
stale observation of the same published head can restore selected reads.
The reader checks the current rules and bytes for each such request.
Publishing a new head invalidates requests bound to the previous one.

Observer shares a macOS FSEvents stream only between monitors with
identical normalized root sets. Each subscription retains its own predicate,
invalidation token, sticky health and teardown fence. A weak process-local registry
does not retain unused streams. Loss of a native root or event stream publishes
a terminal invalidation token to all subscribers before the first notification.
The stream checks native root device and inode identities at subscription
and delivery fences. A query can detect a replaced root even while a
subscriber is blocking delivery of the rename.
Changes confined to a logical subdirectory retain their own scope.
Idle full readers on macOS check the notification token delivered by the
stream callback. Lookups and project status probes require fresh evidence
on admission and before returning a result. A qualified automatic reader keeps a digest of the
admitted worktree metadata. Each check allows 10 ms for a synchronous
FSEvents drain on a separate queue. Background membership probes retain
their 20 ms wait budget.

A synchronous flush can finish before macOS reports a new directory
entry. A full automatic reader also checks the identity and change
times of the project root and the directories in its exclusion binding.
Any difference requires a complete membership walk under the publication
lock. A pending event flush cannot interrupt that walk. If an excluded
file caused the change, the reader may refresh the directory stamps only
after confirming an identical inventory and stable directory metadata.

If the wait expires and directory stamps match, the reader begins an independent walk of the live
project under the publication lock. Only completion of this check's own
drain can replace the partial inventory. If another drain is already in
flight when the check begins, the reader starts the walk immediately
and must finish it. This path can use the verified APFS leaf checks
described in [idle reconciliation](#idle-reconciliation).

The reader compares paths, document and source membership, limits,
exclusions and file identities including change times against the digest.
Every path requires a healthy unchanged watch token. Authority, dependencies,
output and cache identities, and the selected source bytes still have to
pass their own checks.

On macOS, Observer can open a directory with `O_NOFOLLOW_ANY` to reject
symlinks in every component in one kernel lookup. It also checks read and
search permissions on the ancestors with the effective user identity.
Every recheck resolves the path again and compares the opened directory
with the held one. Long paths and systems without these flags use the
descriptor-relative walk. An open refusal never triggers a weaker retry.

For an automatic project, the resident reader binds the state and settings
directories by identity. The state directory is the workspace or its
approved private slot. Before and after retrieval, the reader reopens each
directory, checks its identity and permissions, and reads the current
`state.json`. A replacement settings directory invalidates the reader even
if the replacement contains identical JSON. No file handle or access
decision is shared between these checks.

On POSIX, the fresh identity-checked open serves as the first directory
check for that single read. The reader rechecks the named directory after
the read, including when the file is missing. Reused stores and every retry
still resolve the directory before reading. A concurrent file change can
trigger a retry, with at most three attempts. Directory mismatches fail
immediately. Windows retains
the native handle and private ACL checks. Publication, source freshness
and selected-file checks remain independent.

#### Background checkpoint timing

For an idle checkpoint hit, `metadata_reconciliation_ms` includes both
event delivery waits, index locking, verification and result preparation.
When space permits, `metadata_open_ms` and `metadata_close_ms` measure
the two mandatory delivery waits. `metadata_verify_ms` measures the
checkpoint verification under the read lock. The opening wait occurs
before taking that lock. A delayed event can still invalidate the checkpoint.

On macOS, background checkpoints share FSEvents streams for sibling project
folders and private workspace containers. A project and its adjacent private
service home may share their immediate parent. The worker resolves its account's
home through the effective user ID even with an empty environment. It keeps
exact roots if that lookup fails and avoids expanding to a whole home or volume.
Each subscriber filters native
events to its own logical roots before evaluating project rules. Grouped
subscriptions check the identity of each logical root at setup and on every
delivery fence. This saves WatchRoot descriptors while retaining separate
project invalidation tokens, source inventories and authority checks. Resource
pressure discards only the optional checkpoint and restores full verification.

#### Verified evidence during replacement

During refresh, only an independently verified stale observation of the
same published head can supply the metadata digest for a partial read.
The service passes it over the private worker channel for that request
only. It never qualifies the old reader or authorizes a source. The
opening check establishes a request-local epoch. The closing check must
match it. Neither changes the reader's original qualified epoch.
If no bounded digest is available, the reader uses the original synchronous
drain. Watch failures and mismatches cannot certify a read. Status, session
operations and reader setup retain their synchronous checks.
If a selected file changes before its event arrives, the automatic reader can
report a byte mismatch. An undelivered current query or read may then use the
same single retry as a reader lost during refresh. The caller keeps its original
deadline, queue position and snapshot constraint. Explicit stale snapshots
remain invalid. No note operation or delivered response is replayed.
The existing idle reconciliation, descriptor reserve, cache limits and selected
source verification remain mandatory. Linux and Windows retain their native
backends. Shared-root lifetime, concurrent subscription, root replacement and
controlled descriptor-pressure fixtures cover this optimization.

### Service event loop

The service supplies child RSS through a deferred telemetry reader. Its existing
one-second sampling gate runs before querying child processes. Independent
resident-memory retention checks keep their original cadence and limits;
unavailable child RSS remains unknown rather than becoming zero.

Observer runs the project coordinator on statically linked libuv
1.53.0. Native source notifications wake its async handle; borrowed nonblocking
descriptors (POSIX) or one-shot waits on overlapped-operation events (Windows)
wake it for RPC and worker IO. Readiness never accepts, reads or qualifies data:
the ordinary service pump retains framing, peer identity, FIFO admission,
execution limits, cancellation and source verification. Registrations retire
before borrowed channels can close or reuse an OS identity.

The next coalescing, retry, admission, framing, reader or refresh deadline drives
a one-shot timer. Registry reconciliation, telemetry and memory checks retain
their one-second cadence. Lifecycle checks still precede request dispatch and
qualification; idle lifecycle maintenance uses the one-second control heartbeat.
CLI stop signals and the SCM stop event wake the loop.
Native callers supplying only an opaque cancellation predicate retain the former
20 ms probe bound. Storage maintenance waits on its existing five-minute interval
with stop-token cancellation instead of waking every 100 ms. None of these
scheduling hints grants publication authority or changes qualification budgets.

After a healthy change notification for a current or partially ready project,
the next check can run 100 ms after the previous check completed. The first
stable worktree observation can request confirmation after 100 ms. This is
a scheduling floor. An interrupted source read keeps its normal delay.
It provides no worktree to confirm, so the first successful quiet observation
can still request one short confirmation. Further interruptions in the same
burst cannot renew it. Repeated observations, events during verification, a
degraded watcher and failures keep their ordinary retry rules. Publication
still requires a matching second observation and all qualification checks.

The private SQLite reader groups small reads in a window of up to 64 KiB per
open image. It never shares bytes across handles or publications. Verification
before and after transfer still covers the pinned image and source inventory.

#### Executable identity

Persistent refresh admission also retains one process-local executable hash behind
healthy native events, fresh file identity, size, modification/change time and
running-image checks. Replacing the named executable invalidates it and the
qualification key. On macOS each event drain for this optional cache has a
20 ms wait budget. Pending, late or unavailable delivery discards the cached
proof and restores full binary hashing. A late completion cannot certify the
next lookup. Mandatory project publication fences are unchanged. One-shot CLI
admission and final qualification recording read the full executable and check
its identity and metadata before/after, without starting a native event stream.
Executable verification streams SHA-256 in bounded chunks so each worker
can discard the bytes as it hashes them.
If a delayed or coalesced directory event arrives during a cached-image read,
Observer discards the cached proof and performs one additional full read against
the original file identity, timestamps and running image. Both hashes must agree.
Actual edits or replacements still refuse admission; directory invalidation alone
does not establish that the executable changed.

An idle observation reports `content_reverified: false` and
`verification_level: source-inventory-and-metadata-observed`. It cannot issue
a full-audit receipt. Queries and reads still verify the selected source bytes.
Bootstrap validation shares one independently generated expectation across
integrity gates and transfers the validated admission and reader cache to
the published generation.

### Interpreting quality and cost

Quality gates combine source/profile validation, generated-index integrity,
declared retrieval cases, Pack completion and resource checks. CTest separately
exercises runtime correctness, isolation, refusal and recovery. A passing
retrieval case is evidence about that declared case, not universal answer quality.

Core can qualify a short query's combined document candidates
before scoring narrowed rows. A successful combined plan avoids repeating that
row pass; rejected plans retain the ordinary fallback and cumulative work budget.
Resource ceilings still count candidate admission and positive scored matches.
Those counts are diagnostic work signals, not query latency or RSS measurements;
reducing repeated work does not necessarily clear a per-pass resource warning.

Directory-scoped retrieval reuses lexical field preparation within one immutable
row across scope, ranking and topical checks. Fields whose ownership tokens are
masked use a fresh vocabulary so identity cannot become topical evidence. This
reuse neither retains rows across requests nor changes candidates, scores, safety
admission or resource ceilings.

Performance depends on source volume, document structure, cold/warm reader state,
refresh work and concurrent activity. Measure memory and disk alongside latency.
Neither a fast workstation nor a synthetic workload establishes weak-machine
capacity or token savings. Future work on packaging, platform qualification and
developer workflow must retain these evidence boundaries and the existing limits.

## Source layout and UI ownership

Core lives in `src/` with its tests in `tests/`. Observer owns its
`src/`, `include/`, tests and CMake entry point. `shared/` contains protocol and
platform support; `third_party/` holds vendored dependencies. `profiles/` selects
source scope, and `docs/machine/` holds versioned contracts.

Observer's local status module determines project readiness for CLI, Monitor and
TUI. `ui/` owns the shared timing and usage presentation and the compiled multilingual
catalog. `tray/` adapts these results to macOS and Windows and `tui/` adapts them
to the terminal. Both desktop hosts use the same native review and apply
operation for selected agent settings. Language preferences never change
protocol fields or project data.

When a project is open, Monitor can request the `project-charts` projection of
`service-status`. The history worker keeps at most 24 recent search samples
per project and counts diagnostic queries separately. Monitor combines this
reply with the main status only when the service instance and history capture
time match. Otherwise it keeps the original status and labels any chart drawn
from the current run.

The macOS/Linux Sand TUI uses statically linked FTXUI for layout, input and line charts.
It reads the existing local service, usage snapshot and storage inventory; opening
it does not enroll projects, start another service or publish an index.

The UI source profile also covers the macOS Objective-C++ host and Cocoa method
implementations in its headers. Core observes their selectors and source ranges
without loading Cocoa; include files with a `.inc` suffix still require direct reads.

## Persisted compatibility

The kit ships a local service for CLI, MCP and Monitor. There is no
standalone Server, HTTP delivery client or web panel. Local Observer
sampling, history, metrics and private outbox export remain independent.
Persisted-state validation retains observation metadata, identity pins
and stored receipts without sending, acknowledging or deleting queued data.
