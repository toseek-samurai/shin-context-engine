# Reliable answers across projects

**Active engineering epic.** This is the work plan for the source tree. The
[client guide](native-client-setup.md) describes the available operations.

An agent should be able to ask a question once, see the evidence needed to
act and understand which parts of the answer still need verification.
Prefer a verified answer that takes a little longer over an immediate miss.
Keep the existing deadlines, permissions, resource limits and response budgets.

## Current work in the source tree

The regression suite covers published behavior and the [dev.182 candidate](releases/v2.0.5-dev.182.md).

| Scenario | Required result | Regression coverage |
| --- | --- | --- |
| A question asks for tests while guides repeat every keyword | Prefer the requested suite. Keep the test declaration and a distant matching assertion visible. Reject comments, stale files and instructions about test tooling. | [Test selection](../tests/core/source_actions_test.cpp), [source delivery](../observer/tests/source_view_test.cpp) |
| A request, its configuration and a size check live in separate files | Retain all three excerpts within five results on the fixture. Require a matching owner reference and comparison for the helper. Preserve subsequent named lookups. | [Coordinated operations](../tests/core/source_actions_test.cpp) |
| A Java HTTP handler reads a trip and resolves the passenger identity through a helper | Show the mapped method and its store call in the first three excerpts. Show the helper, store and identity method within ten. Reject stale bytes, tied handlers and ambiguous overloads. | [HTTP dispatch checks](../tests/core/source_actions_test.cpp) |
| A qualified lookup names a method larger than the analysis window | Show its declaration first, including annotations when they fit. Preserve direct caller queries. Check long lines, overloads, nested methods, duplicate owners, cached reads and an edit outside the excerpt. | [Large method checks](../tests/core/source_discovery_test.cpp) |
| An example changes while a symbol definition stays current | Show the verified declaration and disclose omitted files. Keep waiting if only a mention is available or the requested file itself changed. | [Core file routing](../tests/core/source_discovery_test.cpp), [held publication](../observer/tests/local_service_test.py), [four outstanding MCP queries](../observer/tests/local_mcp_test.py) |
| A multi-part question matches a field write and a similarly named method | Keep the matching assignment visible within the existing response budget. Comments, comparisons and unrelated values must not take priority. | [Operation windows](../tests/core/source_discovery_test.cpp), [delivery receipts](../observer/tests/source_view_test.cpp) |
| One project is ready, one reader is cold, one publication is held and a fourth request is cancelled | The ready query finishes first. The cold query can finish while publication is still held. Cancellation frees its slot. The edited file becomes available after publication. Compare request diagnostics with the journal. | [Mixed service requests](../observer/tests/local_service_test.py), [MCP deadline and cancellation](../observer/tests/local_mcp_test.py) |
| A question asks about two fields far apart in one method | Recover a second, independently located assignment within the current budget. Exercise ordinary wording, a named method and explicit field names. Reject nested callbacks and competing writes. | [Field evidence](../tests/core/source_discovery_test.cpp) |
| The client, OpenAPI contract and handler live in two or three projects | Preserve direction and scoped source locations. Expose different methods, competing sites and missing evidence. Withhold results after grant revocation or stale snapshots. | [HTTP routes and delayed peers](../observer/tests/local_mcp_test.py), [syntax and observation limits](../tests/core/source_discovery_test.cpp) |
| A busy channel precedes a different message destination or resource ID | Retain distinct keys on both sides, count senders and listeners separately, and distinguish repeated uses from competing SQL definitions or Retool descriptors. Keep ordinary file pagination intact. | [Contract flows and mixed files](../observer/tests/local_mcp_test.py), [scoped requests](../observer/tests/local_rpc_test.cpp) |
| A PostgreSQL table uses named foreign keys or an identity column | Locate the definition and referenced objects at their original source lines. Reject unrelated syntax errors and malformed clauses. | [SQL contract checks](../tests/core/source_discovery_test.cpp) |
| A typed Java wrapper passes a topic object to a Spring listener | Keep sender, topic and registration locations. Require the same imported member. Keep dynamic names, different packages, shadowed owners, conditional registrations and literal topics separate. | [Java topic identity](../observer/tests/local_mcp_test.py) |
| A question names both a source owner and a call or declarative ID | Prefer the corresponding selected body to secondary context without changing the locator numbers, byte limit or receipt. Check comments, similar spellings and unrelated owners. | [Source view](../observer/tests/source_view_test.cpp) |
| A Java method starts in view but a named invocation lies beyond the visible lines | Return one complete invocation within the existing related-body budget. Reject overloads, competing calls, nested types, incomplete syntax and duplicate spans. A lambda provides lexical evidence only. | [Invocation checks](../tests/core/source_discovery_test.cpp) |
| A second question names a different owner or callee in the same Java, TypeScript or C++ file | Match cold and warm evidence, including ambiguity and missing paths. Reject same-size edits with restored timestamps. Exercise oversized files, eviction and independent readers. | [Call path and Java invocation checks](../tests/core/source_discovery_test.cpp) |
| A client disconnects while its reader is still selecting evidence | Count the wait through cancellation. Drain the pending reply without delivering it or charging the time to another request. | [Selection cancellation](../observer/tests/local_service_test.py) |
| A Python script runs several stages in a function and at module level | Show complementary observed operations, preserve short branches together and keep module output separate from the function. Reject ambiguous owners and broken syntax. | [Python operation checks](../tests/core/source_discovery_test.cpp) |
| Different Python questions reuse a verified file | Compare cold and warm ranges and hashes. Recompute term matches and record limits. Refuse an edit with identical size and modification time. Exercise eviction, overflow and an independent reader. | [Python cache checks](../tests/core/source_discovery_test.cpp) |
| A client needs a SOURCE read while other readers are cold | Share only the remaining parent queue window. Deliver two independent queries and their matching reads while two other readers remain locked. Keep four source calls per connection, two executing workers, local FIFO, cancellation, independent short waits and grant checks. | [Receipt bounds](../observer/tests/mcp_followups_test.cpp), [MCP admission](../observer/tests/local_mcp_test.py), [Windows burst](../observer/tests/windows_service_test.py) |
| A cold reader prepares a private search image during qualification | Recheck the published image and reject replacement before use. Keep the generation, live source audit and final verification independent. | [Reader admission](../observer/tests/local_idle_refresh_test.cpp) |
| A subscriber holds the macOS event queue while another reader opens | Open and answer for an unchanged qualified inventory. Refuse an edit that preserves file length and modification time. Repeat at the opening and closing boundaries. | [Cold reader tests](../observer/tests/local_idle_refresh_test.cpp) |
| Native event delivery is delayed on a wide tree | Check membership and closing stamps independently at both request boundaries. Compare the parallel walk with fresh serial discovery after edits and rule changes. | [Delayed events](../observer/tests/local_idle_refresh_test.cpp), [source observation](../tests/core/source_observation_test.cpp) |

