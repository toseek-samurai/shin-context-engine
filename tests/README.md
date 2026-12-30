# Tests and experiments

Run registered checks through CTest. The directory describes ownership; it does
not decide which checks run. The root [CMakeLists.txt](../CMakeLists.txt) registers
Core checks, and [observer/CMakeLists.txt](../observer/CMakeLists.txt) registers
Observer checks. Test names, timeouts and assertions remain independent of file
locations.

## Layout

| Directory | Contents |
| --- | --- |
| [core](core/) | Native Core regression tests, test drivers and their shared Windows ACL helper. |
| [integration](integration/) | CLI, adoption, agent integration, lifecycle and release-contract checks; the adoption jq helper stays with its runners. |
| [tooling](tooling/) | Tests for developer tools, reports, client hooks and installed-service diagnostics; static-analysis and leak runners. |
| [benchmarks](benchmarks/) | Performance drivers and isolated C++ experiments. Experimental headers stay beside their implementations. |
| [research](research/README.md) | Retrieval comparisons, semantic and agent-workflow experiments, their shared Python modules and hermetic regression tests. |
| [fixtures](fixtures/) | Synthetic input projects, policies and expected results. Fixture-local runners stay beside their inputs. |
| [evidence](evidence/) | Reviewed qualification records, including [native update recovery](evidence/native-update-recovery-20261024.md). Raw local logs and generated indexes belong outside the checkout. |

The research modules form one import cohort: paired agent runs and semantic
comparisons share preparation, policy and source-validation code. Their CTest
regressions run without downloading models or starting an agent campaign.
Optional experiments have their own explicit prerequisites, including the pinned
[semantic requirements](research/semantic-pilot-requirements.txt).

Current agent and retrieval experiments pair an English question with an
independent English paraphrase. The two formulations keep separate gates.
The paired workflow verifies the frozen input policies, applies
[the English prompts](fixtures/english-query-paraphrases.json) and binds the
effective questions and rubric to a new digest. Historical control IDs and
frozen inputs retain their original bytes. Unicode fixtures exercise literal
matches, file paths and byte offsets regardless of the UI locale.

Component-specific checks stay with their owners: [Observer](../observer/tests/),
[native installer](../observer/installer/), [desktop UI](../observer/tray/),
and the test directories under `shared/`. This keeps component builds independent
of a single global test launcher.

## Compare source retrieval

Keep query inputs, answer ranges and run outputs in a private directory outside
the checkout. Freeze the question and the lines that justify the answer before
evaluating a change. Use different projects for development and the holdout.
Once a holdout has informed a change, keep it for regression coverage and choose
new projects for the next independent check.

Build `shin-source-retrieval-replay` with testing, source discovery and native
Observer enabled. The macOS and Linux kit configurations also build the Core
CLI. Their CI jobs require a passing `shin-context-source-retrieval-native`
case in the CTest report. The separate `shin-context-source-retrieval-replay`
case exercises the Python evaluator.

Run the recorder in each build directory. It runs normal source
queries against an isolated index, including freshness checks, and renders
the 8,192-byte Observer view with fixed-width test identities. Its output
contains source paths, ranges, clipped line boundaries,
the one-based shown-body inventory and sizes. Question text and source
bodies stay out of the output.
Use the same project alias, source tree, profile, snapshot and requests for
both builds. The recorder accepts up to 512 questions in a 256 KiB file.

```json
{"project":"queue","questions":[{"id":"queue-1","question":"Where is pendingPackets defined?"}]}
```

Run the two builds separately. Concatenate their JSON arrays across projects
with `jq -s 'add'` for each build. Keep the labels in a separate JSON array.

```sh
"$BUILD/shin-source-retrieval-replay" "$ROOT" "$INDEX" "$PROFILES" generic-source "$REQUESTS" > "$OUT"
python3 tests/research/evaluate_source_retrieval.py "$LABELS" "$BASELINE" "$TRIAL" \
  --labels-sha256 "$FROZEN_DIGEST" --require-line-edges --require-no-regressions --require-holdout-gain
```

A label binds `id`, `project`, `snapshot`, the exact UTF-8 `question_sha256`,
`split` (`replay` or `holdout`) and `alternatives`. Store the SHA-256 of the
labels file separately before running the trial. In the example below,
the caller and guard together are sufficient. A single alternative
implementation can also satisfy the case.

```json
{"alternatives":[[["queue.c",8,12],["guard.c",4,6]],[["bridge.c",2,19]]]}
```

