# Architecture and scope

Shin is split into components with distinct responsibilities. The current source identity and release boundaries are recorded in [VERSION](../VERSION) and the [machine-readable product manifest](machine/shin-context-engine.manifest.json).

Domain terms are defined in the [glossary](../GLOSSARY.md); platform downloads and
current source have [separate identities](README.md#current-preview).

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

Component identities and qualification state come from the checked-in version files and product manifest. Source builds do not qualify a Stable release.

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
All rows still count toward the same admission and resource limits.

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

Dev.120 includes styles and web templates in the applicable bundled
bootstrap profiles. The existing native source index searches CSS/SCSS,
HTML/HTM and Razor/CSHTML as bounded text with exact source locators. Source
scope is returned independently of readiness; excluded formats are not implied
to have been searched. No CSS cascade, template rendering or framework symbol
resolution is claimed. In the current preview, unfamiliar formats also
supply bounded lexical evidence and managed selection is independent of extension.

### English questions and static relationships

Shin uses English for agent questions and documentation.
Users can speak to their agent in any language. UI locale does not affect
retrieval. Identifiers, paths, diagnostics and source literals keep their
original spelling, including non-ASCII text.

The source reader keeps token positions from the temporary
[SQLite FTS5 vocabulary](https://www.sqlite.org/fts5.html#the_fts5vocab_virtual_table_module)
until it chooses the search direction and checks adjacent technical terms.
The lexical ranking still uses deduplicated Porter stems and BM25. This
provides a baseline for comparison with [lexical code search research](https://aclanthology.org/2021.nlp4prog-1.10/).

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
distinct masked fragments for ranking. It first checks adjacent words in a
function name using the index's Porter tokenizer. For example, “Where are
invoice rows compared?” can find `compare_invoice_rows` among many callers.
A diagnostic needs support in the surrounding code. Up to two files with
strong evidence can lead the lexical results.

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
This form of [query expansion](https://nlp.stanford.edu/IR-book/pdf/irbookonlinereading.pdf#page=226)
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

A simple type alias such as `using Hub = Harbor;` or a named import such as
`import { Harbor as Dock }` can help a question about a harbor find code that
uses the local name. The reader collects up to eight bindings per file from
the lexical fragments it has already inspected. Conflicting definitions
disable the affected hint. Overflow disables hints for that file. Another
original query stem must appear in the candidate code. This is a local ranking
hint with no effect on symbol resolution, caller counts or access.

During indexing, Shin extracts project terminology from the same masked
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

An incremental build observes the current masked bytes even when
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
starts immediately below it. The masked bytes must be contiguous in the
same file and snapshot. Both spans pass hash checks and the complete line
must fit alongside the original excerpt in 1,024 bytes. The reader reserves
at most one of the 96 fragment inspections for this step. It keeps the
original rank and skips a declaration already covered by a later excerpt.

For Python, an exact definition question can reach a function with no
resolved incoming calls. If the graph has no matching target, the reader
checks a complete posting for the exact, case-sensitive name in the
published glossary. Multiple indexed locations cancel this hint. The
reader verifies the name and signature with Tree-sitter in the masked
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
opened files. Each range must match its masked source hash and fit in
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
masked text. For example, a guide may say that departing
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
The reader must still verify the name and declaration line in the masked
fragment. If that owner has one distinct resolved call or constructor target, its definition
can contribute a verified excerpt. Before assigning the last file slot,
the reader can open the proposed caller inside the same window. It checks
for homonymous owners across the published graph and declaration index,
including outside that window. A competing owner, multiple targets or more
than 512 outgoing records on the file disable this hint. For a typed script
binding with a complex signature, the reader can parse the complete masked
declaration again within the 1,024-byte window. The exported name and line
range must agree with the resolved call. The reader uses only the current
snapshot and skips graph hints on selected-only refresh reads.

A description can rank a use site above a definition whose name does not
appear in the question. After collecting the regular context, the reader
can follow one distinct resolved cross-file call from the leading, unmasked
excerpt. The call site must be inside that excerpt. Its graph record must
identify a syntax declaration by file, name and exact line range. Repeated
calls to that declaration count once. Competing targets, a file with over
512 outgoing edges, incoming queries and partial refresh reads disable this
step. An import alone cannot supply the declaration.

This candidate uses the remaining relation and related-body budgets. It
keeps the original eight-candidate order and carries the actual source line
in the outgoing relation. The reader reuses a file already verified for
the query when possible. A new read must pass the same snapshot, byte and
redaction checks. A large declaration can still be omitted.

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
masking. Equally strong candidates in different files cancel promotion.
These additional clues expire with the question.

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
the code. It can join contiguous masked partitions and trims the result
before an existing excerpt. The two excerpts share the ordinary eight
slots. A detail can belong to a different function in the file. It supplies
no evidence of a call between the two regions.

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
same masked file to finish the excerpt within 1 KiB. The ranking hint alone
cannot establish the function's extent. If the published syntax records give
a unique matching range and its hash agrees, one spare related excerpt can
show the next whole lines inside it. Graph evidence keeps its slots. The
selected-only refresh route never appends this continuation.

Core extracts file-local declarations and uses from the accepted syntax tree.
Each generation binds local and imported calls, JSX tags, constructor sites
and function values against its scanned files.
Configuration inputs come from already observed, redacted project bytes.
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

For a question such as “How does the formatter build labels used by the
calendar?”, the reader looks for the implementation. “Where is the
formatter used?” still asks for usage sites. In JavaScript and TypeScript,
including JSX and TSX, a resolved call in the same file can pair a selected
function with an excerpt showing its arguments. A selected call can also
lead back to a named function. The reader checks the declaration hash,
the masked source and the selected range before spending one of the four
related slots. The compact view favors this pair over whole imported files.
An ambiguous match or a selected-only refresh skips this expansion.

For multi-part implementation questions, Core compares stems in calls
and declarations within the files already selected. It checks the original
lexical spans before refining the excerpts and chooses graph edges from the
delivered ranges. The comparison shares a 64 KiB work budget across masked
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

In a compact query, `locator_columns` lists the fields actually used in
the response. An optional relationship field is omitted only if no body
contains it. The renderer reserves space for the whole fragments that fit
with full metadata before spending saved bytes on additional fragments.
If grouping adjacent lines makes room for another complete fragment,
Observer can place up to eight lines in one JSON segment of at most 256
source bytes. Each label identifies the starting physical line and byte
offset in the body. Count decoded newlines within the segment to recover
subsequent line numbers. Previously admitted bodies remain visible.
Redacted bodies and direct file reads keep individual line labels.
The receipt still lists every displayed and omitted body. Redaction rules,
source coordinates and hashes remain attached to the same evidence.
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

For a shared-control question, the source reader can reserve up to four of
eight candidates for matching declarations. It ranks reuse by distinct
importing files with observed tags. Large projects use the same sixteen-file
verification window for those owners and lexical matches. Returned excerpts
start at the declaration and retain the ordinary hash and redaction checks.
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
line at every hop. A secondary array of row offsets groups named callers
by target. Unrelated symbols in the same file consume no traversal budget.
Nested anonymous callbacks stop the chain. Static call,
JSX and constructor edges can extend a chain. Passing a function to another
call or JSX prop is a separate observation with no execution claim.
Inspection reports file neighbors separately for broader review. The CLI
impact pack uses the published graph for changed historical declarations
and labels that evidence with its basis. Typed Java fields, C#
partial types and route handlers, C ABI entry points, local Maven modules
and literal CMake links add structural evidence. Explicit HTTP comparisons
operate on two authorized, independently verified inspection results. They
do not merge the projects or establish runtime reachability.

## Quality gates and performance limitations

Windows, macOS and Linux share the idle refresh path. The service keeps
one primary refresh process for repeated work. When another project needs
attention, the coordinator can start a second process for one refresh.
Only the primary retains idle checkpoints. Each worker generation has a
distinct identity. A worker change still requires independent verification
before the reader can reuse a previously qualified result.

Both processes report progress to the same event loop. Each has its own
framing limits, sleep detection, stage deadline and operation deadline.
The coordinator accepts only one active writer per root and workspace.
An incomplete exchange retires that process without cancelling the other
project. Registered projects enter the same queue for initial preparation
and later checks. Standalone `watch` keeps its serial execution policy.

Short checks get 250 ms to finish before ordinary background work can use
the second process. A waiting reader can bypass that delay. Periodic checks
without reader demand wait for the primary so they can use its checkpoints.
The service alternates demand and background turns. Within the due queue,
changes, retries and initial work can pass a periodic turn for up to five
seconds. After that, the oldest eligible turn has priority across the whole
queue. A spare worker can take a change while the primary is busy without
resetting the timer's place. Five seconds is a priority threshold. An active
writer can take longer and the service still respects retry backoff.

The coordinator samples CPU counters through libuv when work is pending.
It uses deltas between recent samples, discarding resets and stale readings.
At 85% aggregate CPU use or after a watch-state write taking at least 50 ms,
the service defers overlap and spaces ordinary periodic work by up to 500 ms.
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

A continuously watched private index can step from
15 to 30 and 60 seconds between reconciliations after consecutive unchanged
checks with a healthy native watcher. File events and pending reader demand
can advance the next check. Loss of observation restores the short cadence,
and periodic reconciliation covers missed events and external dependencies.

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
Small policy and authority files are still read; the diagnostic verification
flags describe the work performed, not raw operating-system I/O counters.
When native observation fails, refresh diagnostics retain its bounded reason
with the checkpoint miss. A lost or oversized macOS event batch invalidates
the native stream for all its subscribers. A new subscription cannot reuse
that stream. A fresh full qualification is required for each affected scope.

Before candidate validation, the generation fingerprint checks its fresh source
inventory against the one admitted for the build. Automatic validation can
recheck that inventory between gates when it observes a source change.
A mismatch abandons the candidate, and other scopes keep their checkpoints.
The refresh worker releases the generated buffers once the private candidate is
written. It verifies the qualified artifacts in publication staging and
rechecks source and authority before swapping the active index.
Refresh diagnostics include gate durations, sampled peak RSS per stage and
worker elapsed time on idle checkpoint hits.

For automatic projects, the refresh worker hands the observed inventory,
source audit and verified snapshot directly to qualification under the same
publication lock. The visitor consumes eligible text in traversal order.
Independent reads use at most two workers and 512 KiB of queued file data,
with larger files handled individually under the existing file limit.
On macOS a single relative open rejects symlinks at any component. Other
platforms retain their native path checks.

### Incremental indexing

An automatic project can reuse work from its last qualified snapshot within
the same kit. A new kit always rebuilds from source. The refresh worker
checks the binding, policy, executable, snapshot and manifest before opening
the previous private search image. The qualification receipt binds the image
length and ordered SHA-256 block digests. The worker verifies the pinned
file before copying it into a temporary SQLite database. Missing or damaged
derived data takes the ordinary full path. Unsafe paths and changes during
verification still fail closed.

Core enumerates the effective project and reads the selected bytes again.
It runs the live redaction scan, compares per-file SHA-256 digests and checks
the presence **and absence** of paths used to resolve owners or imports.
Unchanged files can reuse their syntax facts, unresolved references and
search rows. Documents can reuse their sections and local facts. Core
resolves cross-file references, links, decisions, global limits and ordering
against the current inventory. A rename is a removal and an addition.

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

After resolving cross-file relationships, Core groups the sorted facts by
owning path. The private directory stores each group's row count, byte
length and SHA-256 identity over its final fields. Whole-file digests bind
the directory to the exact published `facts.jsonl` and `terms.lex`. The
writer verifies both in memory under the previous publication lock. It
falls back to ordinary rendering when the pair exceeds 256 MiB, an identity
is unavailable or a checksum differs. File safety and I/O failures still
stop publication.

Unchanged groups contribute their original JSON lines. The lexical merge
translates the retained fact row numbers, discards deleted references and
merges freshly indexed rows by key. It copies a posting payload only when
its entire list stays current. It recomputes prefixes and group offsets because
an insertion can move every later group boundary. Sections, decisions, contracts
and runbooks always supply fresh postings. The completed output has the
same order, offsets and size limits as a clean generation.

The independent validation pass can consult the previous sealed records
only. It cannot reuse the candidate's newly computed records. A fresh read
after generation compares all sources with the initial inventory and scans
for sensitive content. Doctor checks this audit against the actual output.
While native observation stays healthy and quiet, intermediate gates can
share this read. They still check the live profile, file identities, ignore
rules and link dependencies. Lost or dirty observations restore complete
checks. A closing pass always rechecks the full selection and source bytes
before admission, even if the event stream missed a change.

Core still assembles and checks the complete artifact set. Where the filesystem
supports private copy-on-write clones, the worker compares each candidate
artifact with the independently generated bytes in 64 KiB blocks. It writes
changed blocks and adjusts the length on the private copy. Publication
verifies the cloned staging files before the atomic swap. Other filesystems
use regular writes and a verified streaming copy. The active head never
shares writable file identities with staging.

The worker loads the published snapshot within the configured size limits.
It verifies both output trees and their common inputs before and after
saving the search image under its new binding. On a quiet automatic project,
the closing read also scans the sources for sensitive content. The observer
can consume that inventory, audit and verified manifest once under the same
uninterrupted read lock. It rechecks file identities, membership, exclusions
and dependencies. A lost observation or a different output route requires
a fresh read. Saving the qualification checks the live sources again and
verifies output bytes as it loads the final manifest. A one-file update
still pays for these project-wide checks, global ordering and serialization.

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
`validation_verified_source_files` counts explicit source rehashes and
`validation_metadata_only_files` counts intermediate file checks that
shared the live observation. `candidate_reused_files` counts unchanged
clones. `candidate_reused_bytes` includes matching blocks in changed files.
`publication_cloned_files` counts verified staging clones. These are
logical counts. Physical disk allocation depends on the filesystem.
`transfer_observation_reused` reports whether the observer consumed the
closing read. In that case `source_transfer_verify_ms` includes the source
audit that would otherwise run separately after the image transfer.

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
file read bound to the published snapshot. It suppresses document conclusions,
relationship claims and whole-project coverage. An import can suggest a
file to probe for an exact, unambiguous declaration named in the question.
The reader verifies that file and span independently and returns the text
without asserting that the import still resolves. A request takes a fresh event token
without advancing the reader's original token. It checks project authority,
the active lifecycle, ignore rules, publication and cache identities, link
dependencies and monitor health. Every selected file must match its published
hash. Redaction, byte limits and the final metadata and event checks apply
before delivery.

A request gets at most one selection attempt. It reserves a waiting slot and
uses an execution slot while checking evidence. If there is no verified match,
the request retains its original deadline and FIFO position for the replacement
reader. A cancellation, failed check or empty selection cannot become a
successful empty answer. The optional selection yields immediately if publication owns the
index lock. The old reader retires when the head changes. A new reader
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

During refresh, `source_freshness_ms` totals the reader's preparation
checks. `source_terminology_ms` measures loading the publication glossary
and `source_routing_ms` measures building file routes. These counters
describe work inside preparation. The resident's request wait and the
worker's full lifetime are measured separately.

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

Registry polling can retry at most one failed enrollment per scan, in
deadline order. Each retry belongs to the same root and workspace identity.
Due watches keep their turn before the retry. A pending worktree observation
can also finish its second check, with the ordinary coalescing delay. A
fixed cutoff limits each watch to two turns ahead of that retry, even if
files keep changing. This orders work before dispatch. It neither interrupts
a running publication nor grants access to an unqualified index.

A cold on-demand reader starts a separate process. Before serving its first
request, it rechecks the qualified generation, including a fresh worktree
inventory through `GenerationAdmission::reuse`, then opens its query session.
The service holds a separate in-memory comparison digest for each successfully
checked automatic project. A cold reader or a replacement refresh worker can
reuse the structural doctor result only after independently observing the same
binding, lifecycle, policy, receipt, inputs, outputs, link dependencies and
secret scan findings. The profile check, live audit and final byte verification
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

After a publication the worker runs doctor on the destination and derives
the comparison digest from the saved receipt, including its timestamp and
image seal, and the updated binding. The next reader and the first
background reconciliation after the swap can compare their independent
observations immediately. The swap invalidates the idle checkpoint. The
worker must recheck the content before creating another one. A reader
opening a different snapshot is discarded. Pending requests keep their
original deadlines.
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
For a matching automatic-project qualification, the source fingerprint and
doctor's source secret scan use the same bounded, verified read of each eligible
file. Any mismatch requires the ordinary checks, including redaction validation.
The qualification pass streams the verified artifacts into the reader's
private backing and transfers ownership of the parsed manifest. Both use the
same bounded read of each artifact.
Admission begins with a complete inventory and always ends with complete
membership checks around source/output byte verification. This observation is
not a persisted qualification certificate. Source bindings point into the held
immutable manifest rather than copying its metadata rows.

The refresh watchdog measures individual validation gates, including profile,
integrity, doctor, vacuum and freshness. A new gate starts a new 60-second stall
window. A repeated progress frame cannot extend that window or the 180-second
operation deadline. Long timing lists are rounded for history, retaining the
last gate and prioritizing the most expensive stages within 512 bytes.

Explicit checkpoint/resume operations use bounded
session workers. They recheck ordinary project authority, freshness, safety and
current snapshot bytes without constructing the source-discovery reader. They
share existing per-project FIFO ordering and the service's two execution slots;
they neither evict nor wait for an otherwise qualified source reader. A project
still undergoing qualification retains its bounded readiness wait.

When a source edit supersedes a refresh, Observer withdraws readiness
and access to selected fragments. It can keep an idle automatic reader
in memory while waiting for the next observation. Only a successful
stale observation of the same published head can restore selected reads.
The reader checks the current rules and bytes for each such request.
Publishing a new head invalidates requests bound to the previous one.

Observer shares a macOS FSEvents stream only between monitors with
identical normalized root sets. Each subscription retains its own predicate,
invalidation token, sticky health and teardown fence. A weak process-local registry
does not retain unused streams; native root/loss events prevent stream reuse.
The existing idle reconciliation, descriptor reserve, cache limits and selected
source verification remain mandatory. Linux and Windows retain their native
backends. Shared-root lifetime, concurrent subscription, root replacement and
controlled descriptor-pressure fixtures cover this optimization.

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

Persistent refresh admission also retains one process-local executable hash behind
healthy native events, fresh file identity, size, modification/change time and
running-image checks. Replacing the named executable invalidates it and the
qualification key. Unavailable events restore full binary hashing. One-shot CLI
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
`verification_level: source-inventory-and-metadata-observed`; it does not create
a new full-audit receipt. Query/read still verify the selected source bytes.
Current source bounds each active refresh to three minutes, with a 60-second
deadline per stage. A recognized stage change renews the stage budget; repeated
heartbeats, invalid stages and regressing elapsed times do not. Suspend and
cancellation checks remain active. System sleep between completed operations
starts a new operation clock. Bootstrap validation shares one independently
generated expectation across its integrity gates, then transfers the validated
candidate's admission and reader cache to the published generation.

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

One-shot and resident queries share the context delivery module. It owns source
view projection, response fields and delivery summaries. The bounded renderer
returns its structured receipt alongside the text; internal summaries consume
that receipt directly. Callers retain admission, publication locks and final
source/authority verification. Retained partial context keeps its distinct
verification and unknown-delivery semantics.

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
stream. Index preparation and cache persistence each retain a 30-second
deadline. Transferring a candidate between distinct output trees still
requires independent checks of both trees.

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
Refresh progress records qualification cache, snapshot, generation, profile,
doctor, adoption, fingerprint and full-readiness stages. These fixed identifiers
and their durations survive a worker timeout in bounded service/history
diagnostics. Each stage retains a 60-second stall limit, with a separate
180-second operation limit. The snapshot, inventory, comparison and stability
labels inside observation all share its original 60 seconds. Repeated
heartbeats never extend a deadline. Refresh diagnostics include the trigger,
queue delay, interactive demand, temporary worker use, watch write latency
and CPU usage when available. These measurements confer no authority.
The 2 KiB work record marks compacted detail with `truncated`. If needed,
the service rounds timings and keeps the highest recorded worker RSS
and the final stage's RSS when sampled. The project diagnostic also keeps
the last timeout stage during the current service run.

The macOS/Linux Sand TUI uses statically linked FTXUI for layout, input and line charts.
It reads the existing local service, usage snapshot and storage inventory; opening
it does not enroll projects, start another service or publish an index.

The UI source profile also covers the macOS Objective-C++ host and Cocoa method
implementations in its headers. Core observes their selectors and source ranges
without loading Cocoa; include files with a `.inc` suffix still require direct reads.
The former optional web query panel and its HTTP adapter have been removed;
its numeric history, metrics and portfolio producers remain independent tools.

## Persisted compatibility

The standalone Server, HTTP delivery client and deployment tooling have been
removed. Observer sampling, metrics and private outbox export are local-only.
Strict persisted-state validation retains existing observation metadata, identity
pins and stored receipts without sending, acknowledging or deleting queued data.
The local kit uses its own local service for CLI, MCP and Monitor.