For multi-step Python questions, measure a fresh reader separately from
repeated questions. Alternate the queries and compare their delivered
text, locations and omissions. Include files with similar terms. Measure
targeted reads behind concurrent cold requests and keep an independent
project as a control.

## Order of work

### 1. Keep useful evidence available during change

Start with a query matching an unchanged implementation and another file
being edited. Exercise both small indexes and large projects that first
choose files and then rank fragments. Test a held publication, a cold
reader, cancellation and four projects competing for the same service.

- Return independently verified text when the existing selection rules
  allow it. Report reduced coverage and the reason. Never return stale
  text, claim global completeness or answer a file-specific request with
  a different file.
- Keep the publication lock, project authority, ignore rules, active
  generation and final byte checks. If no safe answer exists, report the
  blocking stage and a useful next action within the original deadline.
- Verify recovery in the same client after publication. Preserve queue
  bounds, cancellation, fairness and snapshot isolation.

### 2. Find the decisive passage

For each test question, record the necessary facts and acceptable evidence
locations before running the search. Distinguish a missing file, a wrong
passage in the right file, a missing relation and a located passage whose
body did not fit. A successful request alone cannot establish answer quality.

- Test competing functions, nearby constructors, configuration, tests and
  older documentation. Use independent examples and alternate wordings.
- Check that the agent sees the relevant statement, the correct declaration
  and, where requested, the call site. A locator by itself does not count as
  visible evidence. A targeted follow-up can complete a bounded answer.
- Keep negatives for ambiguous names, unrelated callers, obsolete decisions
  and changes between search and read.

### 3. Follow dependencies across authorized projects

Build on [contract comparison](native-client-setup.md#compare-contracts-across-projects).
Start with client, API contract and handler. Then cover messaging, storage
and resource references. Track direction, project, snapshot, file, line and
the evidence for each hop. Report conflicts and missing or truncated hops.

- Distinguish a checked static match from a naming hint or a runtime claim.
  An unrelated service with the same route, a different method or an
  ambiguous destination must not become a confirmed link.
- Require explicit peer scope and independent checks on both sides. Exercise
  a changed peer, a revoked grant and an unavailable peer. No automatic
  enrollment, shared snapshot or expansion of access.

### 4. Measure the complete task

Use synthetic, redistributable fixtures for repeatable regression tests.
Recheck unfamiliar repositories separately without editing their sources,
instructions, exclusions or profiles. Keep private observations outside Git.

| Question | Evidence to record |
|---|---|
| Did a useful request get through? | Verified responses, verified partial responses, empty results, queue refusals, exhausted waits and hard blockers separately |
| Was the evidence correct? | Required facts supported by visible spans, incorrect links, wrong revisions and misleading claims of absence |
| What was missing? | File selection, passage selection, relation discovery and delivery omissions separately |
| What did it cost? | Time to first useful span and to all required evidence, including waits and follow-up reads, p50/p95, peak memory and refresh work |

Run the same cases before and after a change with warm and cold readers,
an active edit and concurrent requests. Keep failed and timed-out attempts
in the report. Compare like workloads. Ordinary activity logs cannot tell
whether a model understood an answer or why it switched tools.

## Completion criteria

Each acceptance case must have either its required verified evidence or
the expected explicit refusal or uncertainty. No new stale disclosures,
incorrect confirmed edges or lost required facts are acceptable. Review
unresolved availability, latency and memory regressions before release.
Keep the [source and package gates](agent-maintenance.md) independent.