All line intervals are inclusive. A cut line counts as complete only when the
union of the delivered pieces covers every non-whitespace byte. A newline by
itself cannot satisfy a label for the preceding statement. The recorder stores
only counts for these boundaries. Use the same recorder for both builds.
The report separates candidates, native bodies (including related code)
and the text delivered to the agent. The recorder checks each span hash
against the masked source. It records hidden candidate lines even if a
body never fits. Omitted bodies cannot complete visible evidence. The original
overlap metric tracks the first range of the first alternative. With
`--require-holdout-gain`, the comparison fails on any visible coverage loss,
loss of an original overlap, or no newly complete holdout case. Review the
changed cases for answer quality and check latency and memory separately.
Full line coverage alone cannot establish that the code answers the question.

For candidate selection changes, `--require-no-regressions` also rejects a
loss of labelled coverage at any earlier stage. Inspect `by_project` and
`changes` even when the total improves. The `context_displaced` count
and `displaced_context_cases` IDs flag any formerly complete visible line
that is no longer fully covered, including lines outside the labels.
Review these separately. A substitution can remove useful context or
replace irrelevant material. Keep manually written questions separate from queries
derived from symbols, comments or test titles. Record a new holdout before
using a previous one to diagnose failures. Compare the same workload on
fresh and restored readers, including peak process memory and disk usage.

## Run checks

On Linux/macOS, run from the repository root with an external build directory:

```sh
cmake -S . -B /tmp/shin-core-build -DCMAKE_BUILD_TYPE=Release \
  -DSHIN_CONTEXT_BUILD_SOURCE_DISCOVERY=ON \
  -DSHIN_CONTEXT_BUILD_SEMANTIC_EXPORTER=ON \
  -DSHIN_CONTEXT_TEST_BENCHMARKS=ON
cmake --build /tmp/shin-core-build --parallel 4
ctest --test-dir /tmp/shin-core-build --output-on-failure --parallel 4
```

For the Observer and its Core companions:

```sh
cmake -S observer -B /tmp/shin-observer-build -DCMAKE_BUILD_TYPE=Release \
  -DSHIN_OBSERVER_SOURCE_DISCOVERY=ON -DSHIN_OBSERVER_MCP=ON
cmake --build /tmp/shin-observer-build --parallel 4
ctest --test-dir /tmp/shin-observer-build --output-on-failure --parallel 4
```

Use `ctest --test-dir /tmp/shin-core-build -N` to list registered checks, or `-R` to select
one by name. A direct shell runner still accepts the arguments documented in its
usage message; invoke it from `tests/integration/`, `tests/tooling/` or
`tests/benchmarks/` as appropriate. See [CONTRIBUTING](../CONTRIBUTING.md) for
verification and source-only boundaries.

Use `ctest --test-dir /tmp/shin-core-build -R '^shin-context-source-discovery'`
to run the search, index and 10,001-file capacity checks. Both Windows smoke
presets require all three. Each has a separate 60-second CTest limit and
reserves four slots so the storage-heavy fixtures run separately. Running
`shin-source-discovery-tests <scratch-directory>` directly still executes
both search and index checks.

The index check compares streamed private cache images with SQLite's
own serialization, including a partial last block and an interrupted write.
The search check compares resident posting windows with SQLite BM25 on dense and sparse
row IDs, including ties, uncached terms, interrupted scans and recycling.
It also checks path and fragment projections, repeated identifiers and
the scores and offsets of required and optional declaration matches.
The `shin-context-source-chunking` test distinguishes complete text ranges
after syntax errors from truncated partitions and parser limits.
Run `ctest -R '^shin-context-large-automatic-source$'` in the build directory
to exercise file routing. It checks for additional owners beyond the first
vocabulary window, verifies same-size edits with restored timestamps and
compares masked results after an interrupted refinement.
Observer's `shin-local-incremental` repeats the searches in reverse order
after each publication and checks the scores against a clean build.
`shin-context-compact-terms` compares a multi-run merge with an independent
dictionary in both clean and incremental builds.

### Measuring document retrieval

Core CI and `make check` enable `SHIN_CONTEXT_TEST_BENCHMARKS`.
The `shin-context-benchmark-smoke`
test compares compact answer hashes, checks peak memory and exercises the
prepared field estimate with an allocated ASCII probe. To run it locally,
configure with `-DSHIN_CONTEXT_TEST_BENCHMARKS=ON`, build the default targets
and run `ctest -R '^shin-context-benchmark-smoke$'` in the build directory.

Use a Release Core build and a disposable, already generated index. With one
English question per line, run both drivers on the same snapshot and in the
same question order.

```sh
cmake --build "$BUILD_DIR" --target shin-brief-bench shin-brief-profile
for driver in shin-brief-bench shin-brief-profile; do
  "$BUILD_DIR/$driver" "$ROOT" "$CONTEXT_OUT" "$PROFILE_DIR" "$PROFILE" \
    < "$QUESTIONS" > "$REPORT_DIR/$driver.jsonl"
done
```

