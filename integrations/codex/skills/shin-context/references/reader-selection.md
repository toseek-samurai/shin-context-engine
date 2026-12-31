# Choosing the right reader

For enrolled projects, use Shin first for unfamiliar code, context recovery or
contract discovery, before broad filesystem or other semantic searches. Known paths/symbols use direct reads, rg/jq, IDE tools and tests.
Do not duplicate successful searches. Give narrow delegates paths and evidence;
request fresh discovery only when needed. No per-read calls or usage quotas.

When `shin_inspect` advertises `view`, keep the same project, snapshot and
path. Use `surface` for JS/TS entry exports, `context` with `symbol` for a
definition and nearby sites, or `impact` with `changes` for 1–16 inclusive
`start_line`/`end_line` ranges in that file. Mark a deletion with
`{"deleted":true}` and check the earlier revision separately. For ambiguous
context, add the declaration name's `line`. For JS/TS methods, ask “Who calls
Queue.flush in src/queue.ts?” and use `symbol=Queue.flush` with `view=context`.
Review `target_class`, optional `call_resolution` and `source_inventory.analysis.gaps`
on every page. Continue with its `next_cursor` and unchanged selectors.
Use `shin_read` for clipped bodies. Static links do not prove execution.

SOURCE follow-ups require the same project and query snapshot. Document paths in
`document_context` are not SOURCE bindings: use authorized ordinary readers for docs
and build files without SOURCE locators. Refusal does not prove a file is absent.
After snapshot mismatch, query the same project once; do not retry the old read.
When a SOURCE locator was returned without its text, pass its `byte_start` and
`byte_end` as `range` to `shin_read` when the tool advertises it. Use
`start_line` and `end_line` for inclusive physical lines. Keep the same project,
path and snapshot. Narrow the range when the response budget is exceeded.

If `shin_read` advertises `source_numbers`, request up to four distinct
SOURCE numbers together from the latest unambiguous query on this connection.
Use the same project, snapshot, real `session_id` and the query's
`request_trace.request_id` as `parent_request_id`. Omit `path` and `range`.
Read results follow request order. For an older query use its exact path
and byte range. An upstream omission alone has no SOURCE number.

When `source_scope.selection=automatic-project-text`, Shin searches eligible
text under the registered folder, including unusual and extensionless files.
An empty `extensions` list in this mode means extensions do not restrict
selection. Use the returned scope, limits and omissions. Structured evidence
is available for supported formats. Other text can have exact
`bounded-text-fallback` locators. Use direct readers when evidence is missing.
An empty result does not prove absence.

Select each repository's allowed handle; single-root MCP cannot serve other roots.
Use a verified existing CLI route or authorized direct reads; never guess homes/grants.
Pass real host session IDs only, with the query's request ID for follow-ups.
Missing correlation is unknown. Never infer model identity, success or token savings
from call counts; client token usage and Shin requests measure different things.

On large automatic indexes, the SOURCE header can include `file_coverage`.
When `matching_files_complete=false`, only the reported file window was
examined for this question. Use a distinctive term, symbol or known path for
a narrower follow-up. This limit concerns the query; registration is unchanged.

## Request attribution

When the tool schema supports it, pass the real current host session ID as
`session_id` on project calls (Codex: read `CODEX_THREAD_ID` from this chat's shell
once). Reuse it across projects in that chat; delegates use their own actual IDs.
Pass `model_id` only when the host explicitly identifies the current model and the
schema supports it; refresh it after a model switch. Do not infer it from a client,
previous turn, default setting, title or process. Omit unknown values. These labels
are caller-reported statistics, not verified model identity or task success. For
read/inspect following a query, also pass its `request_trace.request_id` as
`parent_request_id` when supported. Never persist a chat ID into shared MCP config.

## Availability and quality

Honor explicit `retrieval_ready` when present. Otherwise use a successful
`ok=true`, `local_ready=true` response. Managed projects qualify current
evidence under the kit's automatic checks. Report partial coverage and real warnings. A source entry can still be withheld after a change.
Respect authority, freshness, integrity, safety and resource refusals.

## Pending reader status

