# <img src="docs/images/shin-logo.png" align="absmiddle" width="48" height="48" alt="Shin logo"> Shin Context Engine

[![Preview build and tests](https://github.com/toseek-samurai/shin-context-engine/actions/workflows/ci.yml/badge.svg?branch=v2.0.5-dev.179)](https://github.com/toseek-samurai/shin-context-engine/actions/runs/52761460301)

**Local code and documentation context for coding agents.**

Shin indexes your project, watches for changes and gives your agent focused
source evidence through **MCP or a native CLI**. Use it to find unfamiliar code,
understand a contract or gather context across projects. Follow the result's
snapshot to inspect the matching source. One MCP connection accepts
[up to four searches](docs/cli.md#parallel-mcp-searches) across projects.
Two can run at once while two wait.

Local retrieval needs no account, model download, embedding service or cloud
inference API. Your coding agent keeps its own model and workflow.

**[Download preview 2.0.5-dev.179](https://github.com/toseek-samurai/shin-context-engine/releases/tag/v2.0.5-dev.179)** ·
[Release notes](docs/releases/v2.0.5-dev.179.md) · [Documentation](docs/README.md) ·
[Connect your agent](docs/native-client-setup.md)

<p align="center">
  <a href="docs/images/monitor-code-map.png"><img src="docs/images/monitor-code-map.png" width="900" alt="Shin project map with checkout selected and arrows to connected folders such as catalog, orders and payments"></a>
</p>

Storefront sample project · [File relationships](docs/images/README.md#file-relationships) ·
[Guided tour](docs/images/README.md#guided-tour) ·
[Full screenshot gallery](docs/images/README.md)

### Next preview in source

The [dev.180 candidate](docs/releases/v2.0.5-dev.180.md) helps agents find
the test behind a behavior, trace requests across projects and read from
ready projects while other readers warm up.

### What's new in dev.179

- **Explore a project in Monitor.** On macOS and Windows, open **Projects**,
  select a project and choose **Code graph**. Zoom into a folder or select
  a file to follow calls and imports. **Start tour** walks through the map.
- **Find a definition during a refactor.** Ask “Where is calculateTotal
  defined in src/cart.ts?” Shin can [verify the edited file](docs/native-client-setup.md#queries-during-preparation-and-refresh)
  while it indexes additions and removals elsewhere in the project.

> [!IMPORTANT]
> **Before upgrading to dev.171 or later**, review your project exclusions. Shin
> no longer detects credentials or masks lines. An authorized agent can
> receive any line in an included file. [Review what Shin indexes](docs/local-kit.md#project-text-and-exclusions).

## Get started on macOS

On **macOS 15+ with Apple Silicon**, install the versioned native kit:

```sh
curl -fsSL https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.179/install.sh | sh
open "$HOME/.local/opt/shin-local/Shin Monitor.app"
```

The installer downloads the binary kit, verifies SHA-256 and installs it for your
user without `sudo` or a compiler. You can [inspect the script and archive](docs/local-kit.md#download-a-preview-release)
first. This preview is ad-hoc signed and not notarized; macOS may require approval
on first launch.

| Platform / package | Start here | Updates |
| --- | --- | --- |
| macOS 15+ Apple Silicon | Native kit above: Monitor, CLI/TUI, MCP and local service | Review in Monitor or CLI/TUI; independent Updater shows progress |
| macOS 15+ Apple Silicon or Intel | [Homebrew source install](#install-with-homebrew) with Monitor, CLI/TUI and MCP | `brew upgrade` |
| Windows x64, local NTFS | [MSI or portable ZIP](docs/windows-desktop.md#download-a-preview), including Monitor, CLI, MCP and local service | MSI updates use Monitor and Windows Installer with UAC. Replace portable ZIPs manually. |
| Ubuntu 24.04 x86_64 / WSL2 | [Terminal archive or source build](docs/building.md#linux-and-wsl2-terminal-tools), including CLI/TUI, MCP and local service | Replace the archive or rebuild |

Windows TUI is not implemented. Linux has no native desktop host, OS service
installer or automatic package updater. See the [capability matrix](docs/README.md#capabilities-by-platform).

### Install with Homebrew

The project-owned tap builds the full macOS application, including Monitor:

```sh
brew install toseek-samurai/tap/shin-context-engine
shin-monitor
```

The full formula name lets Homebrew 6 and later trust just the Shin formula
during installation. [Homebrew tap trust](docs/homebrew.md#tap-trust).

The first source build can take several minutes. The tap updates automatically
after Apple Silicon and Intel checks pass, so it can lag native downloads.
**Code graph** requires dev.179 or later.
Use [`brew upgrade`](docs/homebrew.md#upgrade) to update an installed copy.
[Homebrew setup and lifecycle](docs/homebrew.md) ·
[Switch to Monitor updates on Apple Silicon](docs/homebrew.md#switch-to-updates-from-monitor).

## Connect your project and agent

1. **Choose a folder** in **Set up Shin…** on first launch or **Projects → Add project…**
   later. Monitor shows preparation stages and elapsed time.
2. **Choose discovered agents.** Review the configuration changes, then apply
   them. Shin preserves their other settings and shows access for each agent.
3. **Verify access.** Reload the Shin MCP connection after first setup.
   Ask your agent to list its Shin projects and locate a definition in the new
   folder. An existing live connection picks up later grants on its next
   `shin_projects` call.

To connect another agent, select a folder in **Projects** and open
**Project settings → Agent access**.
[Connect Claude Code](docs/native-client-setup.md#claude-code) in Monitor. The
same screen can install the optional `shin-context` skill.

For terminal setup after a native macOS installation:

```sh
export PATH="$HOME/.local/bin:$PATH"
cd /path/to/your/project
shin-ce init
shin-ce status --text
shin-ce query "Where are requests validated?"
```

`init` registers the folder and normally starts the local service. Connect your
agents with the [reviewed CLI setup](docs/native-client-setup.md#connect-from-the-cli).
Registration and agent access are separate steps. The `PATH` change above lasts
for this terminal session; installation leaves shell startup files unchanged.

Shin discovers eligible text throughout the folder, including files
with unfamiliar names or extensions. It follows the folder’s `.gitignore` rules
and watches additions, edits, moves and removals. An optional root `.shinignore`
can hide more paths or include a specific Git-ignored file. Setup requires no
project profile, adoption marker or evaluation cases. A new kit rebuilds
previously registered folders under these rules and keeps their
agent access and history. Indexes live in the private data home.

Keep sensitive files outside the selected tree or exclude them with a
root `.shinignore`. Keep credentials out of checkpoints and execution reports.

If a running MCP client reports `mcp-protocol-changed` after an upgrade,
[reconnect Shin once](docs/native-client-setup.md#after-an-upgrade) and repeat the query.

During a refresh, **Verified files** means Shin can return partial results.
An agent can read a verified edit with the temporary snapshot for that file.
[Query again after indexing](docs/native-client-setup.md#queries-during-preparation-and-refresh)
to check callers, newly added files and project-wide impact.

[Setup, startup and recovery](docs/local-kit.md) · [Inspect and read evidence](docs/cli.md#inspect-evidence).

### Before a refactor

Agents ask Shin questions in English and keep exact names, paths and error
messages in the original language. You can chat with your agent in any language.

| Ask Shin | What to check |
| --- | --- |
| “Where is ItemGrid used?” | Compare JSX usage lines with the examples shown. If two of five are visible, [list all five locations](docs/native-client-setup.md#find-jsx-usages). |
| “Who calls saveEntry in src/orders.ts?” | Scope the lookup to one declaration. [Follow incoming calls](docs/native-client-setup.md#review-change-impact) to see which code may be affected. |
| “Where is saveEntry passed as a callback?” | Find code that passes the function to another API. Check the receiving code to see when it runs. |

[Trace a call between two functions](docs/cli.md#follow-a-path-between-two-functions)
or [inspect exports, a symbol or a change](docs/cli.md#inspect-exports-a-symbol-or-a-change)
when planning a refactor. You can also [compare contracts across projects](docs/native-client-setup.md#compare-contracts-across-projects)
to match HTTP routes, messaging destinations and SQL references.

If a result lists a SOURCE number without its text, your agent can
[read up to four fragments by number](docs/cli.md#read-numbered-fragments)
in one MCP call. Check the source lines before editing. Shin distinguishes
text matches from static references. Dynamic dispatch and runtime behavior
still need verification.

## See your project's state

Monitor has a multilingual interface in the dark **Sand** theme. On macOS,
open it from the menu bar. Windows offers a quick panel in the notification
area and a full desktop window.

<p align="center">
  <a href="docs/images/monitor-overview.png"><img src="docs/images/monitor-overview.png" width="371" align="top" alt="Shin Monitor on macOS showing service status, memory, requests and mean search time over the last hour"></a> &ensp;
  <a href="docs/images/monitor-project.png"><img src="docs/images/monitor-project.png" width="373" align="top" alt="Project analytics showing the last 24 search times, errors and which agents have access"></a>
</p>

macOS Monitor with sample data · [Windows](docs/images/README.md#windows-monitor) · [Terminal](#also-in-your-terminal)

- **Overview** shows service status and charts for memory, requests and
  search time. Select a period to inspect the last hour, day or week.
- **Projects** shows the folder count in the tab. An amber dot flags a notice
  or a problem. Select a folder to see readiness, search history and agent access. Open
  **Project settings** to manage exclusions, inspect storage or disconnect the folder.
- **Code graph** opens a separate window for projects with full coverage.
  [Follow a link to its source line](docs/images/README.md#file-relationships)
  or present the project with **Start tour**.
- **Journal** lists up to 48 recent calls and client events. Select a row to
  inspect its session and outcome. [What is recorded](docs/cli.md#sessions-and-optional-recovery-notes).
- **Settings** groups language, compact view, startup, storage and history recording. On
  native macOS it also lets you [review and remove the kit or its data](docs/local-kit.md#remove-shin-from-monitor).
- **About Shin** shows the installed version, service and Core versions, release notes and licenses.
  Check for updates here or open **Last update** to review the previous installation.
  An up arrow on the macOS menu bar icon marks an available update.

Preparation, partial coverage and search quality have separate explanations.
A search warning can coexist with available verified context; a safety or
freshness failure can block retrieval. The project view explains the next step.
[Availability, coverage and quality](GLOSSARY.md).

<details>
<summary>See the macOS Journal and Windows About page</summary>

<p align="center">
  <a href="docs/images/monitor-sessions.png"><img src="docs/images/monitor-sessions.png" width="370" align="top" alt="macOS Journal showing calls by time, project, agent, duration and outcome"></a> &ensp;
  <a href="docs/images/monitor-windows-about.png"><img src="docs/images/monitor-windows-about.png" width="370" align="top" alt="Windows About Shin with update check, previous installation result and component versions"></a>
</p>

[Settings and updates](docs/images/README.md#settings-and-updates) · [Windows setup](docs/windows-desktop.md)

</details>

## Also in your terminal

```sh
shin-ce stats
```

<img src="docs/images/tui-overview.svg" width="864" alt="Sand terminal monitor with a line graph, project availability and distinct coverage states">

The macOS/Linux terminal monitor uses the same project-state and timing
calculations. Navigate **Overview**, **Projects**, **Activity** and **Settings**
with Tab or 1–4. Press `?` for help and `l` to change the interface language.
For native macOS updates in the terminal, press `u` to open **Settings → Updates**.

[Terminal screen gallery](docs/tui.md) · [CLI guide](docs/cli.md).
These native FTXUI captures also use synthetic data; terminal fonts and colors vary.

## Learn more

Retrieval runs locally. Configuring a coding agent may send retrieved context to
that agent's chosen model provider. Shin is a context tool; your agent owns task
execution and conversation memory.

Core and Observer are versioned independently. Read the [Core version file](VERSION)
(`VERSION`), [Observer version](observer/VERSION) and
[product manifest](docs/machine/shin-context-engine.manifest.json) for source identities.
Source builds and published packages can differ.
[Architecture](docs/architecture.md) · [Domain glossary](GLOSSARY.md) ·
[Build from source](docs/building.md) · [Machine-readable contracts](docs/machine/README.md).

[Contribute](CONTRIBUTING.md) · [Report a bug or suggest a feature](https://github.com/toseek-samurai/shin-context-engine/issues/new/choose).
Licensed under [Apache-2.0](LICENSE). [Third-party notices](THIRD_PARTY.md) ·
[Private security reporting](SECURITY.md).

<p align="center">
  <a href="docs/local-kit.md"><img src="docs/images/platform-macos.svg" width="230" height="56" alt="macOS 15+ Apple Silicon — preview binary kit"></a>
  <a href="docs/building.md#linux-and-wsl2-terminal-tools"><img src="docs/images/platform-linux.svg" width="230" height="56" alt="Linux and WSL2 — terminal preview and source builds"></a>
  <a href="docs/windows-desktop.md"><img src="docs/images/platform-windows.svg" width="230" height="56" alt="Windows x64 — ZIP/MSI desktop preview"></a>
</p>
