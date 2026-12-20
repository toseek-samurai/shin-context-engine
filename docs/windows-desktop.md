# Windows desktop preview

Windows support is an additional platform implementation of Shin. It uses the
same Core, profiles, generated-index contracts, Observer and MCP protocol as
macOS and Linux. It does not replace their implementations or qualification.

The development preview targets **Windows x64 on local NTFS**. Published
previews provide a portable ZIP and an MSI alongside the macOS kit. Hosted CI
qualifies the exact packages with its Windows smoke suite and headless rendering;
interactive desktop and installation lifecycle checks remain separate proof.

## Download a preview

Choose a Windows x64 package from [preview dev.163](https://github.com/toseek-samurai/shin-context-engine/releases/tag/v2.0.5-dev.163).

- [MSI for desktop installation](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.163/shin-desktop-2.0.5-dev.163-windows-AMD64.msi) · [SHA-256](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.163/shin-desktop-2.0.5-dev.163-windows-AMD64.msi.sha256)
- [Portable ZIP](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.163/shin-desktop-2.0.5-dev.163-windows-AMD64.zip) · [SHA-256](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.163/shin-desktop-2.0.5-dev.163-windows-AMD64.zip.sha256)

In PowerShell, compare `Get-FileHash -Algorithm SHA256 .\path\to\downloaded-package`
with the matching checksum before use. After upgrading,
[reconnect Shin](native-client-setup.md#after-an-upgrade) in each running agent.

Installation and new-project connection are separate steps. The MSI Finish action
prepares already enrolled projects and opens Monitor. In published previews, use
**Projects → Add project…** to add a new project. See [MCP client setup](native-client-setup.md)
for connection review and manual integrations.

## Current scope

| Area | Current Windows preview behavior |
| --- | --- |
| Core and retrieval | Shared indexing, source discovery and snapshot-bound reads. Hosted smoke checks cover a selected native subset of the Core suite. |
| Observer, CLI and MCP | Native processes and authenticated named pipes; project work runs with unelevated user tokens and explicit root authority. |
| Storage and workers | Owner-private ACLs, Windows file identities, atomic replacement and bounded Job Objects. UNC paths and reparse traversal are refused. |
| Monitor | Win32/DX11 tray host, multilingual Sand interface, Overview and Projects tabs, Journal, Settings and About in the footer, and per-monitor DPI awareness with matching logical input. |
| Setup and management | Reviewed agent connections, project actions, storage management and Windows Startup Apps access. |
| Usage | Automatic collection from readable supported Codex, OpenCode and Hermes history; missing sources remain visibly unavailable or partial. |
| Updates | Automatic or manual release checks; confirmed MSI download/verification, normal UAC, project preparation and retained results. |
| Terminal UI | `shin-ce stats` is not implemented on Windows. |

Runtime binaries do not require WSL, Bash, Python, Node or a model service.
Python and the native compiler are development/test dependencies. WSL builds
exercise Linux and do not substitute for native Windows tests. Mixed-monitor
moves and interactive accessibility remain separate visual checks. See the
[platform capability matrix](README.md#capabilities-by-platform).

### Windows quick status and desktop Monitor

Since dev.110, the Windows host has a notification-area quick status panel and
a full desktop Monitor.

- Click the notification icon for a short status panel with **Open Monitor** and
  **Check for updates…**. It anchors to the icon, stays inside the selected
  display's work area, and dismisses on an outside click or Escape. Its native
  buttons support Tab and Enter.
- **Open Monitor**, the Start-menu shortcut and an explicit executable launch
  open an ordinary desktop window. It has a Windows title bar, move/resize,
  minimize/maximize and taskbar/Alt+Tab presence. It remains open when focus moves
  to another application. Projects, history, settings and updates use this window.
- Closing the window hides Monitor to the notification area; **Quit Monitor**
  exits it. Neither action stops the independently managed Observer service.
  Escape returns from a detail page without closing the desktop window.
- Monitor remembers its normal position, size and maximized state. Reopening or
  switching pages preserves the user's layout; a changed display/DPI configuration
  restores it into the available work area. Starting with dev.111, Monitor saves
  the placement before handing off to the updater.
- Windows sign-in starts Monitor in the background. Opening it again restores
  the existing window rather than starting a second Monitor.

The quick panel uses standard Win32 text and button controls. The full Monitor
keeps the shared Sand presentation inside its native desktop frame. Native window
and keyboard tests complement the render checks; they do not substitute for
interactive accessibility and multiple-display verification.

In dev.163, both **Ready to use** and **Ready on demand** accept queries.
**Verified files** means the service can search unchanged sources during
indexing. See [what is available during refresh](native-client-setup.md#queries-during-preparation-and-refresh).

### Windows Monitor screenshots

Select a folder in **Projects** to see [search times and agent access](images/monitor-windows-project.png).
Open **Settings** in the footer to change language, compact view or startup preferences.
The dev.164 preview build uses **Ready** for both warm and on-demand readers.
These samples come from the native Windows desktop renderer at 100% scaling.

<p align="center">
  <a href="images/monitor-windows-projects.png"><img src="images/monitor-windows-projects.png" width="370" align="top" alt="Windows Projects with the Add project button and search availability for three folders"></a> &ensp;
  <a href="images/monitor-windows-settings.png"><img src="images/monitor-windows-settings.png" width="370" align="top" alt="Windows Settings with language, compact view, startup apps, storage and recording history"></a>
</p>

[Windows screenshot gallery](images/README.md#windows-monitor) ·
[Project analytics in Russian](images/monitor-windows-project-ru.png) ·
[Settings in Russian](images/monitor-windows-settings-ru.png) ·
[Capture procedure](images/README.md#windows-capture)

### Windows Monitor update screen

In dev.164, open **About Shin → Check for updates**. The result appears
on the same page. Select **Review update** to open the installer options, or
**Last update** for the result of the previous attempt. In dev.163 use
**Settings → Updates → Check for updates…**. Both versions also offer a check
from the notification-area menu. A complete newer release offers
**Download and install** and **Release notes**. **Technical details** provides
the checksum link. Setup and update pages stay visible when focus moves to
another application.

<p align="center">
  <a href="images/monitor-windows-about.png"><img src="images/monitor-windows-about.png" width="370" align="top" alt="About Shin on Windows with Check for updates and the last installation result"></a> &ensp;
  <a href="images/monitor-windows-update.png"><img src="images/monitor-windows-update.png" width="370" align="top" alt="A simulated offer adds Review update and a dot beside About Shin"></a>
</p>

The offer is fictional. [About Shin in Russian](images/monitor-windows-about-ru.png) ·
[Update offer in Russian](images/monitor-windows-update-ru.png).

Checks read public GitHub release metadata over HTTPS without account credentials
or project data. Existing version/channel rules apply; stable installations do
not receive development previews. Offers require exact repository URLs, complete
ZIP/MSI and checksum assets, bounded sizes and valid SHA-256 metadata. A failed
check does not stop Shin. Clear **Automatically check for updates** on the
update screen to disable scheduled checks. Installation requires confirmation
and Windows UAC.

### Recover an update from dev.77 or earlier

These versions can report **Private path is unavailable or unsafe** after
**Download and install** and exit Monitor before starting the helper. The MSI's
registered directory has a trailing separator which that launch path rejects.
Use the published MSI and its matching checksum to update through Windows
Installer, then complete project setup and open Monitor. Uninstalling the
existing kit is unnecessary. Restart persistent MCP clients after the update.
The path error itself does not require an operating-system restart.

The published dev.82 kit accepts the MSI directory spelling while retaining
native identity, alias and reparse checks. Launch failures remain in Monitor
with a diagnostic action. After installer handoff, the helper reopens Monitor
only after verifying a complete known old or new kit; it retains Installer logs and
never retries an unknown installation automatically. New package qualification
also exercises the real registered MSI path and protected helper staging under a
standard-user token, before the guarded publisher accepts the package receipt.

### Review a failed Windows Installer launch

An interrupted or failed update keeps **Download and install** disabled until
**Review previous update** confirms its result. Keep its diagnostic report and
Installer log. An unknown installation outcome must not trigger another install.

Since dev.108, the updater handles error `1619` (the MSI could not be opened).
The verified, pinned MSI temporarily grants SYSTEM read
access while Windows Installer runs; the journal, helper, project data and
approvals keep their private permissions. The MSI's original permissions are
restored when the handoff ends. Review can acknowledge this opening failure only
when the original installed version and its complete inventory still verify.
Other failed Installer outcomes continue to require review.

On affected previews such as dev.106, install the complete published MSI with
its matching checksum through Windows Installer, then finish project preparation.

## Monitor setup and updates

Windows packages preserve CRLF in bundled profile JSON independently of checkout
line endings. Project bindings pin exact profile bytes: packaging the same policy
from LF and CRLF checkouts must not create different approved revisions. Source
files and project-owned profiles are not rewritten; revision checks remain strict.

After Windows Installer confirms success and the installed inventory is verified,
the helper runs the newly installed `shin-ce prepare-projects` as the ordinary
desktop user. Shin rebuilds managed indexes from enrolled folders, applies
their `.gitignore` files and optional root `.shinignore`, and preserves agent settings.
Preparation is complete once the current service admits every enrolled project.
Changed identities, missing roots and concurrent enrollment changes require review.

The full MSI wizard offers a checked **Finish project setup and open Shin Monitor**
action. It runs the same helper unelevated after the Installer transaction has
finished. Monitor-initiated updates use passive Windows Installer progress, then
prepare projects explicitly. An unchecked Finish action or an independently run
quiet/passive MSI skips the desktop callback: run `shin-ce prepare-projects`
after installation, with `--home DIR` for a custom data home. `--check` only checks
the saved completion against the current kit, enrollment and live readiness.
No project data is changed by SYSTEM during the MSI transaction.

- Project setup lets the user add a folder and choose which supported agent
  configurations to change. **Review connections**
  precedes **Connect selected agents**. Codex, OpenCode, Command Code and Hermes
  reuse the shared lossless parsers, exact revision checks, private backups and
  atomic replacement. Reconnect MCP once to activate a new connection or migrate
  an older static connection. Subsequent allowed projects appear on the next
  `shin_projects` call. See the [MCP client setup guide](native-client-setup.md).
- **Projects → project → Project settings** provides agent connection,
  disconnection and storage access. Disconnecting preserves sources, indexes,
  history and settings. Cache deletion is separate, confirmed and tied to the
  exact storage-plan revision. A partial connection failure retains the completed
  results in the diagnostic report; it does not undo or repeat earlier writes.
- **Settings → Start at login** opens Windows Startup Apps for Monitor.
  The machine MSI host continues to own the background service.
- The registered service collects readable Codex, OpenCode and Hermes history
  automatically. Missing or unsupported history remains visible as unavailable
  or partial. Windows paths with different slash/case spellings are matched only
  after confirming the same directory identity. History readers may coexist with
  active writers; ordinary Core readers retain immutable file sharing.
- The Monitor uses per-monitor DPI awareness and physical-resolution DX11 frames,
  with mouse positions converted into the same logical coordinates. Automated
  native checks cover physical clicks at 100%, 150% and 200%; mixed-monitor moves
  and interactive accessibility remain separate checks.
- Update checks run after startup and every six hours, with an opt-out and manual
  entry points in Monitor and the tray menu. Checks use public metadata only.
  **Download and install** requires confirmation, copies the installed helper to
  private staging, rechecks the exact offer, downloads and verifies the MSI and
  checksum, then closes only the initiating Monitor and invokes Windows Installer
  with normal UAC. Stages and download bytes are shown; MSI owns installation
  progress and rollback. Portable ZIPs use manual MSI installation.
- **Last update result…** works offline. **Review previous update** refuses a live
  helper, can confirm an installed target only after checking its complete file
  inventory, and can acknowledge a known failure before installation. An unknown
  Installer outcome requires review and never silently starts another MSI.
  Starting with dev.111, Shin saves the verified installation result before
  preparing projects. The result page reads the separate `windows-setup` journal,
  shows per-project errors and offers **Retry project preparation**. That action
  runs preparation using the current kit and approvals. Preparation continues for
  the other projects and, once it ends, future updates remain available even if a
  project still needs attention. Setup and update pages stay visible when another
  window gains focus.

Source and D3D11 render checks, exact-archive qualification and installed MSI
checks provide separate evidence. The local dev.72 rehearsal confirmed automatic
post-MSI project preparation and preserved project settings and history. New
installer changes require their own exact-package and installed checks.

## Build and verification

Use the matching checkout's `docs/building.md` for PowerShell commands and full
prerequisites. The [repository build guide](https://github.com/toseek-samurai/shin-context-engine/blob/main/docs/building.md)
also describes the distinction between local and hosted-runner checks.

- `windows-native` builds Core and native Observer tools; its
  `windows-native-smoke` test preset selects native Core checks.
- `windows-desktop`, from `observer/`, builds Observer/CLI/MCP and Monitor;
  its full test preset runs all checks registered in that configuration.
- `windows-desktop-smoke` is the hosted-runner subset. It does not include
  interactive desktop, full user-service lifecycle or protected-image checks.
- `windows-kit` builds production binaries for ZIP/MSI in a separate `kit/`
  directory. It does not register source tests; first run `windows-desktop`.

Keep the checkout and an absolute external `SHIN_BUILD_ROOT` outside AppData
and TEMP. Full local tests need an unelevated interactive desktop, symlink
creation rights for refusal fixtures, and a protected machine-image test fixture
(CMake by default; the build guide describes an explicit override). Do not substitute an
elevated shell for the user-runtime checks. The source workflow uploads test
reports. The guarded publisher requires Windows package qualification before
making a preview release public.

The shared refresh regressions cover initial bootstrap, refresh and cached
queries when documentation has a broken local link, warning retention and
clearing after repair. Only the known link-only bootstrap warning is tolerated;
permanent profiles and other safety, freshness and integrity failures remain
strict. Tests use independent disposable state rather than installed projects.

## Runtime and installation boundaries

A source build does not install Shin, register an SCM service or enroll a real
project. Development CLI use must select its own project and data home; a
project's sources and its private index/history must remain separate. Use the
same matching binaries and home for CLI, MCP and Monitor.

The Windows MSI design installs a machine-owned `ShinObserverHost` supervisor
under LocalSystem. That host starts separate unelevated runtimes for existing
and newly signed-in user sessions. Project observation, indexes and queries
belong to those user runtimes. The native service-definition command describes
this model; it does not prove that a matching service is installed or healthy.

Monitor starts separately. Closing its window does not stop an already running
Observer. Installation does not enroll projects or rewrite client configuration.
Project sources, indexes, history and credentials are outside the MSI payload
and must be preserved during maintenance and removal.

## Installer presentation checks

The source MSI wizard uses Shin branding, Segoe UI and separate welcome,
preview-notes, confirmation, progress and completion pages. The confirmation
shows the fixed protected Program Files destination. Repair and removal use
the standard WiX maintenance dialogs. Hosted package inspection checks the
MSI's metadata and payload; it does not execute the interactive installation,
repair, upgrade or uninstall workflow.

Use CPack 4.3+ and WiX 4 with matching UI/Util extensions. With the external
`SHIN_BUILD_ROOT` from the build guide still set, run from the checkout root:

```powershell
Push-Location observer
cmake --preset windows-kit
cmake --build --preset windows-kit
cpack --config "$env:SHIN_BUILD_ROOT/kit/CPackConfig.cmake" -C Release -G ZIP
cpack --config "$env:SHIN_BUILD_ROOT/kit/CPackConfig.cmake" -C Release -G WIX
$version = (Get-Content VERSION -Raw).Trim()
$zip = "$env:SHIN_BUILD_ROOT/kit/packages/shin-desktop-$version-windows-AMD64.zip"
$msi = "$env:SHIN_BUILD_ROOT/kit/packages/shin-desktop-$version-windows-AMD64.msi"
python -B tests/windows_kit_test.py $zip --msi $msi
Pop-Location
```

Run this archive check unelevated in an interactive session. It verifies both
package identities, hashes, runtime dependencies, relocated Monitor renders,
and init/query/stop using disposable project data. MSI inspection is read-only;
no installation actions execute. Stop on a failed command before proceeding.
Keep the exact archives and their `.sha256` files together.

For MSI-only metadata checks or visual dialog previews, from the checkout root:

```powershell
python observer/tests/windows_msi_test.py $msi --phase metadata
python observer/installer/preview_windows_msi.py $msi --dialog WelcomeDlg
```

Set `$msi` to the absolute package path. Repeat the preview for
`LicenseAgreementDlg`, `VerifyReadyDlg`, `ProgressDlg`, `ExitDialog`,
`MaintenanceWelcomeDlg`, `MaintenanceTypeDlg`, `FatalError` and `UserExit`.
The helper opens the MSI database read-only with `MsiEnableUIPreview` and
automatically closes after 60 seconds (`--seconds` changes the interval).
It does not run installation actions. Preview properties are not populated by
costing or an installation session, so the destination and some conditional
controls may be absent; check their actual behavior in a disposable installed
lifecycle test. Metadata checks also verify wizard navigation, note acceptance,
the protected root and the Monitor launch action.

Artwork is checked in under `observer/installer/assets`; normal packaging
does not regenerate it. To refresh it from the project logo on Windows, run
`python observer/installer/generate_windows_branding.py` with Pillow installed.
Keep the WiX bitmap canvases at 493 x 58 and 493 x 312 pixels.

## Package publication and remaining gates

The [unified CI](../.github/workflows/ci.yml) requires both Windows source jobs and
the exact Windows package proof before publishing Windows downloads. Linux,
macOS and Windows qualify independently; another platform's pending runner does
not block a qualified platform. The Windows desktop job builds ZIP/MSI with pinned CPack 4.3.5 and WiX
4.0.6. Qualification checks the compiled MSI identity, UI, upgrade bounds and
SCM actions, compares its extracted payload byte-for-byte with the ZIP, and runs
native Monitor rendering plus init/query/stop from the relocated ZIP under a
standard user. A receipt binds these checks to the commit, run attempt and exact
asset hashes. Failed or missing Windows proof prevents publication of Windows
downloads. Its `shin-preview-windows.json` receipt preserves that provenance when
another platform's qualified assets are added to the same preview.

`qualify_windows.ps1` creates a temporary standard account on a disposable
GitHub-hosted VM. The runtime test runs in a bounded child process with that
account's loaded profile and a private project and home. Monitor renders with
software D3D11/WARP. The harness also installs the exact MSI silently, runs
the installed updater's preparation checks as that standard user, then removes
the MSI, account and profile. A short preflight checks the standard-user launcher
before compilation.
The CI account has no Explorer shell. `--render-headless-test` covers action
bounds, focus-loss and Escape checks and reports
`shell_integration=false` and `taskbar_recreated_event=null`. The receipt records
`render_scope=headless`; it never certifies notification-area integration.
The default `--render-test`, the full local CTest preset and `windows_kit_test.py`
without `--headless-render` still require actual icon registration and recovery
after `TaskbarCreated` in a signed-in Windows session.

Interactive installation, repair, upgrade, downgrade refusal, uninstall and
reinstall were rehearsed for the dev.54 packaging policy, including preservation
of data and history. Later local MSI rehearsals also exercised UAC and automatic
project preparation. Changes to installer or SCM behavior need an installed
rehearsal for the affected paths, including multi-user or rollback where relevant.
The hosted receipt covers the exact assets and the unattended checks described
above.

Linux/macOS gates, Windows source checks, exact-archive checks and installed
service checks retain separate proof boundaries. Local binaries never substitute
for the CI artifact that is published.

## MSI version policy

Windows Installer compares only three numeric fields, bounded by
`255.255.65535`; a fourth field is ignored. See Microsoft's
[ProductVersion contract](https://learn.microsoft.com/en-us/windows/win32/msi/productversion).
The kit and UI retain the full Shin version. The internal MSI version is
`major.minor.(patch * 1000 + channelOffset)`:

| Shin version | MSI ProductVersion |
| --- | --- |
| `2.0.5-dev.53` | `2.0.5053` |
| `2.0.5-dev.54` | `2.0.5054` |
| `2.0.5-rc.0` | `2.0.5900` |
| `2.0.5` | `2.0.5999` |
| `2.0.6-dev.0` | `2.0.6000` |

Development serials occupy offsets 0–899; release candidates use 900–998;
stable uses 999. This policy supports major/minor 0–255, patch 0–64,
dev serial 0–899 and rc serial 0–98. Packaging fails for unsupported values or
noncanonical versions instead of truncating, wrapping or reusing an identity.
These are MSI packaging bounds, not runtime or indexing limits.

The existing UpgradeCode stays constant. ProductCode is a deterministic UUIDv5
of `windows-x64:<full Shin version>` in that UpgradeCode namespace: the same
version has the same product identity; a new version has a different one.
Compiled-MSI checks verify these values, older-version removal bounds and the
downgrade refusal. The ZIP and MSI must describe the same full version.
Never replace a published archive with changed bytes under the same version.
Packaging retains CPack's installed WiX 4 template and disables its default
same-version replacement. If the expected template fragment changes, packaging
fails for review. Normal maintenance of the same ProductCode remains separate
from replacing one version with another.

### Installation and project readiness

Since dev.111, Monitor shows the verified MSI result and project preparation
separately. If projects are pending, use **Retry project preparation** to prepare
the enrolled folders under the installed kit with their saved agent connections.
Starting with dev.159, successful preparation also checks
[managed agent instructions](native-client-setup.md#managed-instruction-updates)
as the signed-in user. The read-only setup check never applies changes.
