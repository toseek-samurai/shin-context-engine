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

The immutable reader lazily decodes its graph once per publication. Readers
still check live evidence, source exclusions, access and snapshot identity
on every request. The compact view prioritizes incoming sites for usage
questions, matching declarations for definition queries and the first
ranked excerpt ahead of unrelated whole files. Locators, omission receipts
and byte budgets remain independent of text order.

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
the second process. A waiting reader can bypass that delay. Overlap requires
at least four available logical CPUs and a combined reservation of at most
one quarter of effective physical memory, capped at 6 GiB. Each job reserves
at least 2 GiB for admission. The estimate for a running job also covers
its current RSS and highest observed stage RSS. Available memory must cover
the outstanding reservations plus 2 GiB of headroom. These estimates guide
admission, with serial fallback when measurements are missing or capacity
is insufficient. They impose no new size limit on any project.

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
with the checkpoint miss. After a macOS event loss or oversized event batch,
the worker reopens the selected source and workspace scopes without their
shared ancestor. The next checkpoint still requires a fresh full qualification.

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
expected exclusion digest between sessions. The reader checks the live
rules on entry, before expanding related context and again before handing
back the result. This includes directories where a new `.gitignore` could
appear. On POSIX systems each pass can use one open project directory
to check for missing rules with relative paths. It repeats every lookup,
reads existing rules through the ordinary bounded reader and verifies
that the project path still names the opened directory. A negative result
never carries over to another pass.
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
TUI. `ui/` owns the shared timing and usage presentation and the compiled EN/RU
catalog. `tray/` adapts these results to macOS and Windows and `tui/` adapts them
to the terminal. Both desktop hosts use the same native review and apply
operation for selected agent settings. Language preferences never change
protocol fields or project data.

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

Background refresh keeps an optional in-process qualification checkpoint. On
macOS its FSEvents stream coalesces source, output and private control roots to
their common ancestor, filtering events back to the selected scope. This reduces
WatchRoot ancestor descriptors; source inventory/metadata, root identities,
publication and authority checks still fence reuse. Resource pressure discards
only the optional checkpoint and restores the full qualification path.
Refresh progress records qualification cache, snapshot, generation, profile,
doctor, adoption, fingerprint and full-readiness stages. These fixed identifiers
and their durations survive a worker timeout in bounded service/history
diagnostics. Each stage retains a 60-second stall limit, with a separate
180-second operation limit; repeated same-stage heartbeats extend neither.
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