A status with `query_available=true` and `next_action=shin_query` permits one useful
query while `local_ready=false`. `project_state=qualified` with
`reader_state=warming` means its in-memory reader is starting.
With `reader_state=standby`, the useful query starts that reader on demand.
`project_state=refreshing` with `reader_state=waiting-for-qualification` means
background qualification is pending. Submit the useful query once. The
20-second readiness budget includes time queued in the adapter. Search and
delivery take additional time. Do not poll or sleep.

If `verified_source_selection=true`, ask the useful query once. An exact
definition query can return `query_scope=verified-edited-source`. Use its
snapshot only to read the returned file. Requery after a mismatch.
A missing caller or definition remains inconclusive until the refresh finishes.
`service-busy` indicates contention. Let active calls finish before retrying
a useful read once. `refresh-timeout` refers to the background check. Follow
the typed recovery advice and use authorized direct sources if needed.

## Snapshot convenience

When the advertised schema permits it, omit a follow-up snapshot only after a
successful query with the same real session_id and project on this connection.
The adapter pins it; explicit snapshots stay strict. Concurrent queries or a new
connection require the exact returned snapshot. Check `context_result.source_basis`
and `guidance` when available. `found` only confirms evidence delivery.
For `search-candidates`, verify the relevant statement in shown TEXT. A static
reference cannot prove execution. If a statement is missing, use a narrow
snapshot-bound read or an authorized source. Report unresolved gaps. Engine misses do not require restructuring project documentation.

For a JSX refactor, compare `sites_shown` and `sites_found` in
`context_result.jsx_usage`. To list direct sites, pass the entry's `symbol`
and the path at `declaration_source` to `shin_inspect`. Follow
`source_inventory.relation_page.next_cursor` as `cursor` until null, keeping
project, snapshot, path and symbol fixed. Verify relevant `source_path` and
`source_line` ranges. Counts exclude test and spec JSX/TSX files. Inspect the
file without a symbol for other links. Report partial coverage.

For callers follow `context_result.call_usage`. For callbacks check
`context_result.function_value_usage`. Passing a function as an argument or
JSX prop does not prove invocation. In `relation_page.impact`, follow
`chains.examples` outward by named owner and verify the use lines. Check
`chains.budget_exhausted` and `relation_page.unresolved_in_file`. Treat
`indirect_examples` as file review hints only.
For an ambiguous caller question, use the exact file and declaration line
from `context_result.call_ambiguity.groups`. A path question can qualify either
endpoint, for example “Trace checkout in src/order.cpp:42 to stock::reserve in
src/stock.cpp”. In `context_result.call_path`, check both endpoint groups
if ambiguous and verify the SOURCE numbers for any observed route.
An empty indexed set cannot prove absence. For HTTP comparisons, query
each allowed project first. If advertised, pass `compare_http` with the
peer project, path and scoped snapshot to a file inspection with an explicit
local snapshot. Verify path-only hints and keep both provenances separate.
Use `compare_contracts` for HTTP, Kafka, JMS, SQL or Retool when advertised.
If the schema allows it, omit only the peer path to find candidates in that
project. Keep both explicit scoped snapshots and the local path. Verify each
`peer_path`. Omit view, symbol, cursor and compare_http.
Review hints, gaps and truncation. Page each file separately with
`view=contracts`. Static matches do not prove runtime connections.
When present, follow `contract_comparison.flows` in step order. Use
one-based `match_numbers` to find evidence in `matches`. Count listener
sites separately from pairs. Check competing SQL definitions or Retool
descriptors before selecting a target. For a crowded local page, try
starting from the other file with the same two scoped snapshots.
Treat `java-topic-symbol` pairs as hints. Follow the listener line on its
own side. Check the wrapper and actual topic name before claiming delivery.
When advertised, use `compare_contracts.openapi` for a separate YAML file
with its own project, snapshot and path. Reuse one snapshot per project.
Read `contract_comparison.http_routes` in client, operation, handler order.
Verify ambiguous sites and unknown methods. If comparison status is
`unavailable`, use only the local inventory. A null pair count means unknown.
Compare again at a later checkpoint with fresh scoped snapshots.
