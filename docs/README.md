# Documentation and platform support

[Install and connect](#installation-and-everyday-use) ·
[Compare platforms](#capabilities-by-platform) ·
[Check project status](cli.md#project-readiness-and-coverage) ·
[See the interface](images/README.md) ·
[Development](#development-and-evidence)

## Current preview

[Download preview dev.181](https://github.com/toseek-samurai/shin-context-engine/releases/tag/v2.0.5-dev.181)
or read the [release notes](releases/v2.0.5-dev.181.md).
The packages use Core **2.0.5-dev.63** and Observer, CLI and MCP **2.0.5-dev.181**.
The desktop packages also include Monitor **2.0.5-dev.181**.
The macOS kit, Windows ZIP/MSI and Ubuntu 24.04 x86_64 terminal archive passed
their [platform publication checks](https://github.com/toseek-samurai/shin-context-engine/actions/runs/53053448209).
Each download group has a
`shin-preview-PLATFORM.json` receipt binding its files to the qualified source,
CI run, attempt and SHA-256 values.
Core and Observer are versioned independently. `shin-context --version` reports
the generator, and `shin-ce --version` reports both component versions.
There is no stable public release yet.

### Next preview in source

The [dev.182 candidate](releases/v2.0.5-dev.182.md) improves reader startup,
shows return paths between visible groups in Monitor and adds an
[offline review tool](performance-and-review.md#review-saved-changes-locally)
for saved change reports.

### Changes in dev.181

- Find a large method's declaration and opening statements with a qualified name.
- Trace a Java HTTP handler through local calls to storage and request context.
  Ambiguous overloads stay unresolved.

### Changes in dev.180

- Find tests and assertions across separate source ranges.
- [Follow HTTP requests through OpenAPI](native-client-setup.md#follow-an-http-request-through-openapi)
  and compare message destinations, SQL objects and Retool resources across projects.
- Search ready projects while other readers warm up. Reconnect running MCP
  clients when upgrading from dev.179.
- Open [Code graph](#code-graph) and choose **Show nested links** to explore
  connections below the current folders.

### Changes in dev.179

- [Explore the code graph](#code-graph) on macOS and Windows. Move from a folder
  to a file and inspect the line behind a link. [See the three views](images/README.md#code-graph).
- [Find an edited definition](native-client-setup.md#queries-during-preparation-and-refresh)
  during a large refactor. Include the exact project-relative path to a previously
  indexed file. Late file notifications can trigger a fresh check within the
  original request deadline.
- [Inspect refresh costs](cli.md#automatic-refresh-and-reader-preparation).
  Diagnostics distinguish time spent verifying metadata from time spent
  checking source text and report how much of the search cache was reused.

### Changes in dev.178

- [Find a definition during a refresh](native-client-setup.md#queries-during-preparation-and-refresh).
  Shin can verify a declaration in an edited file before the full index is
  ready. A waiting query or file read can also bring forward the next check
  after an edit interrupts verification.
- [Compare contracts across projects](native-client-setup.md#compare-contracts-across-projects).
  Match HTTP routes, Spring Kafka topics, JMS destinations, SQL objects or
  Retool resources using a snapshot from each project. The matches describe
  connections visible in source code. Check the runtime configuration separately.
- [Reconnect Shin after upgrading from dev.175](native-client-setup.md#after-an-upgrade)
  to load the new MCP adapter. The [Homebrew tap](homebrew.md) updates independently.

### Changes in dev.175

[Trace a call by file and line](cli.md#follow-a-path-between-two-functions)
or inspect caller counts for each matching declaration. Java and C# lambda
sites appear separately. Retool workflow blocks link to predecessors and
indexed resources. After updating, reconnect Shin in clients that keep an
MCP process running. [Release notes](releases/v2.0.5-dev.175.md).

### Changes in dev.173

[Preview dev.173](releases/v2.0.5-dev.173.md) keeps large Java projects
searchable when same-class calls fill the graph budget. Look for
`local-call-limit` in symbol inspection. The update also improves
multi-function questions, exact paths, CSS selectors and cross-project
HTTP comparisons.

### Changes in dev.172

[Preview dev.172](releases/v2.0.5-dev.172.md) restores prompt refresh for
scripts in `bin/` and Maven files in `.mvn/`. It also improves
[idle reconciliation](architecture.md#idle-reconciliation) after a missed
event or a lost qualification receipt. On macOS, replacing a watched folder
invalidates its old subscription even while notifications are delayed.

### Changes in dev.171

[Preview dev.171](releases/v2.0.5-dev.171.md) introduces three
[inspection views](cli.md#inspect-exports-a-symbol-or-a-change), more precise
source excerpts and [method calls](architecture.md#javascript-and-typescript-method-calls)
that can follow inheritance and simple factories. The download links above
track a preview with verified packages for every platform.

**Before upgrading**, review the [project text and exclusions](local-kit.md#project-text-and-exclusions).
Starting with dev.171, Shin no longer masks credentials in included text or
checks values in task notes and execution reports.

### Changes in dev.170

Local schema references and Markdown operation links in OpenAPI descriptions
remain readable in more cases. See the [dev.170 notes](releases/v2.0.5-dev.170.md).

### Search and refresh

- [Search during a handoff](cli.md#save-and-resume-a-task). A checkpoint
  or resume can run alongside a search for the same project. If a note needs
  a newer snapshot, the search can still return independently verified files.
- [Refresh under load](architecture.md#refresh-scheduling). Shin limits
  parallel work under CPU or storage pressure. [Incremental indexing](architecture.md#incremental-indexing)
  reuses verified work for unchanged files within the same kit.
- [Understand a wait](cli.md#automatic-refresh-and-reader-preparation).
  Diagnostics can show which check is running and how long the refresh
  has been active. A request may have joined it partway through.
- On macOS an up arrow on the [menu bar icon](local-kit.md#update-an-existing-kit)
  marks an update. Open **About Shin** to review the offer.

### After upgrading

If a client reports `mcp-protocol-changed`, [reconnect Shin once](native-client-setup.md#after-an-upgrade)
and repeat the request. A new kit rebuilds indexes in the
background and keeps registered projects, exclusions, history and agent access.
The installer records a point-in-time count of pending projects. Open
**Projects** or run `shin-ce service-status --text` to check current progress.
A ready project can load its reader on demand.

### Working with an agent

- [Read numbered fragments](cli.md#read-numbered-fragments) when the first
  response lists more source locations than it can show. One MCP call can
  retrieve up to four excerpts from the same query.
- [Keep working during indexing](native-client-setup.md#queries-during-preparation-and-refresh).
  **Verified files** means an agent can search verified unchanged files
  and may also find a definition in an edited file. A first build still
  needs a qualified index.
  **Retrying check** means verification timed out. Shin retries automatically.
- [Search across projects](cli.md#parallel-mcp-searches) with up to four
  `shin_query` calls per connection. Two can run while two wait for a slot.
  Queue time counts toward each query's 20-second readiness budget.
- [Review agent access](native-client-setup.md#an-existing-shin-entry-conflicts)
  separately from enrollment. A connection can remember up to 64 approved
  paths within 32 KiB. The service still supports 16 registered projects.

### Finding code before a refactor

- Ask about a specific method, such as “Where does `WeatherStation.measure`
  read altitude?” Shin can show the operation and a second excerpt with the
  caller's arguments. [Check the source ranges](cli.md#inspect-evidence)
  to see how much of each method is visible.
- [Review change impact](native-client-setup.md#review-change-impact) with a
  file-scoped question such as “Who calls saveEntry in src/orders.ts?”
  Calls, imports and callbacks are separate observations. Check
  [the evidence returned](cli.md#inspect-evidence) before relying on a count.
- [Find JSX usages](native-client-setup.md#find-jsx-usages) by declaration name.
  The query counts direct usage lines separately from the examples it shows.
  [Page through the locations in the CLI](cli.md#list-jsx-usages) or use MCP.
- [Inspect exports, a definition or changed lines](cli.md#inspect-exports-a-symbol-or-a-change)
  starting with dev.171. These optional views reuse the current query snapshot.
- For project-wide callers or impact, repeat the search once the index is
  ready. A [partial result](architecture.md#source-access-during-an-automatic-refresh)
  can confirm a definition without showing all its callers.

### Setup and coverage

Shin uses syntax to find declarations in languages including C, C#, Python,
Kotlin and Groovy. Source discovery also follows static references in Gradle,
PostgreSQL, CI workflows and container configurations.
[Expanded syntax and configuration coverage](releases/v2.0.5-dev.146.md).

Monitor can [connect Claude Code and install its optional skill](native-client-setup.md#claude-code).
The same reviewed setup is available from the CLI on all three platforms.
Shin checks previously approved [Codex and Claude Code skills](native-client-setup.md#managed-instruction-updates)
on supported installs.

Starting with dev.171, Shin indexes the text of eligible files without
credential detection or line masking. Review [project exclusions](local-kit.md#project-text-and-exclusions)
before connecting a project or rebuilding an existing one. See
[partial coverage](cli.md#project-readiness-and-coverage) for availability during refresh.

The Homebrew tap has an independent qualified version, which can lag these
binary downloads. After installing, check the version selected by the tap with
`brew info toseek-samurai/tap/shin-context-engine`.
[Homebrew installation](homebrew.md).

The native macOS Monitor can preview kit removal with data retained, or remove
the kit, local data and verified Shin MCP entries together.
[Remove Shin from Monitor](local-kit.md#remove-shin-from-monitor).

Source identities are maintained in [VERSION](../VERSION),
[observer/VERSION](../observer/VERSION) and the
[development policy](machine/shin-development-v1.json). An installed process can
still belong to an earlier kit. Each IDE and desktop client manages its own
MCP connection.

## Desktop layout

Monitor has two main tabs, **Overview** and **Projects**. The footer opens **Journal**,
**Settings** and **About Shin**. Select a project to see its search metrics,
agent access and settings. The journal leads to call details, response timing
and agent token history.

### Code graph

In Monitor on macOS or Windows, open **Projects**, select a project and
choose **Code graph**. [View the screenshots](images/README.md#code-graph).

The project map opens in a separate resizable window. Drag to pan, scroll
over a folder to zoom in and use **Fit** to reset the view. Pause briefly
at high zoom to preview the next level inside the folder. Double-click
to fly into it. **Back** returns to the previous position and scale.

The map shows directed pairs on this page separately from links to other
pages. Select a group with off-page links and choose **Show related group**
to start a page at its first connected neighbor outside the current view.
**Back** returns to the original group.

**Since dev.180.** A line represents a direction between two visible
groups. The map selects a connected group when one is available.
If all connections lie deeper, choose **Show nested links** to jump to a
folder at the first endpoint of a cross-file link. **Start tour** can
follow the same shortcut. When the other end is on a different page,
use **Show related group** to reach a connected neighbor. If the map
reports only links within files, open a file to see its references. A folder may still have no lines between its children.

The graph requires full source coverage. A partially available project
can still answer searches over verified files. If Monitor briefly loses
contact, it hides the graph and rechecks the view when the same snapshot returns.

Open a file to explore its incoming and outgoing relationships.
**Search** takes a symbol, a file name or a question. Select a neighboring
file to see the source line. **Next site** cycles through its other links.
**Focus here** recenters the view. **Back** retraces your steps. If the
index changes, reopen **Project map** or repeat the search. Counts and
arrows describe indexed static relationships. See [scope and limits](architecture.md#monitor-code-graph).

**Start tour** hides the inspector and loops through the current map and
one connected folder when available. **Space** pauses or resumes, **Right**
advances to the next stop and **Esc** returns to your map. You can also
use the buttons along the top. System reduced motion settings replace
flights with direct cuts. Project names, paths and counts are visible
during a tour. The tour does not open source text.

### Platform windows

The macOS Sand panel fits its contents within the available screen space.
Its standard size is up to 520 × 680 points, or 400 × 560 in compact view.
Longer pages scroll. Windows has a notification-area panel and a resizable
desktop Monitor that remembers its placement. The terminal puts response
times, agent usage and the journal under **Activity**.

[macOS screenshots](images/README.md#macos-monitor) ·
[Windows screenshots](images/README.md#windows-monitor) ·
[Settings and updates](images/README.md#settings-and-updates) ·
[Terminal gallery](tui.md)

Check for desktop updates in **About Shin**. In the terminal, press `u`
to open **Settings → Updates**.

## Capabilities by platform

This table describes the published platform routes, including Linux terminal tools. A shared engine or
dashboard does not imply that every platform has the same setup and update tools.

| Capability | macOS native kit | macOS Homebrew | Linux / WSL2 terminal tools | Windows x64 ZIP / MSI |
| --- | --- | --- | --- | --- |
| Core, local Observer, CLI and MCP | Yes | Yes | Yes | Yes |
| Multilingual desktop Monitor with the Sand theme | Overview, Projects, Journal, Settings, About | Overview, Projects, Journal, Settings, About | No native desktop host | Overview, Projects, Journal, Settings, About |
| [Code graph and guided tour](#code-graph) | Yes | From dev.179 | No | Yes |
| Multilingual TUI with line charts (`shin-ce stats`) | Yes | Yes | Yes | Not implemented |
| Add a project from Monitor | Yes | Yes | Use CLI | Yes |
| Automatic MCP client configuration | Reviewed CLI / Monitor setup | Reviewed CLI / Monitor setup | Reviewed CLI setup | Reviewed CLI / Monitor setup |
| Automatic agent token-history collection | Codex, OpenCode, Hermes | Codex, OpenCode, Hermes | Codex, OpenCode, Hermes | Codex, OpenCode, Hermes |
| Storage management | Monitor and CLI | Monitor and CLI | CLI; TUI inspection | Monitor and CLI |
| Release checks | Automatic or manual | Homebrew commands | No automatic release download | Automatic or manual in Monitor |
| Update installation | Independent Updater, Monitor or CLI/TUI | `brew upgrade` | Replace the terminal archive or rebuild source tools | Monitor and UAC for MSI. Replace portable ZIPs manually. |
| Remove installation | [Reviewed removal in Monitor](local-kit.md#remove-shin-from-monitor) | [`brew uninstall`](homebrew.md#remove) | Remove the extracted terminal archive | Windows Installer for MSI, remove the extracted kit for ZIP |
| Background startup at login | Opt-in native service registration | `brew services` | No built-in OS service registration | MSI machine host supervises unelevated user runtimes |

Token totals from agent history are separate from MCP request statistics.
Missing or unavailable client history does not mean zero usage. Request timing
and the session journal remain available independently of agent token history.

The native binary kit targets **macOS 15+ on Apple Silicon**. Homebrew builds the
complete application from source. Its separate installation workflow checks
Apple Silicon and Intel before advancing the formula. Linux/WSL2 currently
offers the published Ubuntu 24.04 x86_64 terminal archive or source builds. The
archive includes Core, Observer, CLI, MCP, usage collection and the multilingual TUI. It
requires glibc 2.39+, libstdc++6 and OpenSSL 3. SQLite 3.54.1 is included
statically. The archive has no Linux desktop host, OS service installer or automatic updater. See
[Linux and WSL2 tools](building.md#linux-and-wsl2-terminal-tools).
Windows targets **x64 on local NTFS**; WSL tests exercise the
Linux implementation, not the native Windows application.

The macOS preview is ad-hoc signed, without Developer ID or notarization.
Homebrew is a project-owned tap, not an entry in Homebrew's official catalog.

## Windows Monitor

Open Windows Monitor from the notification-area panel to connect projects and
agents, review storage and check for updates. MSI updates use UAC, and the
installed CLI prepares enrolled projects after Windows Installer finishes.
See [setup and updates](windows-desktop.md#monitor-setup-and-updates) for the wizard
Finish action, saved results and unattended installation behavior.

## Installation and everyday use

- [macOS native kit](local-kit.md): installation, startup, updating and recovery.
- [Homebrew](homebrew.md): full macOS source package and its separate lifecycle.
- [Windows desktop preview](windows-desktop.md): ZIP/MSI, setup, reviewed updates and platform limits.
- [Build from source](building.md): Core, Linux/WSL2 and native Windows development.
- [Connect a coding agent](native-client-setup.md): automatic setup where supported and manual MCP examples.
- [CLI and diagnostics](cli.md): readiness, source reads, statistics and recovery.
- [Terminal gallery](tui.md) and [screenshot provenance](images/README.md).

## Development and evidence

- [Reliable answers across projects](reliable-answers.md) covers the current epic, acceptance criteria and evidence still needed.
- [Performance and change review](performance-and-review.md) tracks the comparative experiments, evidence for refactoring and graph views.
- [Architecture](architecture.md), [domain glossary](../GLOSSARY.md), [contributing](../CONTRIBUTING.md) and [test ownership](../tests/README.md).
- [Agent maintenance](agent-maintenance.md) covers managed discovery, authority and Core qualification.
- [Machine-readable contracts](machine/README.md) cover source identities and protocol boundaries.
- [Prepare and verify a preview](releasing.md) and check [Homebrew distribution](homebrew.md).
- [MCP agent instructions](../integrations/mcp/skills/shin-context/SKILL.md) accompany native clients.
  The [client hook](../integrations/client-hooks/README.md) and
  [semantic experiments](../integrations/semantic/README.md) are optional source integrations.
- [Third-party notices](../THIRD_PARTY.md) and [security reporting](../SECURITY.md).

Current guides describe the supported routes above. Files in `releases/` are
historical release or candidate notes: some candidates were never published, and
old installation commands describe their own version. Use the current guides for
installation. Old generator or release identities retained in contracts record
provenance; they do not promise a compatibility reader or a supported old kit.

Source tests, exact-package checks and installed interactive tests establish
different things. Each guarded platform publisher requires that platform's
matching source jobs and exact package proof; another platform's pending runner
does not block qualified downloads. Hosted Windows renders use software D3D11
without Explorer and do not certify notification-area behavior or an installed
MSI lifecycle. Screenshot fixtures use synthetic data; they are not measurements
of a live installation. See each platform guide for its verification scope.