Each driver loads one verified snapshot, then opens a retrieval session per
question. It uses the same compact Brief limits as the local service, four
records with at most two per document. Compare `ordinal`, `snapshot`,
`evidence_count` and `compact_hash` before interpreting the timings.
The output omits question and evidence text. Keep reports private.

Use `shin-brief-bench` for latency and peak process RSS. `total_ms` includes
session setup, query preparation and the compact Brief. Loading the snapshot,
hashing the result, source retrieval, service readiness and transport are
outside that interval. Peak RSS includes setup and all preceding questions.
On Windows this is the process peak working set. Both Brief drivers emit
`null` if the OS cannot supply a measurement.

Use `shin-brief-profile` for attribution only. Its extra timers count calls
and exclusive wall time for candidate lookup, owner metadata, row offset
lookup (including initial directory construction), row decoding,
field scoring, evidence selection, document lifecycle, projection and
exclusion checks. The score phase covers each uncached row, including
field construction, early rejection and final row weights. Compare total
latency with older builds that timed only the inner scoring loop.
The opening exclusion check belongs to `session_ms`.
For automatic projects, `phases.exclusions.calls` counts the two checks
inside Brief at admission and return, plus a third when the manifest
lists document relations or reports omitted ones. Compare the route and
the answer with the baseline even when this count changes.
Uninstrumented work and timer overhead remain in `other_ms`. The `plan`
field lists attempted routes in order, fallback use, candidate visits and
score computations and reuses. Rejected attempts still count.
`plan.field_score_probes` counts eligible comparisons that reach the field
table after score bounds and byte filters. `plan.field_score_reuses` counts
hits, including zero scores. Both reset on each question. The table shares
the row budget, so a saturated request can recompute more complete rows
while visiting the same candidates. Compare the answer and the logical
visits independently of these counters.
`source_fact_choices` measures standalone source facts below the ordinary
match threshold. `considered` counts distinct matches in each planning pass,
`admitted` counts insertions including replacements, and `retained` counts
the units left for final selection. These counters accumulate across passes
and reset for each question. They do not count delivered results.
`candidate_strategies` counts per-store threshold decisions for empty
results, single lists, membership probes, dense arrays and sparse maps.
One question can have several attempts across five stores. The counters
describe physical work and do not change the logical plan. `vocabulary`
reports how many fields built a projected or full vocabulary and the total
number of keys materialized in those fields. Direct matches and rejections
that avoid vocabulary construction do not count. `field_work.input_fields`
counts fields offered for scoring. `pruned_fields` counts those ruled out for
every query group before constructing the scoring state. For remaining fields,
`field_work.eligible_pairs` counts field and query group pairs after the
score bounds. Subtract
`field_work.byte_mask_rejections` to obtain the number reaching the field
cache or lexical matcher. `shared_probe_misses` counts comparisons where
one failed substring probe ruled out all aliases. `skipped_terms` sums
the other alternatives in those groups. Neither counts field cache hits.
`spelling_work` describes the bounded compact probe and the direct word
check. `compact_positions` counts possible starts in folded bytes.
`compact_skipped` counts positions rejected in complete blocks of 16
before exact substring comparison. `compact_false_blocks` counts blocks
that passed the two-byte test but failed the exact search. A block
counts once even if several positions pass the initial test.
For direct word checks, `word_positions`
counts possible starts in the original field, `word_visited` counts those
actually examined and `word_comparisons` counts those requiring a full
spelling comparison. These counters reset for each question.
These counts measure work inside a row. They do not change row
visits or the candidate budget. The measurements contain no field values.
For projected vocabularies, `key_work.length_matches` counts emitted keys
with a requested length. `exact_probes` counts how many also passed the
initial-byte filter and needed an exact lookup. Repeated keys count each
time. `phrase_normalizations` counts extra normalizations at phrase
confirmation across both full and projected vocabularies.
Neither driver assesses live project readiness or evaluates an agent's answer.

### Native Windows checks

