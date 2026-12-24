# Machine-readable contracts

These JSON documents describe schemas, authority boundaries and verification
requirements. They are not evidence that a package was published, installed or
tested on a particular machine. For installation and platform capabilities, use
the [current documentation](../README.md).

## Current identities

- [VERSION](../../VERSION) identifies the current Core source.
- [observer/VERSION](../../observer/VERSION) identifies Observer, CLI, MCP and Monitor source.
- [shin-development-v1.json](shin-development-v1.json) records their independent development identities.
- [lexical-retrieval-v1.json](lexical-retrieval-v1.json) declares the current index reader/writer policy.
- [mcp-service-v1.json](mcp-service-v1.json) defines managed project discovery, source scope, MCP transport, runtime identity and reconnect boundaries.
- [shin-context-engine.manifest.json](shin-context-engine.manifest.json) describes the product and command inventory.

The current generator is `shin-generator-v31-block-lexical`. Retrieval requires
the running binary's generator; there is no reader for old index formats.
Managed publications are rebuilt from the selected folders and their current
exclusions. Standalone Core uses an explicit `build` and can use profiles, strict
quality suites and adoption markers. A read request grants no authority to rebuild
or replace a binding. See [index rebuilds](../local-kit.md#core-transitions-and-index-rebuilds).

## Find a contract

Start with the [MCP service](mcp-service-v1.json) for a registered project.
The standalone Core adoption and evaluation procedures apply to explicit
profile routes. They are separate from Monitor setup.

| Task | Contracts |
| --- | --- |
| Select managed files | [Automatic discovery](cold-start-bootstrap-v1.json) · [Kotlin](kotlin-source-bootstrap-v1.json) · [Retool source](retool-source-extractor-v1.json) |
| Check a query | [Retrieval evidence](retrieval-evidence-v1.json) · [Identifiers](identifier-evidence-v1.json) · [Provenance](evidence-provenance-v1.json) · [Diagnosis](retrieval-diagnose-v1.json) · [Observations](retrieval-observation-v1.json) |
| Inspect and read | [Member ranges](source-member-ranges-v1.json) · [Source records](source-read-v1.json) · [File ranges](source-file-read-v1.json) · [Batch retrieval](batch-retrieval-v1.json) |
| Track a publication | [Warm snapshots](shin-warm-snapshot-v1.json) · [Index lifecycle](index-lifecycle-v1.json) · [Snapshot diff](snapshot-diff-v1.json) · [Worktree diff](worktree-diff-v1.json) |
| Understand a task | [Context pack](agent-context-pack-v1.json) · [Pack diff](agent-context-pack-diff-v1.json) · [Change impact](change-aware-impact-pack-v1.json) · [Execution evidence](execution-evidence-v1.json) · [Receipts](execution-receipt-v1.json) |
| Check sessions and calls | [MCP activity and queues](mcp-activity-v1.json) · [Managed notes](local-session-recovery-v1.json) · [Standalone checkpoint](session-checkpoint-v1.json) |
| Qualify standalone Core | [Route selection](profile-routing-v1.json) · [Adoption](project-adoption-v1.json) · [Planner](adoption-planner-v1.json) · [Readiness](agent-readiness-v1.json) · [Validation](aggregate-validation-v1.json) |
| Evaluate several routes | [Federated Brief](federated-brief-v1.json) · [Federated evaluation](federated-eval-v1.json) |
| Develop and test Shin | [Component profiles](shin-component-profiles-v1.json) · [Resource budgets](shin-context-engine-perf-budgets.json) · [Static analysis](static-analysis-v1.json) · [Trust boundaries](trust-boundary-hardening-v1.json) · [Universality](universality-boundary-v1.json) |
| Integrate clients | [Companion protocols](shin-companion-protocols-v1.json) · [Desktop controls](shin-observer-desktop-plan-v1.json) · [Historical Hermes plugin](hermes-agent-integration-v1.json) |
| Review standalone Observer | [Sampling](shin-local-observer-v1.json) · [State reads](shin-observer-state-read-v1.json) · [Recovery](shin-observer-recovery-v1.json) · [Outbox](shin-observer-outbox-v1.json) · [Offline collaboration](shin-observer-offline-collaboration-v1.json) |
| Distribute a kit | [Portable layout](portable-distribution-v1.json) · [Updater](updater-bootstrap-v1.json) · [Release checks](shin-release-closure-v1.json) |

## Historical metadata and plans

The product manifest’s `project.version` follows `VERSION`. Older
`release.productVersion`, `release.generator`, top-level `version` or
`generator`, `stableBaseline`, milestone and `introducedIn` fields record the
origin of a contract or extension. They do not identify the current executable,
promise an old-version compatibility reader or establish a stable public release.
Use the source version files and current reader policy above for those decisions.

`accepted` and `active-contract` describe a contract's status, not installation
qualification. A plan, requirement, acceptance list or future integration section
does not prove its implementation. Check the corresponding source, test results
and exact-package receipt. The Observer archive/delivery contracts retain local
format and historical loopback-delivery rules; no standalone Server or remote
receiver is distributed.

## Maintenance

Keep behavior contracts aligned with the implementation and retain their
historical provenance. Version changes must update current source metadata
without relabeling old evidence. The build files own target source lists,
platform selections and dependency pins; inventories summarize their stated scope.

Use the existing [agent maintenance](../agent-maintenance.md) and
[test guide](../../tests/README.md) for validation. Release-contract, universality,
profile, documentation and client-guidance checks complement runtime tests; none
substitutes for an interactive or installed-platform check.
