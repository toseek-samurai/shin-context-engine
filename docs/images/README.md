# UI screenshots

[Code graph](#code-graph) · [macOS](#macos-monitor) · [Windows](#windows-monitor) · [Settings and updates](#settings-and-updates) ·
[Terminal](#terminal-views) · [Reproduce the captures](#reproduce-the-captures)

The code graph and project analytics screenshots show
[dev.179](../releases/v2.0.5-dev.179.md). Overview and the project list show
[dev.167](../releases/v2.0.5-dev.167.md). The other desktop screenshots
show the [dev.164 preview](../releases/v2.0.5-dev.164.md). The terminal views
were captured from the [dev.171 source](../releases/v2.0.5-dev.171.md).
For current downloads, see
[the latest preview](../README.md#current-preview). All projects, paths, requests, measurements
and update offers are synthetic.

## Code graph

Open **Projects**, select a project with full coverage and choose **Code graph**.
The graph opens in its own resizable window on macOS and Windows.

### Project map

Select a group to see how it connects to other parts of the project.
Here, `checkout` has 94 outgoing links to `catalog` and 9 incoming links
from `ui`. Zoom into a folder to preview its contents. Double-click to
enter it and use **Back** to restore the previous view.

[![Storefront project map with checkout selected and a list of connected groups](monitor-code-map.png)](monitor-code-map.png)

### File relationships

Open `checkout.ts` to see callers on the left and outgoing references on the
right. The selected link shows the call to `totalFor` on line 24. Use
**Next site** to inspect the second link to `pricing.ts` or **Focus here**
to explore that file. The graph shows static references. Runtime behavior
still needs verification.

[![Incoming calls and a callback to checkout.ts, with a source preview for the outgoing call to pricing.ts](monitor-code-graph.png)](monitor-code-graph.png)

### Guided tour

Choose **Start tour** to present the map and a selected folder. This Windows
capture shows the tour paused inside `checkout`. Press **Space** to continue,
**Right** to advance or **Esc** to return to the map. Names and counts
stay visible during the tour. Source previews stay closed.

[![Windows tour paused on the cart group inside checkout, with discounts and review connected](monitor-windows-code-tour.png)](monitor-windows-code-tour.png)

| View | macOS | Windows |
| --- | --- | --- |
| Project map | [EN](monitor-code-map.png) · [RU](monitor-code-map-ru.png) | [EN](monitor-windows-code-map.png) |
| File relationships | [EN](monitor-code-graph.png) · [RU](monitor-code-graph-ru.png) | [EN](monitor-windows-code-graph.png) |
| Guided tour | [EN](monitor-code-tour.png) · [RU](monitor-code-tour-ru.png) | [EN](monitor-windows-code-tour.png) |

[Graph controls and availability](../README.md#code-graph) · [Scope and limits](../architecture.md#monitor-code-graph)

## macOS Monitor

Open **Overview** to check the service and compare memory, requests and mean
search time over the same period. The **Projects** tab shows the folder count.
An amber dot flags a notice or a problem. Select a project to see its recent searches and agent access. The
project chart places searches in order, so a quiet project can still show
useful history after a restart.

<p align="center">
  <a href="monitor-overview.png"><img src="monitor-overview.png" width="371" align="top" alt="macOS Overview with three time series and a break where memory samples are missing"></a> &ensp;
  <a href="monitor-project.png"><img src="monitor-project.png" width="373" align="top" alt="Selected project with search totals, a response time curve and agent access"></a>
</p>

**Projects** shows which folders can answer a query. Both warm and on-demand
readers appear as **Ready**. Open **Journal** to inspect a call, its client,
duration and outcome. The journal shows up to 48 events.

<p align="center">
  <a href="monitor-projects.png"><img src="monitor-projects.png" width="370" align="top" alt="Projects with ready, preparing, partial coverage and recovery states"></a> &ensp;
  <a href="monitor-sessions.png"><img src="monitor-sessions.png" width="370" align="top" alt="Journal with synthetic searches, file reads and a host compaction event"></a>
</p>

| Screen | English | Russian |
| --- | --- | --- |
| Overview | [EN](monitor-overview.png) | [RU](monitor-overview-ru.png) |
| Projects | [EN](monitor-projects.png) | [RU](monitor-projects-ru.png) |
| Search history and agent access | [EN](monitor-project.png) | [RU](monitor-project-ru.png) |
| Project settings | [EN](monitor-project-settings.png) | [RU](monitor-project-settings-ru.png) |
| Search warning and next step | [EN](monitor-search-warning.png) | [RU](monitor-search-warning-ru.png) |
| Journal | [EN](monitor-sessions.png) | [RU](monitor-sessions-ru.png) |
| Response time | [EN](monitor-timing.png) | [RU](monitor-timing-ru.png) |

## Windows Monitor

The notification-area icon opens a quick panel. Choose **Open Monitor** for
the resizable desktop window. These images show its content at 100% scaling.
The Windows project card was captured without a live service connection,
so **Code graph** appears disabled in that image. The [graph views](#code-graph)
use a separate sample project.
See [Windows setup and navigation](../windows-desktop.md#windows-quick-status-and-desktop-monitor).

<p align="center">
  <a href="monitor-windows-overview.png"><img src="monitor-windows-overview.png" width="370" align="top" alt="Windows Overview with service memory and query charts"></a> &ensp;
  <a href="monitor-windows-project.png"><img src="monitor-windows-project.png" width="370" align="top" alt="Windows project analytics with recent response times and access for Codex and Claude Code"></a>
</p>

| Screen | English | Russian |
| --- | --- | --- |
| Overview | [EN](monitor-windows-overview.png) | [RU](monitor-windows-overview-ru.png) |
| Projects | [EN](monitor-windows-projects.png) | [RU](monitor-windows-projects-ru.png) |
| Project analytics | [EN](monitor-windows-project.png) | [RU](monitor-windows-project-ru.png) |

## Settings and updates

**Settings** groups language and compact view under **Appearance**. Choose a
row under **System settings** to change startup, inspect storage or manage
recording. The native macOS kit also offers [removal](../local-kit.md#remove-shin-from-monitor).

<p align="center">
  <a href="monitor-settings.png"><img src="monitor-settings.png" width="370" align="top" alt="Settings on macOS with language, compact view, system controls and Remove Shin"></a> &ensp;
  <a href="monitor-windows-settings.png"><img src="monitor-windows-settings.png" width="370" align="top" alt="Windows Settings with a shortcut to startup apps, storage and history recording"></a>
</p>

Open **About Shin** to check for updates, copy component versions or review
the last installation. A dot beside **About Shin** marks a newer version.
The example offer below uses a fictional version. Checking for updates never
starts an installation.

<p align="center">
  <a href="monitor-about.png"><img src="monitor-about.png" width="370" align="top" alt="About Shin on macOS with Check for updates, release notes and build information"></a> &ensp;
  <a href="monitor-windows-update.png"><img src="monitor-windows-update.png" width="370" align="top" alt="About Shin on Windows with an example update available for review and a successful previous installation"></a>
</p>

| Screen | macOS | Windows |
| --- | --- | --- |
| Settings | [EN](monitor-settings.png) · [RU](monitor-settings-ru.png) | [EN](monitor-windows-settings.png) · [RU](monitor-windows-settings-ru.png) |
| About Shin | [EN](monitor-about.png) · [RU](monitor-about-ru.png) | [EN](monitor-windows-about.png) · [RU](monitor-windows-about-ru.png) |
| Update available | [EN](monitor-update.png) · [RU](monitor-update-ru.png) | [EN](monitor-windows-update.png) · [RU](monitor-windows-update-ru.png) |

The next step depends on the package. See [native macOS updates](../local-kit.md#release-offers-in-monitor),
[Homebrew](../homebrew.md#upgrade) or [Windows Installer](../windows-desktop.md#windows-monitor-update-screen).

## Terminal views

Run `shin-ce stats` on macOS, Linux or WSL2. Switch between **Overview**,
**Projects**, **Activity** and **Settings** with `1`–`4`. Press `u` for
**Settings → Updates**. The [terminal gallery](../tui.md) includes project
details, request timing, token usage, storage, offline state and update progress.

[![Compact terminal Overview at 80 columns and 24 rows](tui-compact.svg)](../tui.md)

[Full Overview](tui-overview.svg) · [Russian Overview](tui-overview-ru.svg) ·
[Russian Settings](tui-settings-ru.svg)

## Reproduce the captures

Use disposable directories and the same checkout for all three builds.
The desktop files are the original PNGs from the native render tests.
Use the English filename below and add `-ru` before `.png` for Russian.
Keep only the selected images in this directory. The tests exercise the UI
with sample data and leave live projects, client history and installations alone.

### macOS capture

Build the [macOS Observer with Monitor and testing enabled](../local-kit.md#build-the-package).
The ImGui/Metal scenarios live in [layout_test.inc](../../observer/tray/layout_test.inc).
Metal must be available. The panel is 520 logical points wide and fits its
content up to 680 points in height. The graph window is 1140 × 740 points.
Both render at 2×.

```sh
out="$(mktemp -d)"
for lang in en ru; do
  TZ=UTC /tmp/shin-observer-kit/tray/shin-tray-layout-tests \
    "$out/$lang" -ShinHome /shin-monitor-test-home "$lang" fit
done
```

| Image | Output in each language directory |
| --- | --- |
| `monitor-overview.png` | `overview-520x680-fit.png` |
| `monitor-projects.png` | `project-states-520x680-fit.png` |
| `monitor-project.png` | `project-analytics-520x680-fit.png` |
| `monitor-code-map.png` | `code-map-1140x740-fit.png` |
| `monitor-code-graph.png` | `code-graph-1140x740-fit.png` |
| `monitor-code-tour.png` | `code-tour-1140x740-fit.png` |
| `monitor-project-settings.png` | `project-settings-520x680-fit.png` |
| `monitor-search-warning.png` | `search-warning-520x680-fit.png` |
| `monitor-sessions.png` | `sessions-520x680-fit.png` |
| `monitor-timing.png` | `timing-retained-520x680-fit.png` |
| `monitor-settings.png` | `settings-520x680-fit.png` |
| `monitor-about.png` | `about-520x680-fit.png` |
| `monitor-update.png` | `update-520x680-fit.png` |

### Windows capture

From the [Windows desktop build](../windows-desktop.md), run the command below
in the folder containing `shin-tray.exe` in a signed-in, unelevated Windows
session. The `documentation_main_views` fixture in
[windows_main.cpp](../../observer/tray/windows_main.cpp) renders 520 px wide
frames with Win32, DX11 and WARP. See the [Windows verification boundaries](../windows-desktop.md#package-publication-and-remaining-gates)
for the separate MSI checks.

```powershell
.\shin-tray.exe --render-test C:\path\to\disposable-captures
```

The dev.179 captures used `--render-headless-test` from the portable ZIP.
This runs the same Direct3D rendering scenarios without shell integration.
Replace `LANG` with `en` or `ru` for the panel images. The independent graph
fixture emits one English image per view.

| Image | Render output |
| --- | --- |
| `monitor-windows-overview.png` | `monitor-overview-LANG.png` |
| `monitor-windows-projects.png` | `monitor-projects-LANG.png` |
| `monitor-windows-project.png` | `monitor-project-analytics-LANG.png` |
| `monitor-windows-code-map.png` | `code-map.png` |
| `monitor-windows-code-graph.png` | `code-graph.png` |
| `monitor-windows-code-tour.png` | `code-tour.png` |
| `monitor-windows-settings.png` | `monitor-settings-LANG.png` |
| `monitor-windows-about.png` | `monitor-about-LANG.png` |
| `monitor-windows-update.png` | `monitor-update-LANG.png` |

### Terminal capture

The native FTXUI [render tests](../../observer/tui/sand_test.cpp) produce the
cell grids. The [exporter](../../observer/tui/capture.py) preserves the text,
colors, selection and font weight. Terminal fonts can change the appearance.
Run from the repository root with the macOS Observer build above.

```sh
out="$(mktemp -d)"
TZ=UTC /tmp/shin-observer-kit/shin-tui-render-tests "$out"
python3 -B observer/tui/capture.py --gallery "$out" docs/images
```

Keep raw JSON, plain text and ANSI captures outside the repository. Inspect
the exported SVGs before publishing. The update screens use a synthetic
offer and simulated download progress.

## Project logo

The [menu bar template](../../observer/tray/assets/README.md) is a separate
monochrome asset. The dashboard captures above omit the macOS menu bar.

`shin-logo.png` is the existing Shin project mark. PNG text metadata records
Shin Context Engine, Anton Petropavlovskiy and Apache-2.0. It contains no source
file paths or inherited EXIF/XMP metadata. The original pixel stream is preserved.

## Platform badges

`platform-macos.svg`, `platform-linux.svg` and `platform-windows.svg` are local,
project-authored vector badges for the README footer. Each links to the relevant
installation or build guide and distinguishes binary previews from source builds.
They contain no remote resources, scripts, screenshots or embedded fonts.

## Repository social preview

[`social-preview.png`](social-preview.png) is the 1280×640 Sand card intended for GitHub repository
link previews. It is project artwork, not an application screenshot or a
performance measurement. Its PNG metadata identifies Shin Context Engine,
Anton Petropavlovskiy and Apache-2.0; it contains no inherited EXIF or XMP.

The editable source is [`social-preview.svg`](social-preview.svg), which references the unchanged
`shin-logo.png` in this directory. It uses Avenir Next when available, with
Segoe UI and sans-serif fallbacks; fonts are not embedded or fetched remotely.
To regenerate, serve this directory locally, open the SVG in a browser and
export its exact 1280×640 canvas, excluding browser chrome and page margins.
Inspect the result and keep the PNG below GitHub's 1 MB upload limit.

Set the exported PNG in **Repository Settings → General → Social preview**.
The source image and GitHub's preview are independent: a Git commit alone does
not update the repository's Social preview setting.
