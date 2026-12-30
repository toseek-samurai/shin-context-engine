# Homebrew installation

The [Homebrew tap](https://github.com/toseek-samurai/homebrew-tap) automatically
selects a published source preview and checks it on Apple Silicon and Intel.
The [formula workflow](https://github.com/toseek-samurai/homebrew-tap/actions/workflows/sync-preview.yml)
can finish later than the native release. Once the formula advances, run
[`brew upgrade`](#upgrade) to update an installed copy.
`brew info toseek-samurai/tap/shin-context-engine` shows the version Homebrew
offers. After installation, run `"$(brew --prefix shin-context-engine)/bin/shin-ce" --version`
to check the installed kit.

| Feature | First preview |
| --- | --- |
| [Page through JSX usages](cli.md#list-jsx-usages) | dev.157 |
| [Trace calls and callbacks](cli.md#trace-calls-and-callbacks) | dev.158 |
| [Check approved agent instructions on service startup](native-client-setup.md#managed-instruction-updates) | dev.159 |
| [Send four MCP searches on one connection](cli.md#parallel-mcp-searches) | dev.160 |
| [Read up to four numbered fragments in one MCP call](cli.md#read-numbered-fragments) | dev.167 |
| [Search during checkpoint and resume](cli.md#save-and-resume-a-task) | dev.169 |
| [Inspect exports, a symbol or a change](cli.md#inspect-exports-a-symbol-or-a-change) | dev.171 |
| [Explore the code graph and start a guided tour](images/README.md#code-graph) | dev.179 |

For [edited definitions during refresh](native-client-setup.md#queries-during-preparation-and-refresh)
and [cross-project contract comparisons](native-client-setup.md#compare-contracts-across-projects)
on macOS, look for dev.178 or later in `brew info`. For **Code graph**,
check that the installed kit is dev.179 or later. If the tap still offers
an earlier version, keep your installation and run [the upgrade](#upgrade)
once the new formula is available.

Before upgrading to dev.171 or later, check your [project exclusions](local-kit.md#project-text-and-exclusions).
Included source text reaches authorized agents without credential masking.
Keep sensitive values out of task notes and execution reports.

The project-owned tap distributes the complete macOS preview: Core, Observer,
CLI, MCP, usage collector, Sand TUI and Shin Monitor. It builds from the pinned
source release on your Mac. It needs Homebrew's build tools and
can take several minutes; no Python or Node runtime is required afterward.
The selected Apple toolchain must provide C++20 `std::jthread` and `std::stop_token`:
use Command Line Tools for Xcode 26 or newer, or a current full Xcode installation.
On macOS 15, apply current system updates if those tools are unavailable. The formula
checks this before compiling the engine and explains how to update an older toolchain.
If Homebrew requests full Xcode while older CLT are installed, updating the CLT to
version 26 or newer also satisfies the requirements. With older CLT and current
Xcode installed together, the formula selects the current Xcode SDK.
Local compilation needs no Apple Developer Program membership. The package
targets macOS 15 or newer. The tap supplies source archives and Homebrew can use
available bottles for dependencies. See the tap's [installation workflow](https://github.com/toseek-samurai/homebrew-tap/actions/workflows/tests.yml)
for the current Apple Silicon and Intel results.

## Install and start

```sh
brew install toseek-samurai/tap/shin-context-engine

cd /path/to/project
shin-ce init
shin-monitor
```

`shin-monitor` opens the tray application. `shin-ce stats` opens the terminal
monitor. Both interfaces are multilingual. Use Monitor's project setup
to select detected agents and connect them, or follow the
[CLI connection procedure](native-client-setup.md#connect-from-the-cli).
Existing agent settings are preserved by the native review/apply flow.
[Claude Code setup](native-client-setup.md#claude-code) is available with the
dev.135 formula or newer.

The installed commands are `shin-context`, `shin-ce`, `shin-observer`, `shin-mcp`,
`shin-usage` and `shin-monitor`. Keep the stable `opt` path in MCP settings
so a formula upgrade can switch packages without changing the connection path.

### Tap trust

Homebrew 6 and later require trust for formulae from third-party taps.
Installing with the full formula name above grants trust to the Shin
formula. If you already added the tap and a command reports that it is
untrusted, trust the formula and retry the command.

```sh
brew trust --formula toseek-samurai/tap/shin-context-engine
```

You can also trust the entire tap with `brew trust toseek-samurai/tap`.
Homebrew can then load every current and future formula, cask and external
command from that tap. [Homebrew tap trust guide](https://docs.brew.sh/Tap-Trust).

## Background service and login

`init` normally starts a session service. To have Homebrew manage background
startup at login, stop that session service first:

```sh
shin-ce service-stop
brew services start toseek-samurai/tap/shin-context-engine
```

This starts the background service, not Monitor. Open Monitor with `shin-monitor`.
Monitor's native-kit login registration is unavailable for the Homebrew package;
it would bind a versioned application path. No login item is added by installation.

## Upgrade

```sh
brew upgrade
```

To upgrade just Shin, use `brew upgrade toseek-samurai/tap/shin-context-engine`.
Homebrew removes older formula versions after a successful upgrade by default.
If you disabled automatic cleanup, run
`brew cleanup toseek-samurai/tap/shin-context-engine` to reclaim them.

Starting with dev.150, the running Shin service verifies the newly selected
package and switches to it automatically. This applies to session startup and
`brew services` startup.
The service resumes with its existing projects, agent grants, settings and
history. A new kit rebuilds project indexes using the current sources,
`.gitignore` files and optional root `.shinignore` overrides.

With a dev.159 or newer keg, the selected service also checks previously
approved [Codex and Claude Code instructions](native-client-setup.md#managed-instruction-updates)
when it starts. A stopped service checks them on its next start.

For the first upgrade from an older service without automatic handoff, follow
the instructions for its startup mode.

- For a session service, run `shin-ce service-stop` before upgrading and
  `shin-ce service-start` afterward.
- For a login service, run
  `brew services restart toseek-samurai/tap/shin-context-engine` after upgrading.

Reopen any already running Monitor or TUI to load its new interface. Compatible
MCP clients follow the stable opt path. After an adapter change,
[reconnect Shin once](native-client-setup.md#after-an-upgrade) in running agents
to load the new MCP adapter.

Homebrew owns package files. Monitor explains the Homebrew command instead of
invoking the native Updater, and `shin-ce update-*`, native installation and
native login-service registration are refused. Shin checks source freshness and
publication authority before serving new evidence.

## Switch to updates from Monitor

With the dev.150 formula or later on Apple Silicon, right-click the Shin menu
bar icon and choose **Check for updates… → Switch to Monitor updates…**.
Starting with dev.164, **About Shin → Update with Homebrew** opens the same options.
Confirm the switch to a published native kit of the same or a newer version.
Monitor shows progress, transfers the existing data directory and reopens once
the native installation is ready. Your projects, access settings and history
stay in that directory.

Shin changes the executable in detected agent settings and settings files
previously recorded by Shin. The MCP arguments and project access remain as
configured. Reconnect an agent that still has the previous process open. For
settings stored at an undiscovered custom path, use the Homebrew Monitor's
agent connection screen to select that file before starting the switch.

Select **Remove the Homebrew package after a successful transfer** to include
removal. You can also remove the formula after the switch using the command in
Monitor's result. The native CLI is installed in `~/.local/bin`. If the transfer
is interrupted, open the Homebrew Monitor again and choose **Switch to Monitor
updates…** to finish or recover it.

After switching, use the [native kit's removal options](local-kit.md#remove-shin-from-monitor)
to choose whether to keep local data and Shin MCP settings.

## Remove

Quit Monitor and stop the background service, then remove the package:

```sh
brew services stop toseek-samurai/tap/shin-context-engine
brew uninstall toseek-samurai/tap/shin-context-engine
```

For a session service, use `shin-ce service-stop` before removal instead.
Uninstalling the package preserves project sources, AI client settings and the
private data home (`~/.shin-ce` by default). Remove individual projects through
Shin before uninstalling if you also want their connections detached. Package
removal is not an instruction to delete source files or retained history.

## Existing native kit

The [native kit](local-kit.md) and the Homebrew package have different owners and
update procedures. Installing the formula does not adopt, replace or migrate an
existing native kit. Do not let two installations manage the same data home or
canonical indexes. Shell `PATH` may still select an existing `~/.local/bin/shin-ce`;
`"$(brew --prefix shin-context-engine)/bin/shin-ce" --version` identifies the brew
package explicitly. A migration of an existing working kit needs a separately
reviewed handover, preserving its bindings, history and publication grants.

## Tap maintenance

The [tap repository](https://github.com/toseek-samurai/homebrew-tap) owns the
formula and its install tests. Its **Update preview formula** workflow is
scheduled hourly and can run manually from main with an optional preview tag. It
selects a published preview with its complete macOS qualification receipt, verifies
the source commit, and derives the source checksum and dependency pins from that
tag. Both Apple Silicon and Intel installation checks must pass before its own
`GITHUB_TOKEN` advances the formula. Normal preview releases need no manual
formula edits or additional personal token. A successful scheduled run can
leave the formula unchanged if the macOS receipt was still pending. The next
run checks again. Look for both installation jobs and a successful formula
update in the [workflow history](https://github.com/toseek-samurai/homebrew-tap/actions/workflows/sync-preview.yml).

Automation changes receive lightweight guard checks. The macOS lifecycle
matrix runs only for a new candidate. Documentation or tooling edits alone
leave the existing formula in place.

On macOS, run `python3 -B tools/check_homebrew_upgrade.py` from the repository
root to check automatic cleanup of old kegs. The check uses a disposable
Homebrew prefix and copies the local API cache when available. It waits for its
command processes to exit before removing temporary files, including after a
timeout or cancellation. If exit cannot be confirmed, it keeps the directory.

Publish a recipe only for a completed qualified release, pin the source archive
and dependency resources with SHA-256, and check install, query, MCP, EN/RU
terminal startup, upgrade/reinstall and uninstall. Changed toolchain requirements
or a new dependency declaration layout still need maintainer review.
Do not run a native installer from formula hooks, start services or edit client
settings during installation, fetch dependencies from moving branches, or
silently change project approval policy during `brew upgrade`.

Keep the `shin_re2` and `shin_abseil` source tags and SHA-256 pins aligned with
[Regex.cmake](../shared/cmake/Regex.cmake). The
formula stages them before offline CMake configuration. `brew test` checks
that both licenses ship with the package.

For a release containing the libuv coordinator, also stage `shin_libuv` from
[Coordinator.cmake](../shared/cmake/Coordinator.cmake) with its exact tag and hash
before offline configuration. Retain both `LICENSE` and `LICENSE-extra` in
`share/shin-observer/licenses/libuv/`; update the published formula only after
that release has passed its package gates.

SQLite is built from the pinned amalgamation in
[SQLite.cmake](../shared/cmake/SQLite.cmake), staged as `shin_sqlite`. Synchronization
verifies the official archive against that source's SHA3-256 pin before deriving
the SHA-256 used by Homebrew. The formula needs no system SQLite dependency.
The retired Server's `shin_httplib` resource is removed when preparing the new recipe;
unrecognized maintained resources still require review.