Configure and build with the [Windows presets](../docs/building.md#native-windows-development-builds).
Keep `SHIN_BUILD_ROOT` set to the same absolute external directory when running
CTest. From the repository root, `ctest --preset windows-native-smoke` selects
the native Core subset. From `observer/`, `ctest --preset windows-desktop` runs
the complete standalone Windows registration; `-N` lists its inventory.

The full desktop suite requires an unelevated interactive session, symlink
creation rights for refusal fixtures, and a protected CMake executable for the
machine-image check. Read the build guide's prerequisites before running it.
`windows-desktop-smoke` selects the hosted-runner subset and does not replace
the full local suite or ZIP/MSI and installed SCM qualification.

`shin-windows-package-version` exercises MSI version ordering, numeric bounds,
invalid-version refusal and reproducible product identities on every platform.
It is also in Windows smoke CI. The separate `windows-kit` preset disables
source-test registration; qualify its exact ZIP/MSI with the procedure in
[Windows source status](../docs/windows-desktop.md#installer-presentation-checks).

Monitor render checks write PNGs and `result.json` under the external build's
`tray/render-check/` directory. Overview, Projects and Models have 30 connected
or retained-disconnected frames and 15 first-run frames without a service reply.
There are also 20 documentation-warning frames.
The latter cover EN/RU project lists and details at all five viewport sizes.
Inspect representative images as well as the nonblank and action-bounds checks;
the compact layout intentionally shortens text while retaining the full report.

### Shared refresh regressions

`shin-local-admission-retry` covers the early retry for a waiting reader
after a source change interrupts observation. It checks cancellation before
the timer fires and while capacity is unavailable. A retained scheduling
hint and a second interruption must preserve the ordinary delay. The Windows
desktop smoke preset includes this test.

On macOS, `shin-context-source-observation` reserves four CTest slots for
its wide-directory scans. The 30-second deadline and the serial and
parallel comparisons are the same when running the test in isolation.

`shin-local-idle-refresh` exercises the shared process-local background
checkpoint: unchanged passes, independent project scopes and bounded eviction,
persistent worker reuse, executable-hash invalidation,
same-size source edits with restored mtime, additions/deletions, generated-output
corruption, changed private configuration, monitor loss, cancellation and suspend
boundaries. Idle reuse must report no content revalidation; changed inputs must
enter the ordinary full path. Fixtures and copied worker executables remain in
owner-private temporary directories. This source test does not qualify an
installed package or measure fan speed.

On Windows, `shin-local-idle-refresh` keeps the persistent worker and
its dependent checks in one process. `shin-local-refresh-handoff` covers
the independent handoff, recovery and canonical authority fixtures.
The desktop smoke preset requires both tests with 60 seconds each.
They share a CTest resource lock with `shin-local-incremental` so that
separate publication workloads do not compete for storage.

`shin-local-refresh-races` runs the same native scenarios on Windows and POSIX.
The Windows fixture creates an owner-private temporary directory; POSIX keeps
its `mkdtemp` fixture. Initial bootstrap, automatic refresh, cached queries,
documentation-warning retention/clearing and strict refusal cases are shared.

The [runner](../observer/tests/run_refresh_race_tests.py) starts three isolated
process groups: documentation, races and safety. Core's stdout capture and all
mutable fixtures stay process-local. The groups share a 40-second deadline;
the enclosing CTest timeout remains 45 seconds and reserves three processors.
A failed group or expired deadline fails the test. Each native group retains
the original retry floors, assertions and resource limits.

Use CTest's `-R '^shin-local-refresh-races$'` filter for the full regression.
For diagnosis, the native test executable also accepts the profile-registry path
followed by `--group documentation`, `--group races` or `--group safety`.
Invoking it with only the profile path runs every group serially and is not
a substitute for the bounded CTest run.

## Adding a check

- Choose the directory by responsibility. Keep native test support with the
  tests that own it, and keep mutually importing Python modules together.
- Register automated checks in the owning component's CMake file. Benchmarks and
  operator probes do not become release gates merely by residing in `tests/`.
- Put reusable synthetic input under `fixtures/`; retain a local runner when it
  depends on that fixture's shape. Do not move fixtures to match every launcher.
- Resolve repository inputs from the source root, rather than the caller's
  working directory. Update source locators in scripts and machine contracts
  when moving a runner.
- Use disposable external state for indexes, installations, reports and model
  assets. Preserve safety, failure, concurrency and resource assertions when
  changing a check.

### Windows release artifacts and macOS status item

`tools/qualify_windows.py` verifies MSI tables and compares the administratively
extracted MSI payload with the ZIP, then runs `windows_kit_test.py` without
elevation. `tools/qualify_windows.ps1` supplies a disposable standard account on
GitHub-hosted VMs only. It never installs an MSI or enrolls a real project. The
result binds archive hashes, source commit and run attempt for the guarded
publisher. `tools/test_publish_preview.py` rejects incomplete platform matrices,
wrong provenance, changed receipts and payloads before release visibility.

`shin-tray-status-item` renders the packaged menu bar mark at 1× and 2×.
It checks the update arrow's tip, shaft and separation from the logo without
opening a window. The EN/RU `shin-tray-update-window-*` AppKit regressions verify the
fixed status-item width across update states, hidden-anchor window fallback,
rendering ownership, focus changes, close/reopen and icon visibility restoration.
They do not prove that macOS will never clip a menu-bar extra.
