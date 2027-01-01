# Performance and change review

The aim is to answer a developer's question with the correct evidence,
even during an edit or another project's cold start. Follow the
[reliable answers acceptance criteria](reliable-answers.md). Keep JIT
and bytecode outside this work. Production builds stay on C++20.

## Scope of the current release candidate

The performance work stops at verified snapshot loading, cache restoration,
graph construction, retrieval and delivery of the first useful answer.
Close the candidate with regression review and the
[source and package checks](agent-maintenance.md). Reopen optimization for
a reproducible incorrect result, loss of availability or a measured
regression. Keep experiments with other implementations separate from the
release checklist.

The review scope includes static paths to tests, comparison of supplied
captures, file-level navigation in a capture and group-level graph hints.
The experiments at the end of this document belong to later work.

## Available in this checkout

Use [impact inspection](cli.md#inspect-evidence) on a current file. A
three-hop caller chain can include up to three short test or example
witnesses. Read the steps from the changed declaration outward. The last
step names a test candidate. Only direct static calls count toward a test
path. A callback or import cannot certify that a test exercises a change.
`depth_reached` records a visit at the hop boundary. `budget_exhausted`
indicates that an edge could not be examined. Neither flag proves what
lies beyond the visible results.

In Monitor, select a group in the project graph. Incoming and outgoing
counts refer to distinct groups among the displayed edges. Amber links
highlight the selected group's return paths. A high incoming count can
indicate a shared dependency. Follow a neighboring group to inspect its
files. Off-page counts refer to sites and stay separate. Changing pages
or snapshots recomputes the analysis.

### Retrieval and graph storage

Each published graph owns one array of file-edge IDs. Its incoming and
outgoing lists are slices of that array. Each connected site contributes
one ID in each direction, in publication order. Unresolved sites stay in
the inventory and still count toward the applicable work limits. The
builder reuses the previous path only on an exact match within the same
publication. File adjacency and callable vertices have separate meanings.
The builder finishes the file lists before assigning any call vertices.

For bounded ASCII fields, the scorer reuses the compact spelling it has
already prepared within the request. An absent 32-byte suffix can rule
out a 33–128 byte spelling. A suffix hit still needs the complete spelling
and lexical checks. Unicode folding, longer queries, oversized fields and
prefix rules retain their conservative fallbacks. Original field position
still breaks equal-score ties.

When measuring parallel work, collect both the search and a snapshot-bound
read of a missing range. Use request IDs to join the two service records.
Separate time waiting for a worker from time spent on document ranking,
source lookup and final verification. Report the first pair separately
from warm requests. Measure joint latency directly. Individual p95 values
cannot be added to obtain a p95 for the whole operation.

For a cold comparison, prepare independent copies of the same input files
with each binary and keep each binary at its original path. Start a new
service for each run. Report client setup time separately because readers
can begin opening before the first query. Record both the first pair from
submission and the last project's first pair from service launch. Reader
preparation and admission waits overlap. Compare the same queries again
under a fixed rate of file opens, leaving the search cache locks alone.
Exercise lock contention separately with a disposable synthetic project.
Check that the oldest fresh query survives and that a hard refusal stays
immediate. Keep all attempts and distinguish end-of-run RSS from peak RSS.

For reader storage comparisons, confirm the active path for each reader
using `reader_preparation.source_cache_cloned`. Separate preloaded readers
from ordinary opens. Keep the same page size and search cache target.
Replace a test slot while the old reader is open, evict its cached pages
and verify that it still sees the original bytes. Check the independent
publication and source fences before accepting a response. Include
temporary-table spill and the writable incremental path in the checks.

When updating SQLite, rerun `shin-context-source-discovery-index`. The
fixture changes stored text without changing its length or updating FTS5
postings. Checking the backing table alone must succeed, while the whole
database check must catch the disagreement on a read-only connection.
The reader must reconstruct the expected results from verified inputs.

### Review saved changes locally

The optional maintainer tool reads compact JSON from standalone Core.
Use a disposable checkout with an explicit profile. Publish the baseline
to an isolated output directory, edit the checkout, then capture impact
**before** rebuilding. Save captures outside source inputs.

```sh
shin-context --profile "$PROFILE" --profile-dir "$PROFILES" \
  --root "$ROOT" --out-dir "$INDEX" impact --depth 2 > "$OUTPUT/change.json"
python3 tools/review_impact.py "$OUTPUT/change.json"
```

Pass up to eight captures for the same root and profile in the order
you want to review. Each retains its snapshot, worktree and omissions.
The tool follows no embedded paths and runs no Git commands or tests.
It groups declarations by file, kind and name. An equal span hash links
adjacent observations only. It cannot establish Git ancestry or a rename.
Ambiguous overloads and incomplete scopes require manual review.
The file map ranks at most twelve files by distinct incoming callers,
then outgoing files, within the captured named calls. The list of unchanged
callers refers to the old graph and the observed bytes of the caller.
Inspect each call before deciding whether a change would break it.

To review one file, use its exact project-relative path in a capture.

```sh
python3 tools/review_impact.py "$OUTPUT/change.json" --focus src/cart.ts
```

Each capture gets an independent `focus_map`. Start with `callers` to find
files that use the selected file. Follow `callees` to see which files it
uses. Each direction lists up to six files, ranked by distinct captured
sites with path order breaking ties. An example gives the caller, call
line and target declaration line in the published snapshot. Same-file
calls are counted separately. A file can appear in both directions.
`omitted_files` counts additional neighbors in this capture. Check its
coverage before drawing conclusions. `no-captured-named-call` means only
that the capture supplied no matching direct named call.

Add `--forbid 'src/ui/=src/storage/'` to flag direct named calls crossing
that directory boundary in the captured baseline. The option accepts up
to 32 rules. Both directories must be project-relative with a trailing
slash. The comparison runs on the bounded historical sites. An empty
result cannot certify the architecture or cover the new worktree.

To compare an explicitly supplied run with the last **published baseline**,
add `--observations "$OUTPUT/run.json"`. Supply the exact root, profile
and snapshot from that capture, a run label and up to 512 unique calls.

```json
{
  "schema_version": "shin.review-observations.v1",
  "root": "/example/project",
  "profile": "example",
  "snapshot_id": "fnv1a64:0000000000000000",
  "run": "checkout-smoke",
  "calls": [
    {"from": "src/cart.ts", "source_symbol": "total", "source_start_line": 7,
     "line": 10, "to": "src/price.ts", "target_symbol": "price", "target_start_line": 2}
  ]
}
```

The comparison distinguishes the same static site, a different target at
the same site, and a site absent from the capture. Reports are caller
assertions. Dynamic dispatch and omitted edges may explain a difference.
Keep normal test and release gates. Neither the trace nor the report
grants access, establishes coverage or replaces an execution receipt.
For cross-project boundaries, use the existing
[comparison with two explicit snapshots](native-client-setup.md#compare-contracts-across-projects).

## Measure the cost of useful evidence

Run production C++, an alternative C++ implementation, Rust and Blood
on equivalent inputs when isolating a kernel. Keep the optional languages
out of installation and ordinary CI. Check every result before timing.
Separate the cost of constructing input, allocating scratch space, crossing
the language boundary and returning owned output. A specialized kernel
cannot stand in for the complete production path.

| Operation | Experiment | Invariant |
| --- | --- | --- |
| Source ranges | Count, scan, find delimiters, reuse verified offsets | Identical bytes and physical lines, including the final empty line |
| Tokenization | Compare byte scans, normalization and vectorized scans | Preserve case, Unicode and identifier boundaries |
| Candidate selection | Compare postings, bit sets and bounded top-k | Identical admitted paths, ordering and tie handling |
| Passage ranking | Reuse field evaluations within a query | Identical visible evidence, omissions and isolation between questions |
| Graph storage | Compare dense IDs and adjacency offsets with current indexes | Preserve edge direction, owner identity, ambiguity and unresolved sites |
| Graph traversal | Compare bounded breadth-first walks and scratch reuse | Preserve shortest witnesses, gaps and work charged for rejected edges |
| Freshness | Measure observation, file opens and verification independently | Detect replacement and same-size edits with restored timestamps |
| MCP delivery | Compare intermediate JSON, size accounting and final encoding | Preserve the 8 KiB source view, escaping, locators and receipts |
| Incremental publication | Compare single edits, bursts and no-op refresh with a full build | Same facts, links, exclusions and snapshot evidence |

Alternate the order of builds. Record workload, compiler, hardware, input
size, warm and cold time, p50/p95, allocation cost, peak resident memory,
disk use and refusals. Repeat on independent projects and with four
concurrent clients. Check the first useful span and the time through the
last required read. A microbenchmark alone cannot establish an improvement
in end-to-end latency. Stop a line of investigation when its measured cost
does not justify added complexity.

## Further review experiments

1. Compare added, changed and removed declarations across two explicitly
   selected revisions. Retain both identities. Keep previous callers of a
   removed declaration separate from current sites. Trace a symbol's history
   across multiple comparisons and expose ambiguous moves.
2. Give a reviewer the untouched callers, changed contracts, affected tests
   and unresolved dependencies. Include the file, line and reason for each
   suggestion. Use test execution and coverage only when tied to the right
   revision. Uncertain coverage requires the full suite. Release gates always
   run in full.
3. Follow HTTP handlers, message consumers, callbacks and storage operations
   across explicitly authorized projects. Preserve every project and snapshot
   boundary. Record alternative paths and the reason a walk stopped.
4. Compare static edges with explicitly supplied observations from a named
   run. Keep unmatched endpoints visible. Never infer execution, test
   coverage or absence from a static path or a missing trace.

## Further graph experiments

- Extend the offline focus map to interactive exploration of a verified
  repository. Distinguish displayed neighbors from all indexed sites.
- Highlight cycles, concentrated dependencies and policy violations. A cycle
  between aggregated folders is a review hint. It does not prove file-level
  recursion or a broken architecture.
- Let a developer jump from a step to verified source and back. Distinguish
  static, observed, potentially affected, conflicting and test relationships
  with labels as well as color. Preserve paging, snapshot invalidation,
  keyboard navigation and both desktop languages.

Keep private examples and benchmark runs outside the repository. Use
synthetic counterexamples for regression tests. Project registration,
approval, exclusions and freshness checks apply throughout.
