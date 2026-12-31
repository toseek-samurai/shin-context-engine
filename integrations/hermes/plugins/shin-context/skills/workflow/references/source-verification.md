# Source Verification

Read when a preview is incomplete, evidence conflicts, or identity, freshness or provenance affects a decision. The resolved Core contracts own semantics; these are source-reading procedures, not authority upgrades.

## Verify Exact Ranges

A heading-only Markdown range is a container, not its contents. Inspect its
child headings and bound an explicit source read at the next same-or-higher-level
heading. For a truncated JSON preview, use a structured parser to read the
requested keys from the named source; a filename or root summary is insufficient.
Keep these reads within the task's remaining byte/line budget and report any
missing content. This is additional source evidence and cost, not expanded Shin
coverage or a pass of the original single-call gate.

## Trust Boundaries

For the detailed policy, read `trust-boundary-hardening-v1.json` from the
resolved Core contract directory. In this workflow:

- Verified scope is transported retrieval support, not truth, deployment,
  approval, execution, or product authority.
- Pack deduplication is exact-only `canonical-record-v1`; matching text or path
  does not permit merging records with different stable metadata. Preserve all
  match edges and exact verification ranges.
- Missing or malformed cache state is a read-only verification fallback. Hermes
  never repairs or publishes it. Observer refreshes managed publications; an
  explicitly unmanaged output requires authorized Core publication and the
  consumer's strict validation route.
- The current generator is `shin-generator-v32-compact-rows`. Older indexes
  are not readable. A reader never rebuilds a publication. Unsupported formats
  require an authorized rebuild with the
  current binary at the same canonical external index, preserving publisher
  ownership. Release approval is separate from installation, deployment and
  consumer cutover. Keep the reviewed index, freshness and execution boundaries.

## Reviewing callers

Follow direct calls in `context_result.call_usage` and function arguments
or JSX props in `context_result.function_value_usage`. For a named symbol,
verify each use line in `relation_page.impact.chains.examples`. Passing a
function does not prove execution. File neighbors are review hints only.

## MCP Failure Guidance

If advertised, `shin_help` explains safe recovery and escalation; pass only an
optional `error_code`, never a project path or source text. It is static help,
not a readiness check. Follow `recovery.kind` and `responsible_party`: correct
requests, retry once at a useful checkpoint, inspect project evidence within task
authority, ask the owner/operator, or report to Shin maintainers. Missing evidence
does not prove a deleted file. `maintainer-diagnosis` with `cause_status=unconfirmed`
means the cause is unknown, not a confirmed engine bug. Include only reviewed code,
bounded diagnostics, versions and opaque correlation IDs; omit secrets and source
bodies. A disconnected adapter cannot serve help. Never weaken gates for recovery.

## Choosing the right reader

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
