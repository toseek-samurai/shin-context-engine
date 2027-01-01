# Shin in the terminal

The installed CLI uses the same local service and data home as Monitor. From an
enrolled project directory:

```sh
shin-ce status --text
shin-ce service-status --text
shin-ce query "Where are requests validated?"
```

Use English for search questions. Keep exact identifiers, paths and error
messages in their original spelling. Changing the display language in Monitor
or `shin-ce stats` leaves retrieval unchanged.

For a slow first query, start with [project readiness](#project-readiness-and-coverage).
For several projects, see [parallel MCP searches](#parallel-mcp-searches).
For a short response, [read numbered fragments](#read-numbered-fragments)
from the same search. For saved task notes, see [sessions and recovery](#sessions-and-optional-recovery-notes).

Native Windows ZIP/MSI previews and source builds provide the same retrieval
CLI/MCP contracts, with `.exe` binaries. The terminal dashboard, automatic client
setup, agent-history collection and update installation have platform limits;
see the [capability matrix](README.md#capabilities-by-platform).

The native preview supports
`shin-ce project-add --root /path/to/project --progress-json` for integrations.
It emits bounded `shin.project-progress.v1`
stage frames on stderr; stdout remains the final JSON receipt. Stages describe
actual work, without an estimated percentage. Without the option, redirected
commands retain their existing output.

## Interactive terminal monitor

On macOS and Linux, open the dark Sand terminal dashboard:

```sh
shin-ce stats
```

The multilingual dashboard has four sections and line charts. See the
[terminal gallery](tui.md) for examples, including compact layouts.

For a portable kit, pass `--home /absolute/path/to/private-data`. An installed
kit uses its recorded home. The monitor reconnects automatically when the
service returns, and labels retained observations as stale while disconnected.
Viewing statistics does not start a service or enroll projects. It requires an interactive
terminal with at least 60 columns and 12 rows; text/JSON commands work in pipes.
An 80×24 terminal shows a compact dashboard; wider windows add the observer
column. The header always shows the kit version and observation age.

Overview combines memory, active queries and search p50 with a selectable line
chart and project table. Choose a metric with the mouse or `g`; `h` cycles Live,
one hour and 24 hours. Retained request counts are per minute/hour, while memory
and search time are interval averages. Missing observations stay gaps. Monitor
and TUI join memory points only when adjacent minute buckets identify the same
service run. Hourly memory buckets appear as individual points.
The UI retrieves saved chart measurements separately when a
large service status response shortens its history.

In the [Projects tab](tui.md#projects), `ready` covers warm and on-demand readers.
A `!` marks a search or documentation warning. Partial source coverage has
its own column. Press Enter to see the cause and the next step.

Project details also explain nonblocking documentation warnings.
The managed service keeps serving verified context when local links are
broken; `documentation_warnings` counts these warnings in readiness and service
project rows. Strict Core audits still report the documentation defect.

Monitor and TUI separate available projects, blocked projects and
coverage and documentation notices. Use project details to review the cause.

| Key | Action |
| --- | --- |
| `1`–`4`, Tab / Shift-Tab | Overview, Projects, Activity, Settings |
| Left/Right or `[` / `]` | Response time / Agents / Journal in Activity; General / Storage / Updates in Settings |
| Up/Down or `j`/`k` | Select a project; scroll other views |
| Enter, Esc | Open project details; return |
| PageUp/PageDown | Scroll a page |
| `g`, `h` | Overview chart metric; Live / 1 hour / 24 hours |
| Mouse | Select tabs, metrics, periods and projects; wheel scrolls text |
| `t`, `f` | Toggle recent/retained timings; filter query traffic |
| `p` | Next usage project in Agents |
| `r` | Refresh observations; explicitly rescan storage in Storage |
| `u` | Open Settings / Updates |
| Updates: `r`, `v` | Check public releases; read the saved update result |
| Updates: `i`, then `y` / `n` | Review installation; explicitly confirm / cancel (`Esc` also cancels) |
| Updates: `a` | Acknowledge a verified saved result using its exact revision |
| `l` | Change the interface language |
| `?`, `q` | Keyboard help; quit |
| Ctrl-L | Redraw the screen |

The FTXUI renderer uses the same service telemetry and normalized usage data
as Monitor. It requires no curses/terminfo package. Colors adapt to the terminal;
`NO_COLOR` keeps a monochrome view. Basic `vt100`/`ansi` terminals use a simple
character plot instead of Braille.

The **Updates** view on a native macOS kit uses the independent
updater and the installed kit's recorded home. Opening the view performs no network
request; `r` checks the public GitHub feed. Release notes are shown as a URL. The
review pins the offered revision; neither Enter nor opening the tab installs it.
Only `i`, then `y` starts installation. Checks run off the render thread and can
be abandoned when quitting. Once installation or acknowledgement starts, `q`,
Ctrl-D and Ctrl-C do not cancel it; the screen stays available until the native
operation settles. Forced process termination still relies on the updater's
durable recovery journal.

The macOS compatibility check adds `minimum_macos` to an update offer.
When only incompatible newer releases are available, `shin-ce update-check`
returns `available=false`, `reason=update-macos-incompatible` and the minimum
version needed for a newer release. There is no install revision in this case.
A downloaded native image that cannot run on this Mac is refused before handoff.

The native macOS kit recognizes a successful saved attempt as
`superseded` only when an independently verified installation is newer than both
its starting and target versions, has a different manifest, has no pending native
recovery, and no updater writer is active. Monitor and TUI allow a fresh offer in
that case while retaining the historical result. Explicit `outcome` takes
precedence over the raw saved `phase`; an installed phase cannot hide a review
action. Unknown operations and current recovery journals still require review.

The same twelve-step plan shows observed completed steps, current stage, elapsed
time, real download/staging bytes and project counts. There is no estimated
overall percentage. Completion comes from the native receipt, independently of
progress. `v` reads retained outcomes; a recoverable result exposes `a` only when
the native status permits acknowledgement. After a successful swap, restart
Monitor and `shin-ce stats` to load the new binaries. The current native macOS kit
includes an update-aware MCP bridge: reconnect an older adapter once to load it;
compatible subsequent macOS updates preserve that MCP connection. A changed MCP
contract still requires reconnecting the integration. This does not qualify
continuous stdio across a Windows MSI replacement.
Homebrew builds show `brew upgrade` instead of invoking the native Updater.
Linux has no automatic installer: replace its terminal archive or rebuild its
source tools, then restart them. The generic Updates message links to Releases;
download and replacement remain manual.

Service observations refresh every two seconds. Storage is inspected when you
open its tab or press `r`, not continuously. Usage is read every 30 seconds or
on refresh, using the same normalized file and parser as Monitor:

```sh
shin-ce stats --usage-file /absolute/path/to/usage/state.json
```

By default, Agents reads the automatically collected `usage/state.json` in the
selected data home. `--usage-file` overrides that path; it must point to a private
collector snapshot, not a configuration file. If no snapshot is available,
Agents shows setup guidance. No client-session scanning or usage
collection is performed by the TUI. Partial, stale, and missing measurements
remain explicit. Project management and cleanup use the existing CLI commands;
outside explicit update actions, the dashboard observes existing state.

## Project readiness and coverage

`status` describes the current project. `service-status` lists all projects in
the selected service, their search and observer states, recent memory usage,
active queries, and request counters for the current run. Omit `--text` for JSON.

| What you see | What to do |
| --- | --- |
| **Ready**, reader on standby | Send the query. Shin loads the reader on demand. |
| **Verified files** | Use the verified excerpts. A temporary snapshot for an edited definition covers just that file. Search again after refresh before concluding a caller is missing. |
| `state=preparing` and `query_available=true` | Submit one useful `shin_query`. Let it wait for readiness. |
| `service-busy` | Let the active calls finish. Retry a useful read once if it is still needed. |
| `source-cache-busy` | Another operation holds the search cache lock. If `shin_status` reports `query_available=true`, send one fresh query. Leave the cache and its lock in place. |
| `refresh-timeout` | Background verification ran out of time. Shin retries. Follow the [recovery guidance](native-client-setup.md#queries-during-preparation-and-refresh). |
| `source-discovery-timeout` | Source discovery or search cache verification reached its deadline. Check `query_available` before submitting a fresh query. |
| `resident-preparation-timeout` | The reader took too long to open. A fresh query can wait for requalification if `query_available=true`. |
| Partial coverage or a documentation warning | Open the project details to see omissions, hidden ranges or broken links. Use the verified evidence that remains available. |

### Project scope and coverage

Query responses include `source_scope`. For managed projects,
`selection=automatic-project-text` describes discovery throughout the selected
folder. The empty `extensions` list means eligible text may have any extension
or none. Project `.gitignore` files set the baseline and a root `.shinignore` can override it. Inspect limits, omissions
and source coverage when a result is empty. `whole_project_coverage=false`
records the bound on evidence. A stylesheet or template can supply exact
source excerpts without establishing browser or compiler behavior.
When the service has a verified managed reader, `shin-ce status --service
--text` also shows counts of excluded entries, oversized files, overlong paths
and binary files. `project_files.max_path_bytes` is 4,096 UTF-8 bytes relative
to the project root. `project_files.overlong_paths` counts each skipped file
or pruned directory once. Shortening that path brings it back into scope on
the next scan if the other selection rules allow it.

Text status distinguishes missing measurements from zero. Monitor shows
**Ready** for both warm and on-demand readers. A standby project is still
observed. Its first query can take longer while the reader loads.

For a managed project, `project_quality=automatic` identifies the kit's checks
and `readiness_scope=automatic-project-files` identifies the selected folder.
Use `retrieval_ready`, or a successful `local_ready=true` where returned, to
determine availability. No project-authored quality suite is needed.

Coverage is separate from readiness. During a refresh, an unchanged
file may still be available while other files await verification.
A partial response cannot establish that missing code does not exist.
Included files can expose any of their original lines. Exclude sensitive
paths with `.shinignore` before indexing.

### Standalone Core quality checks

On an explicitly attached standalone profile route, a search miss can return `local_ready=true`
and `retrieval_ready=true` with `canonical_ready=false`, `project_quality=degraded`
and a bounded `quality_warning`. These responses contain verified current context;
they do not claim that strict quality checks passed. The warning survives resident
reader restarts and clears after a new qualified generation passes its checks.
MCP preserves it in query/status responses and their `readiness` or
`background_readiness`; Monitor and TUI show an amber search warning. Source reads
and inspection still require matching snapshots and live file verification.

Strict Core `validate` and `ready` keep their original failure exit codes. Their
additional `retrieval_ready` field distinguishes a quality-only failure from a
retrieval blocker. Admission is computed before diagnostics are truncated; a
missing diagnostic entry never grants access.

Shin keeps verified partial context available when a previously
qualified canonical route exceeds its approved source-file count or per-file byte limit. The
response has `retrieval_ready=true`, `canonical_ready=false` and
`source_coverage.reason=source-observation-limited`, with source counts from the
background observation. Only unchanged files from the approved snapshot are
returned; new, changed, deleted or unverified files are withheld. This does not
publish an incomplete candidate, enlarge a limit or change a profile. When the
inventory fits again, normal background refresh and quality checks resume.
Snapshot corruption, changed authority and unsupported policy remain refusals.
Monitor and the terminal explain this partial state; the copied diagnostic
includes the bounded inventory counts.

### Automatic refresh and reader preparation

Quiet projects with a private Shin index and healthy native
observation can go up to a minute between scheduled reconciliations. File events
advance the scheduled check. Periodic checks cover missed notifications.

During refresh, `service-status` can show `query_phase=verified-sources` and
`verified_source_selection=true` while `query_ready=false`. An existing
automatic reader may return verified unchanged excerpts and explicit file
reads during an update. These replies carry `state=refreshing`,
`local_ready=false`, `retrieval_ready=true` and
`freshness_contract.mode=refresh-selected-sources`. Exact definition questions
can also return `query_scope=verified-edited-source` and
`freshness_contract.mode=refresh-edited-source`. Use the temporary snapshot
only to read that file. During a larger refactor, include the exact relative
path in a definition question to let Shin check a previously indexed file
independently of unrelated edits. Query again after a snapshot mismatch.
Neither mode establishes full search coverage. Inspect, record reads and session operations still
require ordinary admission. The partial result expires with its snapshot.
Monitor labels this state **Verified files**. A query or source read that loses
its reader to an update before delivery can be admitted once more within its
original waiting budget. Snapshot requirements and all safety checks still
apply. The service never repeats checkpoint writes.

A pending read wakes an idle project's background qualification and gets
priority for the next available worker. The service can refresh two distinct
projects concurrently when CPU, memory and storage conditions allow. Other due projects keep
their round-robin turns. Each project retains a single writer, source checks,
failure backoff and publication authority.

CLI reader admission waits up to five seconds within the 30-second request
budget. `admission_wait_limit_ms` reports the admission limit. If preparation
continues, the CLI returns `project-updating`. The reason
`waiting-for-qualification` means Shin is still checking the index.
`reader-preparing` means the index qualified and the reader is warming.
`reader-capacity` means the qualified project waited for a free reader slot.
The diagnostic includes the time spent waiting in `admission_wait_ms.capacity`.

In `service-status`, `refresh_workers` counts active refreshes and
`peak_refresh_workers` records the peak since startup. `max_refresh_workers`
is the upper bound. `refresh_pair_budget_bytes` is the combined memory budget
at the last admission check, or null before a measurement. A nonempty
`refresh_pair_refusal` explains why pending work is running serially.
A reader scheduling hint remains valid for at most 30 seconds after the initial
request, allowing qualification to finish after an unrelated refresh releases the
publisher. It neither extends the caller's wait nor overrides failure backoff.

While a refresh is active,
`waiting-for-qualification` can include `active_refresh_stage` and
`refresh_elapsed_ms`. The latter measures the whole background operation,
including time before the request arrived. Under CPU or storage pressure,
`work.parallelism_limit` reports a reduction in parallel work for that refresh.
When the service considers warming a replacement reader, `work.preload_decision`
reports the latest trigger or deferral. `work.preload_cpu_pct` is the CPU
sample at that decision when available. The initial `work.cpu_busy_pct`
can differ if machine load changed during the refresh.
After pressure subsides, `pressure-cleared` means warming started during
cache transfer. `qualification-retry` means it started during the subsequent
checks. Both starts still require a verified publication before serving a query.

On macOS, `work.candidate_saved_reads` counts the source files that avoided
a second read during fact extraction. The confirming inventory already read
their bytes. If `work.candidate_drain_retried` is true, staging asked the
same monitor for fresh delivery after a delay. A zero saved count means
extraction read all source files again. Use `work.validation_verified_source_files` and
`work.validation_full_passes` to check the independent closing verification.

If `validation-freshness` is slow, check `work.validation_freshness_ms`
in the refresh journal. `comparison` includes acquiring the expected
index and comparing the staged files. `bytes` measures the final source
hash pass. `before` and `after` measure the checks around that pass.
`checkpoint` and `release` measure the initial callback and the time to
release retained generation data. The journal can omit timings when a
step did not finish or the entry reached its size limit.

For a long `admission` with `idle_checkpoint_miss`, check
`work.metadata_open_ms` and `work.metadata_close_ms` for filesystem
event waits and `work.metadata_verify_ms` for checkpoint verification.
Only completed intervals can appear. A file change can invalidate the
checkpoint during the first wait.

When a background check is slow, compare `metadata_selection_ms`,
`metadata_stamps_ms`, `metadata_links_ms` and `metadata_outputs_ms` inside
`metadata_verify_ms`. The worker's CPU time is the sum of `metadata_user_ms`
and `metadata_system_ms` when both are available. `metadata_files` counts
selected source files. `metadata_classification_reads` and
`metadata_classification_bytes` count bodies read to distinguish text from
binary files, excluding rule files and index artifacts. A warm scan can
verify every selected path with zero classification reads.

For an incremental cache update, subtract `source_cache_retained_bytes`
from `source_cache_update_bytes` to get the logical SQLite bytes written.
Actual disk allocation depends on the filesystem. A shortened journal
entry may omit counters. Missing values give no measurement.

On macOS, `work.metadata_open_detail` and `work.metadata_close_detail`
can identify time spent waiting for another flush, FSEvents or callbacks.
For a change notification, a `pending` or `timed-out` wait abandons the
cached check and starts a full verification automatically. A timeout
can include the stage in `waiting_on`. This is separate from a
`refresh-timeout` for the whole refresh.

## Monitor and CLI

The table maps Monitor to CLI/TUI actions. On Windows, project onboarding and
storage management are available in the desktop Monitor and CLI. See
[Windows scope](windows-desktop.md#monitor-setup-and-updates).

Desktop Monitor has **Overview** and **Projects** tabs. The footer opens
**Journal**, **Settings** and **About Shin**.
The macOS Monitor panel fits short pages. Windows uses a resizable desktop window
and a quick status panel in the notification area. Open a journal row for its
details, or open **Project settings** for a project's technical report. In the TUI,
the journal is under **Activity → Journal**.

| In Monitor | In the CLI or TUI |
| --- | --- |
| Projects · Readiness and partial coverage | `shin-ce status --text` |
| Projects · [Code graph](images/README.md#code-graph) | Use [`shin-ce inspect`](#inspect-evidence) for file relationships. The interactive map and tour run in desktop Monitor. |
| Overview · Service health, recent RAM and request counts | `shin-ce service-status --text` |
| Journal / Response time details: detailed request telemetry and retained history summaries | TUI Activity / Response time with recent/history and traffic filters; `shin-ce service-status` JSON |
| Journal / Shin requests: recorded calls and session details | TUI Activity / Journal; `shin-ce service-status` JSON |
| Projects: add a folder and connect coding agents | `shin-ce project-add --root /absolute/path/to/project`; [review agent access](native-client-setup.md#connect-from-the-cli) |
| Storage inventory and cleanup plan | TUI Storage or `shin-ce storage-status` JSON; cleanup remains a separate command requiring the reported revision |
| Journal / Agent tokens: model usage | TUI Activity / Agents reads automatic enrolled-project collection; `--usage-file` remains an explicit override |

The TUI shares Monitor's project-state and request-timing calculations. It uses
native service status for observations and the existing read-only storage
inventory command. JSON remains available for automation.

Monitor and `shin-ce stats` are multilingual. Open **Settings → Language**
in Monitor and select **System** to follow the operating system. In the terminal,
press `l` to switch languages for the current session. Automatic selection
checks `LC_ALL`, then `LC_MESSAGES`, then `LANG`. Use a UTF-8 terminal locale.
Run `shin-ce --help` for the accepted `--language` values.
Language selection affects display text only. Command names, JSON fields,
error codes and stored data keep their existing format.

## Inspect evidence

Queries return structured evidence and a snapshot identifier. Use that returned
identifier with project-relative paths for the following reads:

```sh
shin-ce inspect src/example.cpp --snapshot SNAPSHOT_ID
shin-ce read src/example.cpp --snapshot SNAPSHOT_ID
```

Pass `--root /absolute/path/to/project` when working from another directory. A
portable extraction also needs the same explicit `--home` used at initialization.
See [installation](local-kit.md) and [MCP setup](native-client-setup.md).

### Read numbered fragments

In MCP, if `context_result.omitted_sources` lists SOURCE 6 and SOURCE 4,
pass `"source_numbers": [6, 4]` to `shin_read` to request both in that order.
Use up to four distinct one-based numbers from the latest unambiguous
`shin_query` on the same connection. Keep the project and `session_id`,
set `parent_request_id` to the query's `request_trace.request_id`, and omit
`path` and `range`. Any explicit snapshot must match the query.

If the client still shows only path-based reads after an upgrade,
[reconnect Shin](native-client-setup.md#after-an-upgrade) to reload the tool schema.

### Read a range by path

For an older or concurrent query, pass its exact `path`, `snapshot` and
`range` to `shin_read`. On a multi-project connection, keep
`project` and pass the query's `mcp_snapshot` as `snapshot`. On a single-root
connection, use `snapshot_id`. Copy the locator's `byte_start` and `byte_end`
into `range` for exact bytes. The start is
zero-based and the end is exclusive. Alternatively, use inclusive, one-based
`start_line` and `end_line` for complete physical lines. A larger range can be
split into smaller reads. `read_complete` describes the delivered source span,
including the effect of the response budget.

### Verify a search result

`context_result.evidence=found` reports that text or document records arrived.
Check `source_basis` before using the result. For `search-candidates`, verify
the statement in a shown `TEXT` block. For `static-reference-examples`, check
the relation kind and the actual site. A reference cannot prove execution.
If a relevant statement is missing, use a narrow read at the query snapshot.
Respect hidden ranges. If the evidence stays inconclusive, report that gap.

`omitted_sources` lists the one-based `SOURCE` numbers omitted from the view.
`upstream_omissions` counts earlier collection omissions. The `END` receipt
records which blocks were actually shown. A missing block cannot prove that
code is absent.

### List JSX usages

Run `shin-ce query "Where is ItemGrid used?"` from an enrolled
folder. Substitute a component in your project. In `context_result.jsx_usage`,
`sites_found` counts distinct usage lines and `sites_shown` counts examples
in the answer. Use `declaration_source` to find the declaration file in
`SOURCE`. Use its declared name even if callers import it under an alias.

For example, suppose `ItemGrid` is declared in `src/grid.tsx`. Replace
`SNAPSHOT_ID` with the query's `snapshot_id`.

```sh
shin-ce inspect src/grid.tsx --snapshot SNAPSHOT_ID --symbol ItemGrid
```

Each entry in `source_inventory.relations` gives a `source_path` and
`source_line`. A file with 19 uses on separate lines can produce one
example in the query and two pages of locations, with 16 on the first page
and three on the second. The byte limit can shorten a page.

If `source_inventory.relation_page.next_cursor` is a string, substitute it
for `NEXT_CURSOR` and repeat with the same snapshot, path and symbol.

```sh
shin-ce inspect src/grid.tsx --snapshot SNAPSHOT_ID --symbol ItemGrid --cursor NEXT_CURSOR
```

Stop when `next_cursor` is null. If the snapshot changes, query again and
start from the first page.

### Inspect exports, a symbol or a change

The `surface`, `context` and `impact` views require dev.171 or later.
The `contracts` view is available on all platforms from dev.178.
For an interactive map on macOS or Windows, open the
[code graph in Monitor](README.md#code-graph). The map is a desktop feature.
Check which views the connected `shin_inspect` advertises. Start with a query and
reuse its project and snapshot. The CLI accepts the native snapshot ID.
Multi-project MCP uses the corresponding `mcp_snapshot`.

```sh
shin-ce inspect src/index.ts --snapshot SNAPSHOT_ID --view surface
shin-ce inspect src/client.ts --snapshot SNAPSHOT_ID --view contracts
shin-ce inspect src/orders.ts --snapshot SNAPSHOT_ID --view context --symbol saveEntry
shin-ce inspect src/orders.ts --snapshot SNAPSHOT_ID --view impact \
  --changes '[{"start_line":42,"end_line":47},{"deleted":true}]'
```

| View | What to look for |
| --- | --- |
| `surface` | Public names at a JS/TS entry file. Follow `via` to the declaration. Look for a separate `type_line` when a name denotes both a type and a value. Only relative re-exports inside the scanned snapshot can be followed. Check `gaps` for unresolved packages, cycles or unsupported syntax. |
| `contracts` | When advertised, inspect literal HTTP routes, Spring Kafka/JMS destinations, SQL objects or Retool resource IDs. Check the role, line and any hint. A matching name alone cannot establish runtime connectivity. |
| `context` | The exact definition first, then available outgoing links, direct references and test or example sites. For multiple candidates, repeat with the declaration name's `--line N`. Use `shin_read` on the reported file and inclusive lines if `text_status` indicates a prefix or missing text. |
| `impact` | Supply 1–16 current inclusive ranges for one file. Inspect changed declarations, direct sites and possible indirect callers separately. A deleted-only hunk has no current lines. Mark it with `{"deleted":true}` and review the previous revision separately. Shin does not run Git or recover deleted code. |

To match a route or resource across two projects, use the
[MCP contract comparison](native-client-setup.md#compare-contracts-across-projects).

Read `source_inventory.analysis` in MCP and `shin-ce`, or `analysis` in
Core CLI output. Use `next_cursor` as `--cursor` with **all** original
arguments to continue. Review `gaps` on every page. The 8 KiB inventory
limit still applies. `observed` counts output items across pages, while
`direct_sites` includes the subset counted by `test_or_example_sites`.
Static sites do not prove test execution. Zero indexed sites cannot rule out
dynamic calls, method dispatch or references in unobserved code.

For a saved standalone Core `impact` capture, the optional
[offline review tool](performance-and-review.md#review-saved-changes-locally)
can group callers and callees around a file with `--focus`. It reads the
historical capture and has no access to the running service.

For a JS/TS method, qualify the declaration with its class name. Use
the declaring file to disambiguate classes in different packages.

```sh
shin-ce query "Who calls Queue.flush in src/queue.ts?"
shin-ce inspect src/queue.ts --snapshot SNAPSHOT_ID --view context --symbol Queue.flush
```

Use the declaration spelling even when a caller imports an alias.
A method call and a constructor site are different relationships.
Check the `target_class` and declaration line before counting callers.
For an inherited method, inspect its declaring class. For example, when
`Worker extends Queue` and only `Queue` declares `flush`, inspect
`Queue.flush`. The optional `call_resolution` distinguishes inherited
and `super` calls, factory results and named replacements. Calls bound
to replacements appear under the function that was assigned.

### Trace calls and callbacks

Use a declaration path to distinguish functions that share a name.
Ask about one direction at a time.

```sh
shin-ce query "Who calls saveEntry in src/orders.ts?"
shin-ce query "What does saveEntry call?"
shin-ce query "Where is saveEntry passed as a callback?"
```

The first question asks for callers of the definition in `src/orders.ts`.
The second looks for direct calls from a named owner. Check the returned
function body for the outgoing calls. The third finds references passed
as values. Mixed or negated questions can return text without a usage count.
`context_result.call_usage` and `context_result.function_value_usage` count
different sites. With the latest snapshot, inspect the declaration file and
symbol. In `relation_page.impact`, `same_file_sites` overlaps the other totals.
`chains.examples` lists named consumers outward from that declaration.
Check the recorded lines before changing code. The separate
`indirect_examples` field suggests files for review. JSX counts exclude `.test` and `.spec` TSX/JSX files. Omit
`--symbol` to page through the file's other links, including tests and imports.
See [the MCP equivalent](native-client-setup.md#find-jsx-usages).

### Follow a path between two functions

Use two exact endpoint names in a single question. Add an exact
project-relative path and optionally a declaration start line to either
endpoint. Qualified spellings such as `stock::reserve` must match the
observed declaration.

```sh
shin-ce query "How does checkout reach reserveStock?"
shin-ce query "Trace checkout to reserveStock"
shin-ce query "Trace checkout in src/order.cpp:42 to stock::reserve in src/stock.cpp"
```

In MCP, use the same question with `shin_query`. Look at
`context_result.call_path` when present. An `observed` path describes one
shortest chain of indexed direct calls. Each step's `source` is the SOURCE
number of the call site. `target_source` identifies the final declaration.
Check `all_fragments_shown` before relying on the text. Use a snapshot-bound
read for any missing lines. Static evidence cannot establish runtime execution.

| Status | What to do |
|---|---|
| `ambiguous` | Check `from_candidates` and `to_candidates`. Add the intended path and declaration line. |
| `limited` | Qualify an endpoint by path and line, or split the request at an intermediate function. |
| `evidence-unavailable` | Review the lexical results. A complete set of short, visible lines could not be returned. |
| `not-observed` | Check the source directly. The observed graph could not establish a path in that direction. |

If `context_result.call_ambiguity` accompanies a caller question, each group
counts only the observed sites of its declaration. Use the group's path and
line in an inspection. The counts describe the published graph.

Queries restricted to selected spans during refresh cannot trace the older graph.
Callback arguments, dynamic dispatch and JSX tags do not establish direct calls.

## Usage and service history

Shin's usage collector observes supported local client usage records. It is not
required for indexing or retrieval. On macOS and Linux, adding a project enables
automatic collection for that project. Windows collects supported client
history through the registered user service with the same availability and
measurement boundaries.
Counters depend on readable client history; missing history is
reported as incomplete. See [the local kit guide](local-kit.md)
for configuration details.

Numerical service history resumes automatically after temporary SQLite contention,
capacity or supported write-I/O errors, with a bounded retry interval. Committed
rows and aggregates stay in the same database. Corruption, unsupported schemas and
changed file ownership or identity remain hard refusals. History is best effort:
a failed batch is never blindly replayed. In service-status JSON,
`dropped_current_run` counts discarded observations; `unconfirmed_current_run`
counts observations whose COMMIT was not acknowledged. Monitor marks either as a
history gap. `retry_pending`, `recovery_attempts` and `recoveries` describe recovery
for the current service run; missing observations are not reconstructed.

Idle history checks can reuse an
unchanged summary. The two-second checks still observe new commits, expiring
events and changes in registered client activity. Adapter processes only write
their own journal entries. The service produces the cross-client report.

### Interpreting service activity

Timing shows separate current-service-run counters for query, inspect, read and
project status calls. Project details expose the same breakdown (Monitor tooltip,
TUI details and service-status JSON). These counters include completed or refused
observed calls; they reset with the service, and a project's counters reset when it
is detached. They are separate from retained request history and query timings.
Successful status checks do not change the historical retrieval count.

Shin counts a nonwaiting status probe during preparation as
`readiness_pending`, with outcome `readiness-pending`, separately from
`rpc_admission_rejections` and response errors. The durable history exposes the
same pending count; a useful query exhausting its bounded wait remains a real
admission refusal. Earlier retained rows are not retrospectively reclassified.

Diagnostic calls are explicitly tagged. Other calls remain unclassified: they
may include agent traffic, CLI checks or installation probes. `reported_sessions`
counts distinct valid opaque IDs actually supplied by callers (bounded to 256 for
the run and 64 per project, with `+` displayed on overflow). Calls without such an
ID are shown separately. Session counts do not identify models or measure all chats.
Catalog/help calls handled inside the MCP adapter and service monitoring polls are
excluded from these **service-run** counters; client token counters are a different
measurement. No historical status or missing session information is fabricated.

**MCP calls · history** is available in Monitor's request-timing view,
the terminal Activity / Response time view and `service-status` JSON
(`telemetry.mcp_activity`). The desktop redesign places timing under
**History → Response time**. This
separate journal includes status, catalog/help, unknown tools, argument errors and
connection failures, even while the service is unavailable. Initial and terminal
observations count as one invocation. A service request ID links the layers;
their counts must not be added together. Protocol initialization, tool-list discovery
and malformed frames are outside this tool-call count.
Current MCP adapters contribute. Reconnect an older adapter once if needed;
compatible macOS update handoff retains subsequent connections. Earlier calls
and traffic from unsupported adapters are not reconstructed.

The local numerical journal survives adapter/service restarts. It retains up to
seven days and 10,000 calls in a database capped at 32 MiB, under the recorded data
home's `mcp-history` directory. The start of coverage is shown explicitly; earlier
traffic is not reconstructed. Writes run in the background, with bounded queues.
Gaps and unfinished calls remain visible. Successful stdout writes do not establish
client receipt or task success. Queries, source bodies, raw chat IDs and absolute
project paths are not retained. See the [activity contract](machine/mcp-activity-v1.json).

MCP project status returns promptly when a reader needs background preparation.
`state=preparing` is pending, not a project failure. For an on-demand project,
`project_state=qualified` with `reader_state=warming` means its context already
passed background checks and its in-memory reader is starting.
In the current source, `reader_state=standby` means a query can start the
reader on demand. A nonwaiting status leaves recent readers in place when
the five slots are occupied. The project remains enrolled and observed. `project_state=refreshing` with
`reader_state=waiting-for-qualification` means current context still needs
background qualification. Neither state calls for re-enrollment or profile edits.

If `verified_source_selection=true`, the service can already search
unchanged files and some edited definitions. Check [what a partial answer covers](native-client-setup.md#queries-during-preparation-and-refresh)
before drawing conclusions about missing code.

When `query_available=true`, submit the useful `shin_query` once, even if
`local_ready=false`: it waits up to 20 seconds for preparation inside the existing
service and transport deadlines. Cancellation ends that wait. A client-supplied MCP progress
token permits elapsed-time notifications; the client decides how to display them.
The status response itself does not spend that wait. An expired wait
reports `waiting-for-qualification` while the index is being
checked, `reader-capacity` while waiting for a reader slot, or `reader-preparing`
during reader startup. In all three cases
`execution_started=false`. A separate `refresh-timeout` means the background
worker exceeded its own deadline. A timeout during source discovery or reader
startup keeps its original reason code. Follow the recovery guidance and continue
useful work with direct sources.
No polling or manual index rebuild is needed. CLI project status keeps its
existing waiting behavior. Use `shin_status` for background watch progress.
Ordinary query, inspect and read responses from a fully qualified resident
reader omit the optional `watch` report. These tools accept `diagnostic: true`
for explicit probes. The resident reader includes available watch details
and `verification_phases_ms` for these probes.
`notifications` measures the final filesystem event fence, `source_bytes`
measures selected file verification, and `projection` measures response
assembly. These intervals are part of `phase_ms.final_verification`.
When the platform provides a thread CPU clock, `verification_thread_cpu_ms`
reports CPU time for the same stages on the reader thread. Compare it
with elapsed time to spot stalls. The difference can include time off CPU,
I/O waits and work on other threads. It does not identify a particular
cause. Neither per-stage breakdown is stored in the journal.
`notification_wait_ms` measures the two required delivery checks separately.
Each of `admission` and `final` includes a `total`. On macOS, `serialization`
measures waiting for the stream lock, `native` measures the synchronous
FSEvents call and `callbacks` measures draining the dispatch queue after
that call. If an automatic project needs an independent worktree check,
`notification_fallback` reports the reason for each affected phase.

- `already-pending` means a previous drain is in flight. The reader starts
  independent verification immediately and must finish it.
- `wait-expired` means this check's own drain exceeded the 10 ms wait
  budget. The reader finishes independent verification even if the
  notification arrives while it is checking files.

In `notification_wait_ms`, `bounded_wait` measures the initial attempt
including scheduling and root checks. `inventory` measures the completed
walk for either fallback reason. On macOS a new request thread can reuse
the reader's text and binary classifications for unchanged files. It still
checks the live project tree and exclusion rules. Internal drain times
are zero on fallback because the drain can finish later. The wait budget
does not cap verification time. Each phase total includes its own checks.
The journal retains only the aggregate request timings.

Two project failures have different recovery steps.

- `refresh-worker-disconnected` means the project indexer stopped before
  returning a verified result. Shin starts a fresh worker automatically.
  If it repeats, copy the project report in Monitor. Reconnecting MCP or
  enrolling the project again will not help.
- `snapshot-memory-budget-exceeded` means the generated index exceeds
  Shin's byte limit. Freeing system RAM cannot change that limit. Open
  **Updates** from the project in Monitor or press `u` in `shin-ce stats`.
  If the latest kit still reports the limit, copy the report. Keep the
  project files and exclusions unchanged.

## Requests during contention

The service accepts eight connections, up to two executing requests and
four waiting requests. Waiting leaves execution slots available. A busy
reader or execution slot has a 500 ms queue limit. Preparing a reader has a
separate deadline of five seconds for native requests and up to 20 seconds
for MCP queries. These limits apply to the service. The adapter also has a queue
per connection.

Two full queries or snapshot reads on the same automatic project can
share one ready reader when they arrive in the same service turn.
`service-status.shared_read_pairs` counts such dispatches since startup.
They occupy both execution slots. The service keeps replies in order and
checks each request independently. A later arrival still joins the queue.

To diagnose latency, inspect `telemetry.request_metrics.recent` in
`service-status`. Optional `wait_events_ms` entries report elapsed milliseconds.

| Field | What it measures |
| --- | --- |
| `qualification`, `publication`, `reader` | Time admitted to the queue while the project qualifies, publishes or warms its reader |
| `project`, `capacity` | Time queued behind a busy project or waiting for a reader slot or execution capacity |
| `index_lock`, `observation`, `source_index` | Time acquiring the publication lock, observation lock and shared source cursor |
| `reply_order` | Time the second request waited for its turn to verify and deliver its result |
| `notifications`, `source_check` | Time spent confirming filesystem events and checking selected file bytes |
| `inventory` | Portion of `notifications` spent rechecking project membership on macOS when event delivery alone was insufficient |

Only queue intervals are mutually exclusive. Reader measurements are part
of execution and can include active work. Do not add them to the total
request duration. An absent field means no measurable interval was reported.

**Since dev.180.** On a successful diagnostic query, look for
`work_performed.admission_wait_ms`. A request that times out in the service
queue can return the same breakdown in `error.diagnostic.admission_wait_ms`.
It includes only the five queue intervals above. For example, a request
marked `cold` may have waited mostly for publication. Use `reader` for the
observed wait for a reader and `phase_ms.final_verification` for the final
checks during execution. A nonwaiting probe has no such queue breakdown.

For measured queries the current source also records optional
`thread_cpu_ms.source` and `thread_cpu_ms.documents`. Compare each with
its own elapsed time in `phase_ms`. The CPU clock covers only the calling
thread. A large gap can include disk access, locks, scheduler delays or
work delegated to other threads. It cannot identify the cause on its own.
For a cold reader, inspect `resident_projects[].preparation.reader_preparation`.
The current source reports the initial source check in `source_audit_ms`
and whether it ran alongside artifact verification in `parallel_audit`.
Compare the sum of `qualification-snapshot`, `qualification-generation`
and `reader-bindings`. A full reader can build its graph earlier during
admission. The source check is already included. For restored indexes,
[`cache_restore_ms`](architecture.md#reader-preparation) breaks down the cache work.
When `cache_overlap_ms` is present, the worker prepared a private image
during qualification. Its elapsed time overlaps the reported phases.
Check `source_cache_preloaded` on the parent preparation object to see
whether the reader used it.
In the dev.182 candidate, `snapshot_cloned_bytes` counts logical artifact
bytes in private macOS mappings. The separate `source_cache_cloned` flag
refers to the SQLite search cache.

During refresh, a request waiting for the new snapshot keeps its place.
When several requests are already queued at the first confirmed change,
the reader can serve verified unchanged sources before starting the more
expensive audit of an edited file. A long check can also yield once to
requests that arrive while it runs. On macOS this can happen as early
as the initial inventory check if filesystem notifications are delayed.
Both checks share the same opportunity to yield. The reader discards
the unfinished selection and checks it again from scratch. Arrival
order is preserved within each group. Further arrivals cannot jump ahead
of a deferred edit. The service counts all intervals
waiting for a busy reader or execution slot against the same 500 ms. Waiting
for publication or a new snapshot uses the original preparation deadline.
Internal retries never renew either budget.

### Parallel MCP searches

An agent can send four `shin_query` requests on
one connection, each with its own `project`. The service can admit all
four independent requests and execute two at a time. A project waiting
for a reader leaves the workers available to ready projects. If projects
repeat or the batch mixes other operations, the adapter keeps a local
FIFO for up to two waiters. The combined limit is four source calls. Keep each
result's `mcp_snapshot` with its project for follow-up reads. The connection
accepts eight outstanding requests in total. Status, project discovery and
help can use the other slots immediately.

A query can wait up to 15 seconds in the adapter queue. That wait counts
toward its 20-second readiness budget and leaves at least five seconds for
the service. For example, after eight seconds in the queue, the service has
up to 12 seconds to prepare the reader. Search and response time are separate.
An immediate `shin_read` can use the rest of the original 15-second queue
window while other projects open. A matching read on an independent
project can go directly to service admission. Send the query's `request_trace.request_id`
as `parent_request_id` on the same connection with the same project and session.
Use the exact returned snapshot and a SOURCE path, or use the numbered
fragment form with its required session. Waiting preserves arrival order.
No read starts a new 15-second window.

Other source calls, including reads without a matching recent query, keep
their ordinary 500 ms adapter wait. The service still checks the snapshot,
access and freshness for every read. Its own execution wait stays at 500 ms.
If the adapter explicitly says the read did not start,
let the outstanding requests finish and retry the read once with the
same project, snapshot, path and range. If the snapshot changed, run
the query again before reading from a new generation.

Cancellation, expiry and disconnection release a waiting request's slot.
The journal distinguishes a full adapter, a full queue and an expired wait.
A `service-busy` response can include `shin.local-service-admission.v1`
metadata identifying contention on one project, a global execution limit
or a full waiting queue. Let current calls finish before trying a useful
read again. There is no need to poll or repair the index.

With `diagnostic=true`, check `adapter_phase_ms.queue` for local waiting
and `work_performed.admission_wait_ms` for any service waits. Zero adapter
wait means the request went directly to dispatch. Time in the service
and the cost of sending the reply are separate.

A peer's cancellation leaves other waiting requests intact. Shin checks
lifecycle, authority and freshness again before dispatch. A query or path
read interrupted by reader replacement may be admitted once more within
its original deadline. The service never replays a checkpoint write.

## Sessions and optional recovery notes

Open **Journal** in Monitor for all projects, or **Project log** inside a project
to filter its recorded calls. Rows show local time, outcome and recorded duration,
with project and caller information where available. Select a row for its
session ID, reported model and available session details. **What is recorded?**
opens the coverage notes. See the [native screenshots](images/README.md).

The desktop journal shows up to **eight sessions × six recent events = 48 events**,
including host markers and MCP calls. Its count and ceiling appear above the
list. Wrapped rows scroll within the content area and preserve the fixed footer.
The view replaces its bounded snapshot on refresh instead of appending events
indefinitely. These display bounds do not prune stored calls or sample analysis
totals; storage retention and collection gaps still apply. TUI text keeps the
same observation and attribution boundaries.

The service reserves the latest session alongside its live chart and request
samples while shortening oversized status replies. Essential state can still
require omitting session rows; the UI then reports that omission rather than an
empty history. The response ceiling remains 60 KiB, independently of the
48-event desktop display limit.

In `shin-ce stats`, press `3`, then Left/Right or `[` / `]` to select Journal
under **Activity**. The latest eight correlated sessions show context calls, errors,
caller task labels, recovery requests and recent invocation outcomes. Calls can
supply `task_key` and `intent` (`explore`, `follow-up`, `context-recovery`); labels
are optional and do not impose quotas or create inferred tasks.

From dev.143, a linked read can show **File from search results**
or **File outside search results** when the search and read share a project,
session and snapshot. The local journal compares opaque file IDs. Shell and IDE
reads fall outside journal coverage.

The registered Codex collector also projects explicit host compaction and turn
markers. This metadata is bounded and contains no prompt, summary or source text.
A model in client history is shown separately from a model reported in a call;
it never fills an unknown call model. Missing markers, unsupported clients and
partial history are not evidence that compaction did not happen. Timing describes
retained successful query starts, not actual recovery or context consumption.

The same view now summarizes the latest three observed **episodes** per session:
a client turn start or explicit compaction opens an interval, and the next
explicit boundary closes it. This is timestamp association, not topic detection.
The open interval stops at the last registered Codex collection; calls after it,
before a known start, on a tied boundary, or across conflicting turn identities
remain unassigned. Stale, clipped or incomplete intervals are labelled. Analysis
uses the recorded data home's registered history, independently of an optional
imported token-usage file.

**Read statistics cover MCP `shin_read` only**, excluding explicit diagnostic
probes, failures and writes that did not complete. Query fragments and ordinary
shell, CLI or IDE reads are outside this count. Opaque installation/project-bound
file and version labels distinguish the same version read again from an additional
version; unrelated index-generation changes do not change a file's version.
Within an episode, previously seen versions are separate from repetitions inside
that interval. Existing rows without labels stay unknown. All retained calls are
analysed in the background; the displayed episode limit does not sample their
counts. Repeated reads may be useful and do not measure wasted work or forgetting.

### Save and resume a task

For a useful stopping point, `shin_checkpoint` accepts the selected project,
actual `session_id`, a stable `task_key`, current `task`, concise `progress`, and
one to four focused `queries`. Optional `paths` and `next_steps` preserve a small
explicit handoff. `shin_resume` takes the same binding and current objective.
Notes live outside the project in the recorded data home's private `sessions`
directory. Replacing a saved note requires its returned `expected_revision`.

Session operations use an independent worker after project qualification.
There is no need to warm the search reader first. Authority, freshness,
source, snapshot and capacity checks still apply. A refusal with
`execution_started=false` means this attempt did not start. If delivery is
uncertain, inspect the saved note with `shin_resume` before replacing it
with its exact revision.

Search can run alongside a save or
resume for the same project. If the session reports `project-updating`,
an active search can still return independently verified sources.
At most one of the two execution slots can run session work across all
projects. Session requests for one project stay in order. A second session request can receive `service-busy`
after the 500 ms execution wait.

The worker verifies the qualified generation without rebuilding it on every
handoff. `work_performed.full_generations` counts full generations during both
preparation and evaluation, including work to qualify a missing receipt.
`session_preparation` reports the stages and whether the structural checks were
reused (`live_checks_reused`). `session_evaluation_ms` measures the subsequent
note operation.

Resume reuses Core's age, objective and worktree checks. Review its flags and
current evidence before continuing; a note is a caller assertion. Core readiness
and review are independent: the wrapper also reports `ready_without_review`,
which requires readiness and no pending review. These explicit
operations audit the worktree, so reserve them for useful handoffs. Ordinary
context queries keep their existing fast path. Missing or refused checkpoints
are optional: continue with a useful current-code query and preserve saved state.
See the [recovery contract](machine/local-session-recovery-v1.json).

### Session and model attribution

For unfamiliar code in enrolled projects, agents use Shin first; known files and
symbols can be read directly. If retrieval fails or is insufficient, continue
with ordinary sources. There are no call quotas or per-edit rituals.

MCP project tools accept the actual host `session_id` and, when explicitly known,
`model_id` for that call. A model ID requires a session ID. The adapter hashes the
session before local RPC; raw chat IDs are not stored in telemetry. It never derives
a chat or model from shared process state. Clients must omit unavailable metadata
and refresh model identity after a model switch. The CLI offers `--session-id`,
`--model-id`, and `--parent-request-id` (read/inspect only). Use only flags/schema
fields advertised by the installed version.

Model labels are **caller-reported, not verified**. Current-service activity shows
up to 16 labels and separate unknown/overflow call counts. Historical request rows
retain the model with the opaque session; `history.model_cohorts` summarizes up to
16 labels, with a truncation flag. Empty model IDs mean unknown, including legacy
rows. This additive history column preserves earlier rows and allows older readers
to ignore it. Status calls remain current-run only. Token-usage records are separate;
no join by timestamp, project or default model is used to claim attribution.

If sessions are present but every call has an unknown model, check the actual
tool arguments: a client can supply `session_id` while omitting `model_id`.
This is missing per-call metadata, not a failure to retain the supplied label.
The native usage collector can separately read model names from client history;
those names do not identify the model behind a particular MCP call. Supplying a
default model in shared client configuration would also mislabel model switches.

## Release update checks (macOS)

Use these commands with the native macOS kit. For other packages, follow
[Homebrew upgrades](homebrew.md#upgrade) or the
[Windows MSI procedure](windows-desktop.md#monitor-setup-and-updates).

`shin-ce update-check [--prefix DIR]` reads the public releases feed and returns
an eligible newer kit with an opaque `revision`. It performs no installation.
`shin-ce update-install --revision HASH [--prefix DIR]` revalidates that offer,
verifies the download and calls the new kit's native updater. A changed offer
requires a fresh review. `shin-ce update-status [--prefix DIR]` reads the saved
outcome without networking. `update-download --revision HASH` verifies and stages
a kit without applying it. These commands use the recorded data home, preserve
client configuration and never change project authority. See the
[local kit guide](local-kit.md) for Monitor checks and recovery boundaries.

The current native kit provides `update-resume --revision REVIEW_HASH`. Read
`update-status` first: `can_retry` permits another attempt after a verified
no-change refusal, and `can_resume` permits recovery of the recorded native
transaction. The revision is bound to both saved state and installation identity.
A verified retained candidate works offline; if it is missing, recovery fetches
only its exact recorded release and verifies the target against the native journal.
A successful update may report `projects_pending`; each project's existing
retrieval checks remain enforced while the service prepares it.

`update-acknowledge --revision REVIEW_HASH` explicitly acknowledges a saved result
only after the installed payload is verified and its native recovery journal is
complete. In Monitor, open **About Shin → Last update**. Stale review
hashes or a pending recovery remain refusals; acknowledgement never repairs an
index or replays an installation.

## Windows MSI project preparation

Windows provides `shin-ce prepare-projects [--home DIR] [--check]`.
After a successful MSI installation, it prepares enrolled folders with the
new kit and their existing access grants, then checks service readiness. It
runs as the normal desktop user and records failures per project in the private
`windows-setup` journal. `--check` is read-only and refuses missing, interrupted
or outdated completion. Detached projects stay detached. See the [Windows guide](windows-desktop.md#monitor-setup-and-updates)
for the MSI completion action and unattended installation boundaries.

## Agent access and live catalogs

`shin-ce client-targets --root /path/to/project` adds an `access_state` for each
detected settings destination: `configured`, `not-configured`,
`reconnect-required` or `review-required`. It reads settings without changing them.
`client-connect` retains its reviewed revision and private backup contract; its
result includes `access_configured`, `live_catalog` and `restart_required`.

Automatic writers retain explicit roots and add a self-reference to that agent's
settings. A matching MCP adapter re-reads those settings for catalog and project
calls, so subsequent connections do not require restarting the agent. No call
enumerates all registered projects or inherits another client's grants. Existing
project selectors survive unrelated additions; revoked/re-granted roots receive
new selectors. Access is rechecked before returning source results.

Older static connections need one host MCP reload/reconnect to adopt this mode.
The manual `mcp-config` export stays static. A saved configuration is not evidence
that a particular running agent has loaded it or used the project.
