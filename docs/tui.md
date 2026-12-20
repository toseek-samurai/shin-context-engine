# Sand terminal monitor

`shin-ce stats` brings project states and timing calculations to an interactive
terminal with the original dark Sand palette. Desktop Monitor has its own compact
layout; terminal appearance and keyboard controls stay independent. Use the
[native kit](local-kit.md#download-a-preview-release) on macOS or the
[terminal archive or source build](building.md#linux-and-wsl2-terminal-tools)
on Linux/WSL2.
Homebrew also includes the complete TUI. Native Windows does not implement
`shin-ce stats`; WSL2 uses the Linux build.

The four-section layout shown below is included in preview dev.66 and later.
Use `1`–`4` or Tab / Shift-Tab for Overview, Projects, Activity
and Settings. Left/Right or `[` / `]` selects a page in Activity or Settings; each
section remembers its last page. Changing a page cancels pending update
confirmation, while an installation already in progress continues.

These screenshots show the multilingual FTXUI interface in the dev.164 preview build.
Projects, paths, activity, timings and update offers are synthetic. Your
terminal controls the font and available colors.

[Keyboard controls and usage](cli.md#interactive-terminal-monitor) ·
[Capture sources and reproduction](images/README.md#terminal-views)

## Navigation

The terminal uses four-section navigation across Overview, Projects, Activity and Settings.

| Section | Pages |
| --- | --- |
| Overview | Project readiness and graphs |
| Projects | Project list and details |
| Activity | Response time, Agents, Journal |
| Settings | General, Storage, Updates |

Press `1`–`4`, Tab or Shift-Tab to switch sections. Within Activity and
Settings, use the left and right arrows or `[` and `]` to switch pages.
Press `l` to change languages without restarting.

## Overview

Memory, active queries and search p50 stay visible above a line graph and the
project table. The readiness summary separates usable projects from those needing
review. Counters are passive; choose a labeled chart control or press `g`; `h` cycles Live, one hour and 24 hours.
Missing observations remain gaps rather than becoming zero.

The graph improvements shown here are included in dev.49 and later. The chart footer
shows the last measured value and the number of visible measurements. Live covers
the last 60 seconds (or the elapsed uptime just after startup); retained views
show local start/end times. A lone measurement has a visible point marker.
Hourly memory observations remain separate points because those buckets cannot
identify service restarts. They are not joined into a continuous curve.

Large service status replies prioritize live samples and recent requests.
Since dev.141, the one-hour and 24-hour views fetch saved chart measurements
separately when the service status response shortens their history.

![Overview with memory graph and independent search and coverage states](images/tui-overview.svg)

## Projects

Availability and source coverage have separate columns. A project can be
searchable with partial coverage. In dev.164, `ready` includes readers
that load on demand. The dev.163 release labels those readers `standby`.
A `!` in the Search column flags a search or documentation warning.
Use arrows or `j`/`k` to select a row, then Enter to see the reason.

![Compact project list with warnings on ready projects and a separate coverage column](images/tui-projects.svg)

## Project details

Details show the cause, next step and reported source restrictions. This example
shows hidden lines in one synthetic file. Surrounding lines remain searchable.

![Partial-coverage detail with hidden lines, a reason and the next step](images/tui-project.svg)

## Activity: response time

Search time, total service time and cold-reader preparation are shown separately.
`t` selects recent or retained measurements; `f` filters traffic. Diagnostic
requests stay identified, and missing attribution is not guessed.
The graph is explicitly labeled as live search time over the last 60 seconds;
the retained/recent selector applies to the timing summary below it. An idle
window says that no query timings are available for that minute.

![Timing with query counts, cold and warm reader measurements and phase means](images/tui-timing.svg)

## Settings: storage

Storage shows usage, the configured budget and project caches. It is inspected
when this tab opens or when `r` is pressed. Cleanup remains an explicit CLI
operation with a reviewed revision.

![Storage inventory with project sizes and external-cache policy](images/tui-storage.svg)

## Activity: agents

The Agents page reads the collector's normalized usage snapshot. Token counters
and model labels from client history are separate from attribution on individual
Shin requests. The example labels below are synthetic.

![Model usage with token totals, example models and unassigned sessions](images/tui-models.svg)

## Activity: journal

![Session activity grouped inside Activity](images/tui-journal.svg)

The Journal page groups MCP calls by session and shows explicit host context
markers when supplied. Its bounded recent-event window is separate from agent
token history. Missing session or model labels remain unknown; see the
[recording boundaries](cli.md#sessions-and-optional-recovery-notes-dev45).

## Settings: general and language

![General settings with a labeled language action](images/tui-settings.svg)

General contains the language control and connection guidance. Press `l` to change
the display language for this session. Use `--language auto` at startup to
follow the terminal locale.

![The same overview rendered in Russian](images/tui-overview-ru.svg)

[General settings in Russian](images/tui-settings-ru.svg).

## Settings: updates

Open Settings / Updates or press `u`. On macOS, `r` checks for a complete release and shows
the version and release-notes URL. `i` opens confirmation; `y` installs and
`n` or Esc cancels. Opening the view and pressing Enter never install anything.

![Native update review with explicit installation action](images/tui-updates.svg)

Installation uses the same native verification and recovery path as Monitor.
The full plan, actual byte percentages, completed-project counts and stage elapsed
time remain visible. Quitting becomes available after installation settles;
`v` shows the saved result and `a` acknowledges it only when native status permits.
After success, restart the TUI. Current native macOS MCP adapters resume compatible
updates automatically; reconnect an older adapter or a changed contract when
requested. Homebrew builds show
`brew upgrade` guidance and do not invoke the native Updater. Linux has no
automatic installer: replace its terminal archive or rebuild the source tools,
then restart the service and clients.
Its generic Updates guidance links to Releases but does not install a Linux kit.

![Native update progress with measured download percentage](images/tui-update-progress.svg)

## Compact terminals

At 80×24 cells, the dashboard retains the main metrics, line graph and project
states. Extra width adds the observer column. The minimum is 60×12 cells;
noninteractive sessions can use text or JSON status instead.

![Compact 80 by 24 terminal overview](images/tui-compact.svg)

## Disconnected service

When the service becomes unavailable, the last received observations remain
visible and are marked stale. The TUI reconnects automatically; it does not start
another service or change project enrollment.

![Disconnected view with stale retained observations](images/tui-offline.svg)
