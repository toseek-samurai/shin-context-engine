# Native client setup

The graphical setup below is available in macOS Monitor, including the Homebrew
package, and Windows Monitor. The CLI provides the reviewed setup workflow
on macOS, Linux and Windows. See the [Windows guide](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/windows-desktop.md)
for MSI and portable-kit ownership.

[Set up in Monitor](#in-monitor) · [Use the CLI](#connect-from-the-cli) ·
[Check agent access](#the-agent-still-shows-the-old-project-list) ·
[Upgrade](#after-an-upgrade) · [Try a query](#getting-useful-context)

## Automatic setup

Register a folder once. Shin follows eligible new and moved files automatically.
Project `.gitignore` files supply the default rules. A root `.shinignore` can
override them. No project profile, marker or evaluation suite is required.
Grant each agent access separately. Installing optional instructions has its
own [review](#managed-instruction-updates).

### In Monitor

1. For the first folder, select **Set up Shin…**. To add another folder,
   open **Projects → Add project…**. Choose the folder and follow the
   preparation stages. For a folder already listed, open **Projects**,
   select it and choose **Project settings → Agent access**.
2. Select the agents and settings files that should have access. On Windows,
   select **Review connections** first. Confirm **Connect selected agents**.
   **Check project** tests local readiness independently of agent access.
3. After the first connection, reload Shin in the agent. Use the same step
   when replacing a static `--root` configuration. Restart the agent only
   if it has no reconnect action.
4. For an existing live connection, call `shin_projects` again to see the
   new folder. Pass its returned selector to `shin_status`. No restart is
   needed when the approved root list alone changes.

Monitor shows **Access not configured**, **Access configured**,
**Connection needs review** or a reconnect notice. These labels describe
the settings Shin found. A successful query confirms that the agent can
use the connection.

If **Connection needs review** appears, [check the existing Shin entry](#an-existing-shin-entry-conflicts).

Each live connection reads only its selected agent/profile's `shin` settings.
Connecting a project for Codex does not grant it to Hermes or another profile.
Removing a root or disabling that entry revokes access on the next call; an
in-flight result is withheld if its grant disappears. Invalid, missing or unsafe
settings fail closed. Manual exports remain explicit, static root lists.

### Supported agents and settings

The list detects settings directories and, on macOS, installed applications.
It shows the exact destination path. Detection does not modify files or select
agents on your behalf. Undetected supported agents can be configured for later use.
**Choose settings file…** selects an existing custom configuration.

| Agent | Default destination |
| --- | --- |
| Codex | `~/.codex/config.toml`, respecting `CODEX_HOME` |
| Claude Code | `~/.claude.json`, or `$CLAUDE_CONFIG_DIR/.claude.json` |
| OpenCode | `~/.config/opencode/opencode.jsonc` when present, otherwise `opencode.json`; respects `XDG_CONFIG_HOME` and `OPENCODE_CONFIG` |
| Command Code | `~/.commandcode/mcp.json` (user scope) |
| Hermes | `~/.hermes/config.yaml`, respecting `HERMES_HOME`; named profiles under `~/.hermes/profiles` are listed separately |

Choose the profile you actually use. Project-specific or centrally managed client
settings can take precedence over these user settings. Connecting a Hermes
profile does not switch the active profile or configure its siblings.
For Rider, Junie or another client without an automatic writer, use the
[manual export instructions](#special-cases). Shin leaves IDE settings files alone.

Existing Shin roots, other servers, model/provider settings and permissions are
retained. If the same `shin` entry uses another executable or data home, Shin
reports a conflict rather than taking it over. An existing disabled matching
entry is enabled when explicitly selected. Repeating the operation is a no-op.
Comments outside changed values and unrelated source text are retained.

All selected files are checked before writing begins. Each changed existing file
gets a private copy under its parent's `.shin-backups` directory. On POSIX,
backups use mode 0600 and replacements retain file permission bits; Windows uses
owner-private ACL checks and atomic replacement. Changed revisions, symlinks, hardlinks,
foreign ownership and writable-by-others files are refused. Invalid or ambiguous
formats, including YAML anchors, aliases and merge keys, are preserved for manual
review. Configuration files are bounded to 256 KiB.
Settings folders must also be owned by the user and writable only by that user.
For an `unsafe-directory` refusal, review the folder's ownership and write
permissions or choose a private settings location, then preview again. Shin
does not change existing folder permissions automatically.
If a file changes during the write phase, earlier successful targets stay configured
and the UI reports where it stopped. Retry safely after reviewing that conflict;
already configured targets are not duplicated. Restore a backup only after stopping
the affected client and reviewing changes made since that backup.

### Connect from the CLI

From a registered project, list the detected agents, review the proposed change
and apply its exact revision. The same commands work on macOS, Linux and Windows.

```sh
shin-ce client-targets
shin-ce client-connect --client codex --root /path/to/project
# Review the returned destination and revision, then apply that exact plan:
shin-ce client-connect --client codex --root /path/to/project --revision REVISION
```

Use `--config /absolute/path/to/settings` for a specific profile or custom file.
Portable kits also need `--home` pointing to the same data home used for `init`.
The commands do not enroll projects, run other clients, or print existing secrets.

Both desktop Monitors use `client-connect-batch`
for selected agents. It reads a UTF-8 JSON list from standard input. Each entry
names `client` and `config`. Review returns the results in selection order.
Applying with `--apply` requires the returned `revision` on every entry. If a file
changes after review, the result includes earlier successes and the failed entry.
Later files stay untouched.

A read-only export remains available for manual integrations:

```sh
shin-ce mcp-config --client codex --root /path/to/project --text
shin-ce mcp-config --client opencode --root /path/to/project --text
shin-ce mcp-config --client rider --root /path/to/project --text
```

## After an upgrade

When upgrading from dev.179 or earlier to dev.180 or later, reconnect Shin
once in each running MCP client to load the new adapter. If you see
`mcp-protocol-changed`, reconnect and repeat the query. Your enrolled folders
and agent grants carry over.

The [desktop code graph](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/README.md#code-graph) introduced in dev.179 needs no additional
MCP configuration. Open it from a project in Monitor once indexing finishes.

1. **Check indexing.** Shin rebuilds indexes in the background. The installer
   records how many projects were pending when it finished. Open **Projects**
   or run `shin-ce service-status --text` for live progress. A `current` project
   with a `standby` reader can take a query and warm up on demand.
2. **Check the running MCP connection.** A compatible native macOS update
   can keep the connection open. Reconnect Shin once to load a changed adapter
   or tool schema, including after `mcp-protocol-changed`. Reconnect after a
   Windows MSI replacement. Restart the client only if it has no reconnect action.
3. **Verify access.** Call `shin_projects`, select the exact folder and run
   `shin_status`. The service lists registered folders. Each agent sees its
   own approved roots. If a folder is missing, check **Project settings →
   Agent access** before changing any project or index.

## Managed instruction updates

Use **Review instructions…** for the first installation of the optional
`shin-context` skill for [Codex](#codex-instruction-updates) or
[Claude Code](#claude-code). Connecting MCP alone never installs a skill.
Shin checks previously approved files against its
ownership receipt and the bundled version at the following times.

| Installation | When Shin checks previously approved instructions |
| --- | --- |
| Native macOS | After a successful install, reinstall or update, including an unchanged kit |
| Homebrew | When the registered service starts from the selected keg, including automatic handoff |
| Homebrew to native | After the new installation and client connections are confirmed |
| Linux terminal archive | When the packaged registered service starts |
| Windows MSI | After successful project preparation in the signed-in user's session |

Shin checks Codex and Claude Code independently. It updates intact managed
files, adds new bundled pages and removes retired pages only if they still
match the receipt. A current skill needs no write. A missing or edited page,
an unowned installation, a conflicting version or an interrupted edit requires
review. The kit stays usable. Project instructions such as `AGENTS.md`,
extra notes, MCP settings and grants are outside this check.

The check uses the default client homes or `CODEX_HOME` and `CLAUDE_CONFIG_DIR`
when supplied to the installer or service. Automatic updates stay inside the
user's home. For other locations, portable Windows ZIPs or manually copied
skills, review the destination explicitly. The setup screen shows the current
state under **Project settings → Agent access**. The native install and update
JSON reports a separate `agent_skills` outcome for each client. Use
`shin-ce codex-skill` or `shin-ce claude-skill` for a read-only check.
An open agent session can keep instructions it has already loaded.

## Codex instruction updates

The published packages ship a selected, byte-checked `shin-context` skill bundle.
Monitor's Codex row shows instruction status separately from MCP access. Use
**Review instructions…**, inspect the destination, then confirm installation,
update or recovery. Opening the list performs no writes. MCP settings and
project enrollment are independent of this operation.

The same workflow is available without a project or running service:

```sh
shin-ce codex-skill
# Review the returned directory, changed_files, modified_files and revision:
shin-ce codex-skill --revision REVISION
```

`--config /absolute/path/config.toml` selects a Codex home explicitly; otherwise
`CODEX_HOME` or `~/.codex` is used. The settings file itself is never changed.
For source checkout tooling, `make install-codex-skill SHIN_CE=/path/to/shin-ce`
previews the bundle shipped with that built CLI. Repeat with the returned
`SKILL_REVISION=REVISION` to apply it; it does not copy arbitrary checkout files.

Only files matching a previous ownership receipt are replaced or retired.
Extra user files remain untouched; modified or deleted owned files require
manual review. An unmanaged copy exactly matching the current bundle can be
adopted without rewriting it. A differing unmanaged copy is preserved: review
it manually rather than assuming it is an unmodified old release. Content hashes,
not a release number alone, determine whether an instruction update is needed.
For later updates, see [managed instruction updates](#managed-instruction-updates).

Private ownership and interrupted-write state live under
`<Codex home>/.shin-agent-skills/shin-context`. Recovery restores the previous
bytes only while files still match either side of the saved operation; later
user edits block that recovery and are preserved. Recovery does not replay the
abandoned update. Review a fresh plan afterward. File/path safety checks, size
bounds and stale-review refusal also apply to this workflow.

## Claude Code

1. In Monitor, add the folder from **Projects**. For an enrolled folder, select
   it and open **Project settings → Agent access**.
2. Select **Claude Code** and confirm **Connect selected agents**. Shin adds the
   folder to the user-scoped `shin` MCP entry. The entry is visible across
   Claude Code projects and serves only its explicitly granted folders.
3. To install the optional `shin-context` skill, use **Review instructions…**
   on the Claude Code row and confirm **Install instructions**. This installs
   the skill once in `~/.claude/skills/shin-context` or under `CLAUDE_CONFIG_DIR`.
4. After the first MCP configuration, open a new local Claude Code session and
   check `/mcp`. For a first search, ask Claude to use Shin to locate where the
   project validates incoming requests.

Claude Code gives its project-local entry and repository `.mcp.json` precedence
over user settings. Monitor reports and preserves an existing `shin` entry in
either location. It also preserves other MCP servers and custom skill edits.

For terminal-only installs, use `shin-ce client-connect --client claude` with
the [reviewed CLI workflow](#connect-from-the-cli). To install or update the skill,
run `shin-ce claude-skill`, then `shin-ce claude-skill --revision REVISION`.
Use `--config-dir DIR` for an explicit Claude Code home.

For client-specific details, see the MCP guides for
[Codex](https://learn.chatgpt.com/docs/extend/mcp?surface=cli),
[Claude Code](https://code.claude.com/docs/en/mcp#user-scope),
[OpenCode](https://opencode.ai/docs/mcp-servers/),
[Command Code](https://commandcode.ai/docs/mcp) and
[Hermes](https://hermesagent.com/docs/user-guide/features/mcp).

## Special cases

### Rider AI Assistant and Junie

Export the configuration for your enrolled project:

```sh
shin-ce mcp-config --client rider --root /absolute/path/to/project --text
```

For a portable installation, add `--home /absolute/path/to/private-data`.
The export supplies the installed package's executable and matching data-home
arguments; keep both when adding the server to your client.

- In **Rider AI Assistant**, open **Settings → Tools → AI Assistant → Model
  Context Protocol (MCP)**, add a STDIO server and paste the export. Select
  the intended scope and apply. See the
  [AI Assistant MCP guide](https://www.jetbrains.com/help/ai-assistant/mcp.html).
- For **Junie**, merge the `shin` entry into `~/.junie/mcp/mcp.json` for your
  user account or `.junie/mcp/mcp.json` for this project. Preserve other
  servers and keep private paths out of shared files. If the host already
  provides Shin, check its settings before adding a second entry. See
  [Junie's MCP configuration guide](https://junie.jetbrains.com/docs/junie-cli-mcp-configuration.html).

These are separate client integrations. Rider's **MCP Server** page exposes IDE
features to other agents; it does not connect an agent to Shin.

### Custom settings and profiles

For a supported client, use **Choose settings file…** in the setup window. Select
that client's actual configuration file, including its project-specific file if
it overrides user settings. The format must match the selected client.

The equivalent CLI flow keeps the same destination for preview and apply:

```sh
shin-ce client-connect --client codex --root /absolute/path/to/project \
  --config /absolute/path/to/config.toml
shin-ce client-connect --client codex --root /absolute/path/to/project \
  --config /absolute/path/to/config.toml --revision REVISION
```

Use the revision returned by the first command. If using a portable data home,
pass the same `--home` to both commands. For another MCP host, enter the absolute
`shin-mcp` executable and argument list from [Manual configuration](#manual-configuration)
using that host's STDIO settings.

### An existing Shin entry conflicts

Compare the agent's `shin_projects` list with `shin-ce service-status --text`.
The service registers up to 16 projects. A connection can save up
to 64 approved paths within 32 KiB. A saved path does not enroll a project
or give the agent access to a detached folder.

If setup reports `client-config-limit`, it leaves the settings file unchanged.
Long paths can fill the catalog before it reaches 64 entries. Review the
agent's `--root` entries and confirm which folders should retain access
before removing obsolete entries.

Compare the existing executable, `--home` and all `--root` arguments with the
installation you intend to use. If both installations are needed, create a
separately named MCP server entry through the client's own settings. If replacing
an old entry, back up the file and review the roots and data home before editing;
changing the executable alone does not migrate enrolled projects or their data.

For configurations using YAML aliases, managed symlinks or other unsupported
layouts, merge the entry manually using the client's documented configuration
mechanism. Keep its existing structure and other settings intact.

### The agent still shows the old project list

First check that agent's access state for the project in Monitor. For **Access
not configured**, select and connect the agent. With a live project list, ask
the agent to call `shin_projects` again, select the returned project, then call `shin_status`.
For an older/static connection, reload or reconnect its MCP server once; restart
the agent only if the host offers no connection reload. If the project is still
missing, check the active client profile, settings precedence and the `--root`
arguments in that entry. The setup window grants access only to selected clients.

### Restore a configuration backup

Close the affected client. Back up its current configuration before restoring.
Find the original file under the configuration directory's `.shin-backups`
subdirectory and compare it with the current file. Restore only the intended
file, retaining any later settings changes you still need; do not replace the
whole configuration directory. Reopen the client and check its other MCP servers
as well as Shin. Restoring client settings does not remove a project from Shin.

## Manual configuration

The kit includes `bin/shin-mcp`, a native stdio MCP server. Manual exports serve
only the explicit startup roots and use local project bindings under the selected
data home. Automatic writers bind the adapter to the selected
agent's live settings. Neither mode provides login,
selects a project implicitly or authorizes publication.

For a default per-user installation, use the installed binary and an absolute
project path. The installation already records the data home:

```json
{
  "command": "/Users/YOUR_NAME/.local/opt/shin-local/bin/shin-mcp",
  "args": ["--root", "/absolute/path/to/project"]
}
```

Replace `YOUR_NAME` and the project path; JSON command fields do not expand `~`.
Initialize the project with `shin-ce init` first and check `shin-ce status --text`.

For portable use, keep each client entry scoped to the intended project and set
`--home` to the same private data home used by `shin-ce`. A single-root
configuration has this command and argument shape:

```json
{
  "command": "/path/to/extracted-kit/bin/shin-mcp",
  "args": [
    "--root", "/path/to/project",
    "--home", "/path/to/private-data"
  ]
}
```

Use the configuration field names required by the MCP host. Preserve its existing unrelated settings. Do not paste credentials into this entry; the local adapter does not use an account credential.

For a conversation that needs several projects, supply each allowed root explicitly. The adapter advertises project listing and requires the selected project handle on subsequent project calls. A host that does not support this flow can use one MCP entry per project instead.

```json
{
  "command": "/path/to/extracted-kit/bin/shin-mcp",
  "args": [
    "--root", "/path/to/project-a",
    "--root", "/path/to/project-b",
    "--home", "/path/to/private-data"
  ]
}
```

The native `shin-ce` CLI can query the same enrolled project without changing client settings:

```sh
/path/to/extracted-kit/bin/shin-ce query "a focused question" \
  --root /path/to/project --home /path/to/private-data
/path/to/extracted-kit/bin/shin-ce inspect path/to/file.cpp \
  --snapshot SNAPSHOT_ID --root /path/to/project --home /path/to/private-data
/path/to/extracted-kit/bin/shin-ce read path/to/file.cpp \
  --snapshot SNAPSHOT_ID --root /path/to/project --home /path/to/private-data
```

The current preview permits omitting `snapshot` after a successful
query with the same real `session_id` and project on the same MCP connection. The
adapter pins it privately for 15 minutes; concurrent queries, reconnects or an
unknown identity require an explicit snapshot or a fresh query. Explicit snapshots
are always checked.

Use the snapshot returned by the query for `inspect` and `read`. Paths are project-relative. Check project and service status before relying on results. Missing or stale evidence is not permission to enroll, rebuild, or replace a project index; ask its owner before changing an existing binding or publication authority.

For installation, package contents, and the local service lifecycle, see the [local kit guide](local-kit.md).

## Agent routing and read refusals

Use Shin when entering unfamiliar project code, recovering context, or locating
source contracts. Load the `shin-context` workflow, select the exact enrolled
project and ask a focused query. Once a path or symbol is known, ordinary reads,
rg/jq, IDE navigation, edits and tests are appropriate. There is no call quota.
Keep each repository's context separate when a task spans projects; a single-root
MCP entry does not grant access to other repositories.

`shin_read` reads scanned source files identified by query SOURCE locators.
A document excerpt is not automatically such a locator. `source-read-document-only`
means the path is indexed as document evidence: use its excerpt or an authorized
ordinary local reader. `source-read-unknown-file` means no scanned source binding
exists in the selected snapshot; it does not prove that a file is absent on disk.
Use an authorized direct reader for uncovered files. On a snapshot mismatch,
query the same project once and use its new snapshot for the next source read.

When `context_result.omitted_sources` lists fragments you still need, pass
up to four distinct one-based `source_numbers` to `shin_read` in a single
call. Use the same project and real `session_id`. Set `parent_request_id`
to the query's `request_trace.request_id`. Omit `path` and `range` in this
mode. For example, `"source_numbers": [6, 4]` returns the original SOURCE 6
as the first read fragment and SOURCE 4 as the second. The response repeats
the requested numbers in order.

Numbered reads use the last unambiguous query on this connection. An
explicit snapshot must match it. For older or concurrent queries, use
the explicit snapshot, path and byte range. An upstream omission has
no number of its own. A shared path in two lists can refer to different
ranges or to a separate request for the entire dependency.

Treat returned source as potentially sensitive. Starting with dev.171,
Shin preserves included text, including credential-like strings. Exclude private files before setup.
Leave credentials out of checkpoints, reports and shared conversations.

## Getting useful context

Ask one focused question in English, even when the conversation is in another
language. Keep identifiers, paths, quoted strings and error text exactly as
they appear in the repository. Reply in the user's preferred language.

### Find JSX usages

Try “Where is ItemGrid used?” or “Which views render ItemGrid?” with a component
name from your project. For broader discovery, ask “Which shared React controls
implement table filters and dialogs?”
A `jsx-declaration-window` starts at the component definition and can contain
only its first lines. The optional `jsx_consumer_files` field counts distinct
indexed files with directly linked JSX tags, excluding `.test` and `.spec`
TSX/JSX files. Several renders in one file count once. A `source-jsx`
reference shows the actual tag, which may use a local alias. Ask about CSS
or documentation explicitly to prioritize those files instead.

For a usage question, check `context_result.jsx_usage` in the query reply.
Each entry names a component and points to its declaration by the one-based
`declaration_source` number in `SOURCE`. For example, `sites_found: 5`,
`sites_shown: 2` and `sites_omitted: 3` mean that Shin found five directly
linked JSX lines and included two explicit examples. `consumer_files` counts
distinct files, so two lines in one file contribute two sites and one file.

For a component refactor, use `declaration_source` to find the declaration's
`path` in `SOURCE`. Pass this path and the entry's exact `symbol` to
`shin_inspect`. On a multi-project connection, keep the same `project` and
pass `mcp_snapshot` as `snapshot`. On a single-root connection, use
`snapshot_id`. The list includes examples already shown. A local import
alias resolves to the declared name. An empty page cannot rule out indirect
uses or unresolved imports.

1. Read `source_inventory.relations`. Each `source_path` and `source_line`
   locates one consumer line. Use a focused `shin_read` with that line range
   to verify a change.
2. Check `source_inventory.relation_page`. It gives the zero-based `offset`,
   rows `returned`, `total` and `remaining`. If `next_cursor` is a string,
   repeat the call with that value as `cursor` and the same inputs.
3. Stop at a null `next_cursor`. If the snapshot changes, start over with
   the new query snapshot. Do not combine pages from different snapshots.

Without `symbol`, the same paging mechanism lists resolved file links,
including imports and links from test files. Only the first page carries
the bounded declaration inventory. Its omissions are independent of the
link count. Under a partial or stale response, report missing coverage.

In the terminal, use `shin-ce inspect src/grid.tsx --snapshot SNAPSHOT_ID --symbol ItemGrid`
with your declaration path, snapshot and symbol. Add `--cursor NEXT_CURSOR`
only when the response gives a continuation.
[CLI walkthrough](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/cli.md#list-jsx-usages).

### Review change impact

Ask “Who calls loadItems?” If several files define that name, ask
“Who calls loadItems in src/items.ts?” to select the declaration.
“What does loadItems call?” follows the opposite direction.
Check `context_result.call_usage` for incoming calls. Follow the same
inspection steps as for JSX, using the declaration file and exact name.
`sites_found` counts distinct lines, even when several belong to one file.
`sites_shown` counts the explicit examples that reached the agent. Use the
same snapshot to read any missing range.

`context_result.call_ambiguity.groups` separates
observed calls by declaration. Use a group's exact file and line to inspect it.
For a route, ask “Trace checkout in src/order.cpp:42 to stock::reserve in
src/stock.cpp”. `context_result.call_path` gives the observed steps, any
ambiguous endpoints and the address of the terminal declaration. Check the
returned SOURCE lines before relying on the route.

Starting with dev.171, ask “Who calls Queue.flush in src/queue.ts?”
for a JS/TS method. When `shin_inspect` advertises `view`, use
`view=context`, `path=src/queue.ts` and `symbol=Queue.flush` with the same
snapshot. The class name selects the declaration even if its callers use
an alias. Check `target_class` and the declaration range. An optional
`call_resolution` explains a call through an inherited method, `super`
or a factory result. A proven `assigned-function` call appears under
the replacement function and has no `target_class`.
Since dev.174, Shin also supports qualified Java method names in `context`
and recognizes concrete methods in abstract TypeScript classes. A
`call-site-window` shows a specific example. Use `context` or `impact`
to inspect the other callers and gaps.
The `member-dispatch-not-exhaustive` advisory means that other runtime
implementations or unobserved callers may exist.
For Java, `local-call-limit` means some same-class sites did not fit in the
graph. Read the relevant method before drawing conclusions from a zero
count. The file remains searchable. A named TypeScript arrow field such
as `Queue.save` can also be inspected with `view=context`.

Java and C# lambda sites are listed as `deferred` with their
enclosing method. C# `declared-receiver` sites point to the method declared on
the receiver type. Inspect the type's file to find explicit interface
implementations. Use each declaration and its source line to distinguish
these relationships when reviewing a change.

For a Retool workflow, inspect a block's YAML path without a symbol.
`source-workflow-predecessor` points from the block to its declared
predecessor. Inspect the predecessor's file for incoming links from
dependent blocks. `source-resource-binding` points to the indexed resource
descriptor when its UUID resolves uniquely. Follow these paths with the same
project and snapshot.

Ask “Where is loadItems passed as a callback?” to check
`context_result.function_value_usage`. For a known declaration use
`shin_inspect` with its exact symbol. `source_inventory.relation_page.impact`
separates direct calls, JSX sites and other references. The latter include
`callback_arguments`, `jsx_function_props` and `constructor_sites`.
`same_file_sites` is a subset of the total. A callback can be passed without
ever running. Test and example counts use path conventions.

Read `impact.chains.examples` from the inspected symbol out to its named
consumers, up to three hops. Each step includes a source path, the owner's
declaration line and the use line. A chain stops at an unknown owner.
Check `budget_exhausted` before drawing conclusions. The separate
`indirect_examples` list suggests neighboring files to review. When a file
has unresolved exports, `relation_page.unresolved_in_file` groups recorded
failures by reason for that file. `no-indexed-sites` leaves dynamic or unsupported uses open.
`symbol-analysis-unsupported` means file inspection or a direct source
search is needed. The end of paging only covers indexed links.

### Compare contracts across projects

Query each authorized project separately. Keep the project handle and
`mcp_snapshot` from each reply. To compare a client with a service or
OpenAPI definition on a multi-project MCP connection,
use `shin_inspect` with both explicit snapshot handles and the file paths
from those queries. Omit `symbol` and `cursor`.

```json
{
  "project": "CLIENT_HANDLE",
  "snapshot": "CLIENT_MCP_SNAPSHOT",
  "path": "src/client.ts",
  "compare_http": {
    "project": "API_HANDLE",
    "snapshot": "API_MCP_SNAPSHOT",
    "path": "src/ItemsController.java"
  }
}
```

`http_comparison.matches` lists up to six static candidates. Check the
method for a `path-only` match. Literal fetch calls, simple request wrappers,
Spring mappings and OpenAPI operations cover a subset of routes.
When `wrapper_hint` is `local` or `peer`, check that side's imported helper.
Shin inferred the method from a naming convention or a literal method
argument. A module-level constant plus a literal suffix can supply a path.
Shin recognizes global fetch, the default export of `node-fetch` and the
named `fetch` export of `undici`, including aliases. An unrelated import
named `fetch` does not establish an HTTP call.
Dynamic prefixes, rewrites, hosts and runtime authorization require separate checks.
Each side retains its own grant and snapshot. A changed snapshot requires a
fresh query.

When the adapter advertises `compare_contracts`, use it in place of
`compare_http` in the same request to compare any of these file pairs.

| Files | Static evidence |
| --- | --- |
| JS/TS or Retool REST client and a Spring handler, C# route or OpenAPI operation | Same path and compatible HTTP method. A wrapper, convention-based C# mapping or unknown method is a hint. |
| Java sender and listener | Same literal Spring Kafka topic or JMS destination. Brokers, consumer groups and runtime configuration need separate verification. |
| SQL reference and table or view definition | Same object and schema when present. An unqualified name is a hint. Check the database and search path. |
| Retool app query or workflow block and a resource descriptor | Same static resource ID. Verify the environment separately. |

If the peer path is unknown and the adapter marks it optional, keep the
local path and both explicit snapshots. For example, to find handlers in
one selected API project, call `shin_inspect` with these arguments.

```json
{
  "project": "CLIENT_HANDLE",
  "snapshot": "CLIENT_MCP_SNAPSHOT",
  "path": "src/client.ts",
  "compare_contracts": {
    "project": "API_HANDLE",
    "snapshot": "API_MCP_SNAPSHOT"
  }
}
```

Read `contract_comparison.matches` for up to six candidate pairs. Automatic
lookup reports `peer_path` on each match and `files_checked` on the comparison.
It uses up to eight distinct keys from the first local page and checks up to
16 candidate files within the selected peer. Check `keys_skipped`,
`candidates_truncated`, local `analysis.gaps` and `peer_gaps`. In dev.179,
an explicit peer path compares the first pages of those two files.

`observed_pairs` counts pairs on the returned pages only. If `truncated` is
true, narrow the search to a known peer path or inspect each file separately
with `view=contracts` and `source_inventory.analysis.next_cursor`. A missing
pair cannot establish absence, even if every candidate fit the budget.

#### Follow messages, SQL references and Retool resources

**Since dev.180.** When the adapter advertises `flows`, read
`contract_comparison.flows` alongside `matches`. Each entry groups one
protocol, name and local role. The two `steps` keep their logical
order even when you start at the receiving end.

| Steps | How to interpret multiple sites |
|---|---|
| Kafka or JMS producer → consumer | Several senders or listeners may be legitimate. Check the broker, consumer group or queue configuration separately. |
| Java topic symbol → Spring Kafka listener | Treat `basis=java-topic-symbol` as a hint. Check the imported constant, its runtime name, the sending wrapper and the listener implementation. |
| SQL reference → definition | Several queries can use a table. Competing table or view definitions are ambiguous. A name without a schema is a hint. |
| Retool use → resource | Several app queries or workflow blocks can use the same resource. Competing descriptors for one ID are ambiguous. A descriptor with `scope=file` identifies the whole file. |

For example, two sends and three listeners can yield six candidate
pairs. Check `steps[].sites` for the two independent counts.
`match_numbers` refers to entries in `matches`, starting at 1. Resolve
the local and peer lines under the corresponding path and snapshot.
Only the displayed pairs supply addresses for a follow-up read.

For a direct Spring `ContainerProperties` subclass, the topic and listener
can be on different lines. Follow `local_listener_line` or
`peer_listener_line` to `setMessageListener` on the corresponding side.
An imported Java member such as `example.Channels.ITEMS` is a symbolic
key. A broker topic spelled exactly the same cannot match that symbol.
Dynamic configuration or competing registrations can produce
`unverified-kafka-listener`. Check the constructor directly in that case.

A `static-candidate` is source evidence. Review `ambiguous` targets and
verify `hint` matches independently. For `incomplete` results, check gaps,
remaining counts and the difference between `observed_pairs` and the
number of displayed matches. A step marked `not-observed` has no matching
site on the selected pages. A `not-shown` step has no displayed pair.

The comparison reserves room for distinct message, SQL and resource
keys before repeated sites. If `selection=distinct-contracts-first`
appears in the local analysis, request a separate `view=contracts` page
to read the file in source order. HTTP routes and flows share six
summaries and 6144 bytes. Check `flows_truncated` and
`http_routes_truncated`. For a large file, start at the other end with
the same two scoped snapshots and name the large file as the peer.

For a slow comparison, set `diagnostic=true`. Completed comparisons
include `contract_comparison.phase_ms`. Compare `local.rpc` and
`peer.rpc` with `matching` and `grant_rechecks`. Admission, retrieval
and final verification are parts of each service call. The handler
duration includes these calls and stops before reply serialization.

#### Follow an HTTP request through OpenAPI

**Since dev.180.** When the adapter advertises
`compare_contracts.openapi`, the previous example can also return
`contract_comparison.http_routes`. If the peer contains both the specification
and implementation, try automatic lookup first. When the specification lives
elsewhere, query its project and name the exact YAML file.

```json
{
  "project": "CLIENT_HANDLE",
  "snapshot": "CLIENT_MCP_SNAPSHOT",
  "path": "src/client.ts",
  "compare_contracts": {
    "project": "API_HANDLE",
    "snapshot": "API_MCP_SNAPSHOT",
    "path": "src/ItemsController.java",
    "openapi": {
      "project": "SPEC_HANDLE",
      "snapshot": "SPEC_MCP_SNAPSHOT",
      "path": "api/items.yaml"
    }
  }
}
```

Use the same snapshot for every file from one project. Each route lists
client, operation and handler in that order, even when starting at the
handler. Resolve `side=local` against the original request, `peer` against
the comparison and `openapi` against the explicit specification. An
automatically discovered step carries its own path.

| Route status | How to use the evidence |
|---|---|
| `static-candidate` | Inspect the three source lines. Check the service address and runtime routing independently. |
| `hint` | Verify the wrapper, HTTP method or convention behind the suggested connection. |
| `ambiguous` | Review the competing sites. Use an explicit peer path to narrow the comparison. |
| `method-conflict` | Check which HTTP verb the caller actually uses. The other verb cannot establish this connection. |
| `incomplete` | Check the missing steps, page limits and gaps before drawing a conclusion. |

When the local page fits the eight-key filter, an explicit peer file is
filtered by those names before pagination. A plain `view=contracts`
inspection still pages through the entire file.

If `contract_comparison.status=unavailable`, only the rechecked local
inventory is usable. `observed_pairs=null` means the comparison could not
finish. Check `unavailable_side` and `reason`. Continue with the local
evidence and compare again at a later checkpoint with current snapshots.
An expired snapshot or revoked grant requires a fresh authorized request.

### Queries during preparation and refresh

Since dev.174, a ready project's status probe can wait up to 500 ms
when other projects occupy all execution slots. A busy reader on the same
project or a reader still preparing returns its status immediately.

When `shin_status` reports `state=preparing`, submit the useful `shin_query`.
`query_available=true` explicitly permits that call while `local_ready=false`.
`project_state=qualified` and `reader_state=warming` mean the verified context
is being opened by a reader. In the current source, `reader_state=standby`
means the project is qualified and a useful query can request a reader.
If the query returns `reader-capacity`, its wait for a free reader slot expired.
The project is still qualified. Continue with authorized direct sources and
try a fresh query at a later checkpoint.
`project_state=refreshing` and
`reader_state=waiting-for-qualification` mean background qualification is pending.
The query can spend up to 20 seconds waiting for readiness, including time
in the adapter queue. Search and response delivery take additional time.
There is no need to sleep or poll. Clients that supply a progress token can
display elapsed-time notifications; cancellation releases the pending request.
A pending status has no snapshot or source evidence. After the query deadline or
a real policy/permission blocker, direct-source work remains available.

When several projects are involved, send one focused `shin_query` per
project on the same connection. Up to four can be outstanding. A ready
project can answer while other readers open. Match responses by request
ID and keep each project's `mcp_snapshot` with its own result. For a
follow-up, include the original `request_trace.request_id` as
`parent_request_id`. See [parallel MCP searches](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/cli.md#parallel-mcp-searches).

After a background timeout, `shin_status` can return `state=preparing`,
`reason_code=refresh-timeout` and `query_available=true`. The same recovery
applies to `source-discovery-timeout`, `resident-preparation-timeout`
and a temporarily occupied search cache (`source-cache-busy`) when the
service reports `query_available=true`. Submit one useful
`shin_query`. It can wait for verification within the usual 20-second budget.
The status check reserves no capacity. Only one query per affected project
can wait for recovery. If the slot is occupied or the query cannot finish
waiting, continue with authorized direct sources and try again at a later
work checkpoint. Avoid polling, reconnecting the project or changing its
exclusions to clear the timeout.

During an ordinary refresh, `verified_source_selection=true` and
`query_scope=verified-unchanged-sources` mean an existing reader can answer
`shin_query` with unchanged source excerpts while Shin indexes other files.
A fresh kit rebuilds the index first. Without a qualified reader, the same
query can wait for preparation but cannot return excerpts from the old kit.
Look for `state=refreshing`, `retrieval_ready=true` and
`source_coverage.reason=project-updating`. Only the returned source text is
verified. New or changed files, document conclusions and relationships may be
missing. An absent match cannot rule out a definition or caller.

**Since dev.180.** For a symbol such as `calculateTotal`, a changed
example no longer has to delay a verified declaration. If
`source_coverage.changed_candidates_omitted` is present, it counts distinct
matching files left out because their contents changed. Use the returned
snapshot to read the definition. Ask again after publication for other
matches or dependencies. An explicit file request still requires that file.

For a question such as `Where is calculateTotal defined?`, the reply may
instead have `query_scope=verified-edited-source`. Shin checked a declaration
in an already indexed file against the current edit. Only that file is
available through its temporary snapshot. The result cannot establish
project-wide uniqueness, callers or impact. Query again if it expires.

During a large refactor, include the exact project-relative path if known,
for example `Where is calculateTotal defined in src/cart.ts?`. Shin can
verify that edited file even when other files were added or removed.
The path must have been indexed before the edit and must still be eligible.
A new file, an ambiguous definition or a project-wide question can require
the new index. If the wait ends with `project-updating`, continue with
authorized local sources and return to Shin for callers after publication.

Use `shin_read` with an explicit path and the returned snapshot for a file or
range. In a multi-project connection, keep the same project and use its
`mcp_snapshot`. The old token expires when the replacement is published.
If a selected file has changed, the same call can wait for the new reader
within its original deadline. A query or path read interrupted by reader
replacement can retry once within that budget. Shin still checks the snapshot
on every read. Query again after a snapshot mismatch. Inspection, record
reads and checkpoint writes require normal readiness.

### Search language and coverage

English is the working language for agent questions, project guidance and
Shin documentation. Monitor and terminal language settings affect only the
interface. Existing projects can keep their documents in any language.
Shin matches Unicode text and identifiers directly. It does not translate
documents or expand translated keywords.

Use “Where is saveEntry defined?” to find an implementation. “Who calls
saveEntry?” looks for callers. “What does saveEntry call?” follows direct
calls from a named owner. “Where is saveEntry passed as a callback?” looks
for uses as a value. These are examples, not required commands. Negative or
ambiguous questions may need direct inspection. A search cannot prove absence.

You can also describe the behavior in English, for example “Find the code
that removes duplicate parcels.” Shin can match related terms such as
`remove` and `erase` when other words in the code support the match. Include
a familiar domain term if possible. Use the exact identifier or path when
you already know it. No project-specific synonym list is required.

An implementation question can also use wording from a project guide, a
comment or a test description. A `referenced-definition` is a definition
found by following a name in that text. A `documented-key` shows where a
quoted field or diagnostic is used in code. Check the excerpt for the
behavior you need. These labels do not establish a call relationship.

When a test or example ranks first, Shin can also show the implementation
it calls. Look for a related `syntax-declaration` and its `source-call`
site. This requires one distinct resolved cross-file target in the leading
excerpt and room in the response. If several functions could be involved,
inspect the calls before choosing one.

For a question such as “Where are invoice rows compared?”, look for an
`implementation-window` in the source results. A verified
`implementation-continuation` can show the next lines of the same function.
A separate `implementation-detail` highlights another matching operation in
the same file. It may be in a different function. These excerpts have exact
byte ranges for `shin_read`. Check the ranges before assuming you have seen
the entire function.

For questions about several operations, an `operation-window` highlights
matching declarations or calls. A `related-operation-window` highlights a
matching excerpt inside a large imported file. Only the import is resolved
in that case. Verify which function is actually called before relying on it.

If you know the type and method, include both in your question. For example,
ask `Where does WeatherStation.measure read altitude?` Shin can show the
operation inside a long method and a second excerpt with relevant call
arguments. Check `target_symbol` and the source range when the method header
falls outside the excerpt.

Managed projects discover eligible text recursively,
including extensionless files and unfamiliar suffixes. Known formats can return
language-specific evidence. Other text uses bounded excerpts with source
locations. A lexical match in a stylesheet or template does not establish its
rendered behavior.

Query responses describe their search scope in `source_scope`. Check the
selection mode, limits and omissions when interpreting an empty result. Binary
files and excluded paths are outside the available evidence.
The managed reader's `project_files` reports counts for excluded entries,
oversized files and binary content. Directory exclusions count the directory
once. A skipped binary extension may also fall under the built-in exclusions.
See [project text and exclusions](local-kit.md#project-text-and-exclusions) for
project `.gitignore` files and the optional root `.shinignore`.

The current generator is `shin-generator-v32-compact-rows`. Each new kit
[rebuilds managed indexes](local-kit.md#core-transitions-and-index-rebuilds)
from approved project sources. Project settings, permissions, histories and
recovery notes remain intact. Standalone Core users run `build` explicitly.

Read a known file or search a known symbol directly. After discovery, use the
returned source locators or an ordinary local reader. If the evidence does not
cover the question, continue with direct sources and retain the limitation in the
handoff. Do not repeat broad queries to increase usage counts, or treat a missing
result as proof that a file does not exist. A valid fresh response proves its
source checks, not relevance, context consumption or task success.

## Context recovery

Codex, Claude Code, OpenCode, Command Code, Hermes and manually configured MCP clients receive
the same native server instructions and tool descriptions. Check the connected
server's advertised tools: an older kit or the historical Python plugin may not
offer `shin_checkpoint` / `shin_resume`. Current native macOS adapters resume
compatible package updates automatically. Reconnect when an older adapter or a
changed MCP contract requires it; newly edited client settings also need a reload.
Adding a project keeps its files intact; it does not insert client-specific rules
or chat identifiers into `AGENTS.md`.

A fresh focused query remains the normal way to recover project context. If a
useful handoff needs notes and the host permits the write, `shin_checkpoint`
saves compact progress outside the project. Keep its exact project, real chat
ID, caller task key, objective and returned revision in the host's handoff state.
After reconnect, resolve that exact root through the current catalog when
available; an old connection's selector or snapshot does not establish identity.
`shin_resume` reviews that binding against current code. An `ok` assessment can
still require review; `ready_without_review` requires both continuation readiness
and no outstanding review. Saved next steps do not authorize their execution.
Replacing notes requires the exact reviewed `expected_revision`.
If a checkpoint response is lost, use `shin_resume` to check what was saved
before attempting a replacement. A refusal with `execution_started=false`
means that attempt did not start. Never replay a write automatically.

When tools or the binding are unavailable, use a useful current-code query.
Missing notes do not require re-enrollment, another chat ID, settings changes or
manual index repair. There are no per-turn saves, artificial call quotas or
automatic compaction hooks. Model labels from client history stay separate from
models reported in individual calls. See the [session contract](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/machine/local-session-recovery-v1.json).
