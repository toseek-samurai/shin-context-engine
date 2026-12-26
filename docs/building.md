# Building from source

Choose the build that matches what you want to test.

| Goal | Build or install |
| --- | --- |
| Work on retrieval or embed the library | [Core](#core) |
| Build the native macOS kit, including Monitor and Updater | [Local kit build](local-kit.md#build-the-package) |
| Install a macOS source build managed by Homebrew | [Project tap](homebrew.md) |
| Build CLI, MCP, service and TUI tools | [Linux and WSL2](#linux-and-wsl2-terminal-tools) |
| Build native Windows tools and the Win32/DX11 Monitor | [Windows x64](#native-windows-development-builds) |

Check the [platform matrix](README.md#capabilities-by-platform) for installation
and update ownership. For release qualification, see
[continuous integration](#continuous-integration) and [ThreadSanitizer](#threadsanitizer).

## Dependencies

Use a C++20 compiler and CMake 3.24 or newer. Tests require Python 3.11 or newer;
the Linux/macOS suites also require Bash and jq. Local source discovery statically
links checksum-pinned SQLite 3.54.1 with FTS5 and thread safety on every platform.
Observer requires OpenSSL Crypto on macOS/Linux;
Windows uses native cryptography. A system SQLite development package is not needed.
CMake downloads pinned dependencies and checks their hashes.

Core links [RE2 2025-11-05](https://github.com/google/re2/tree/2025-11-05)
and checksum-pinned [Abseil 20260817.0](https://github.com/abseil/abseil-cpp/tree/20260817.0) statically for pattern matching in source retrieval.
Index generation also uses Abseil's `InlinedVector` for short posting lists.
They require no additional runtime installation. CMake
verifies both source archives and includes their licenses in packaged tools;
upstream tests and utilities are excluded from the product build.

The macOS release build uses Xcode 26.3 on macOS 26. The separate
[ThreadSanitizer job](#threadsanitizer) uses Xcode 26.5. The native ARM64
archive still targets macOS 15.0. The [kit procedure](local-kit.md#build-the-package)
prepares a separate Sequoia build of OpenSSL for the portable package. Ordinary
development builds may use the host OpenSSL when targeting the host OS.

Local builds can use Command Line Tools
for Xcode 26 or newer, or a current full Xcode installation. The C++20 standard
library must provide `std::jthread` and `std::stop_token`; an older Apple standard
library can fail even when the compiler accepts C++20. Keep compiler and SDK
headers from the same selected toolchain. Local builds need no paid Apple
Developer Program membership.

The native Sand terminal monitor links the pinned FTXUI 7.0.3 statically.
CMake fetches its checked archive; macOS/Linux need no curses or terminfo
development package. Its MIT license is included in native installations.
No Python or JavaScript runtime is required to run the TUI.

## Core

Core observes Objective-C (`.m`), Objective-C++ (`.mm`) and Cocoa headers through
a vendored C11 Tree-sitter grammar. Indexing these files needs no Cocoa SDK or
Objective-C compiler, and works independently of building the macOS application.
The `generic-cpp` and `generic-source` profiles include them automatically;
custom profiles must allow the relevant extensions. Ordinary C++ retains its
existing parser. See the [syntax scope and limits](machine/source-member-ranges-v1.json).

Run from the source checkout with an explicit external build directory:

```sh
cmake -S . -B /tmp/shin-core-build \
  -DCMAKE_BUILD_TYPE=Release \
  -DSHIN_CONTEXT_BUILD_SOURCE_DISCOVERY=ON
cmake --build /tmp/shin-core-build --parallel 4
ctest --test-dir /tmp/shin-core-build --output-on-failure
```

To build an index directly, choose an external, unmanaged output directory:

```sh
/tmp/shin-core-build/shin-context --root /path/to/project \
  --profile generic-source --profile-dir ./profiles \
  --out-dir /path/to/external-index build
```

The low-level Core CLI defaults to the project root if `--out-dir` is omitted.
Native CE instead enforces separate source and state directories. An index
managed by Observer must be refreshed by its publisher, not by a manual build.
Source enumeration and bootstrap discovery exclude local `.dotnet` SDK trees
and `.playwright-mcp` captures alongside dependency/build caches. Profile readiness
still describes its selected roots and formats, rather than every repository file.

## Linux and WSL2 terminal tools

Shell runners must retain LF line endings, including when a Windows checkout is
used from WSL. The repository attributes enforce LF for project shell files.
An older checkout may still contain CRLF copies; a fresh checkout applies the
policy without changing global Git settings.

On Ubuntu 24.04, including WSL2, install the build and test prerequisites:

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libssl-dev python3 jq git
```

From the source checkout:

```sh
cmake -S observer -B /tmp/shin-observer-build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSHIN_OBSERVER_SOURCE_DISCOVERY=ON \
  -DSHIN_OBSERVER_MCP=ON \
  -DSHIN_OBSERVER_TRAY=OFF \
  -DSHIN_OBSERVER_LOCAL_KIT=OFF
cmake --build /tmp/shin-observer-build --parallel 4
ctest --test-dir /tmp/shin-observer-build --parallel 4 --output-on-failure
```

This produces `shin-ce`, `shin-observer`, `shin-mcp` and `shin-usage` in the
build directory. For a development build, point `--profile-dir` at the
kit registry from this Shin checkout. A project owner only chooses the folder
and which agents may use it. For example, use a private data home:

```sh
/tmp/shin-observer-build/shin-ce init --root /path/to/project \
  --home /path/to/private-data --profile-dir ./profiles
/tmp/shin-observer-build/shin-ce stats --home /path/to/private-data
```

The project folder stays separate from that home. A source build does not
install the commands, replace another kit or enable login startup. In WSL, use
a UTF-8 interactive terminal such as Windows Terminal. The Linux route has no
native desktop Monitor. A prebuilt Ubuntu 24.04 x86_64 terminal archive is also
available from [preview dev.175](https://github.com/toseek-samurai/shin-context-engine/releases/tag/v2.0.5-dev.175).
Before upgrading to dev.171 or later, review [which files agents can read](local-kit.md#project-text-and-exclusions).
Shin no longer masks credentials in included text.

Download [the terminal archive](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.175/shin-terminal-2.0.5-dev.175-linux-x86_64.tar.gz)
and [its checksum](https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.175/shin-terminal-2.0.5-dev.175-linux-x86_64.tar.gz.sha256)
into the same directory. Verify the archive before extracting it.

```sh
sha256sum -c shin-terminal-2.0.5-dev.175-linux-x86_64.tar.gz.sha256 &&
  tar -xzf shin-terminal-2.0.5-dev.175-linux-x86_64.tar.gz
```

The TUI's Updates guidance links to Releases; there is no automatic Linux installer.
Replace the archive or rebuild the source tools, restart the service and reconnect
persistent MCP clients.
Built-in OS service registration (`service-install`) is not implemented on Linux;
session service start/stop commands are available.

### Prepare a Linux terminal archive

The Linux packaging route produces
`shin-terminal-VERSION-linux-x86_64.tar.gz`, its checksum and
`linux-qualification.json`. This is an Ubuntu 24.04 x86_64/glibc 2.39+ archive,
with system `libc6`, `libstdc++6`, OpenSSL 3 (`libssl3t64`). SQLite is included statically.
It contains Core, Observer, CLI, MCP, usage collection and the multilingual terminal
monitor. It does not contain a desktop host, a service-manager installer or an
automatic updater. Other Linux distributions and CPU architectures need their
own qualification.

Use the source build procedure above with `-DSHIN_OBSERVER_LINUX_KIT=ON` to
include the Core executable. Complete its tests, then choose a new empty output
directory and run:

```sh
python3 -B tools/linux_package.py package \
  --cmake "$(command -v cmake)" --build /tmp/shin-observer-build \
  --output /tmp/shin-linux-packages \
  --source-sha "$(git rev-parse HEAD)" --run-id 0 --attempt 0
```

The packager installs into disposable state, checks the exact archive inventory,
hashes, ELF architecture and system dependencies, then exercises relocated CLI,
MCP snapshot reads and the EN/RU PTY/signals/restoration gate. Runtime checks use
only synthetic projects and their own service processes. Local `0/0` provenance
is explicitly ineligible for public release; CI records its real run and attempt.
Downloads appear per platform only after its source and exact-archive checks pass.
For an existing published kit, use its release archive and matching checksum.

## Native Windows development builds

The Windows source route uses Visual Studio 2022 with the C++ desktop workload,
a Windows SDK, CMake 3.24+, and Python 3.11+. Run the commands in PowerShell with
CMake, CTest and Python available on PATH. The first target is x64 on local NTFS;
UNC paths and reparse-point traversal are refused by the Windows IO adapter.

For the full native test suite, use an **unelevated interactive desktop session**.
The user runtime rejects elevated tokens, and the Monitor checks need a desktop
with Direct3D 11 support. The filesystem refusal tests deliberately create
symlinks: the test account needs symlink creation rights, normally through
[Windows Developer Mode](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createsymboliclinkw).
This is a test prerequisite, not a requirement for running Shin. Do not elevate
the full suite to work around a missing symlink privilege.

Use a protected CMake installation, such as the one bundled with Visual Studio
under Program Files. `shin-windows-machine-code` uses the configured CMake
executable as its machine-owned image fixture; a user-writable CMake installation
does not satisfy that check. With a per-user SDK, pass
`-DSHIN_WINDOWS_MACHINE_TEST_IMAGE="C:/Program Files/YourTool/tool.exe"` to select
an existing protected, singly linked executable instead. The same ownership,
ancestor and image checks still apply; Windows system files with servicing hard
links are unsuitable fixtures. Missing prerequisites must be reported as failures,
not replaced with a reduced test set described as full qualification.

Keep both the checkout and its absolute external build root outside AppData
and TEMP. MSBuild does not reliably track dependencies in those directories;
the build rejects them.
The presets are enabled only on Windows with `SHIN_BUILD_ROOT` set. From the
repository root:

```powershell
$env:SHIN_BUILD_ROOT = Join-Path $env:USERPROFILE 'ShinBuild/windows-development'
cmake --preset windows-native
cmake --build --preset windows-native
ctest --preset windows-native-smoke

Push-Location observer
cmake --preset windows-desktop
cmake --build --preset windows-desktop
ctest --preset windows-desktop
Pop-Location
```

The root preset builds Core, source discovery and native Observer/CE/MCP tools
under `core/Release`. Its smoke preset exercises native Core retrieval, source
reading, publication ownership, cache reuse, warm snapshots, scoring, source
observation, Unicode and the 4,096-byte relative path boundary. The CI
configuration also builds and checks the retrieval measurement drivers. It is an
explicit subset: the full Core suite still includes POSIX shell runners whose
Windows equivalents remain pending. No tests are removed from the Core suite.

The standalone Observer preset builds CE/MCP and Win32/DX11 Monitor under
`desktop/Release` and `desktop/tray/Release`, then runs all tests registered in
that configuration. Both routes use the same Core and Observer sources. They
do not install a service or enroll a real project; tests use disposable state.
Runtime binaries do not require WSL, Bash or Python.

The Windows suite also runs the shared refresh-race regressions, including
bootstrap with broken documentation links, cached queries, warning recovery,
and strict rejection of unrelated failures. Monitor renders cover the warning
in English and Russian in project lists and details at all five tested sizes.

These are development source checks, not Windows distribution qualification.
The desktop presets leave ZIP/MSI packaging disabled. The separate `windows-kit`
preset builds production binaries in `kit/`, with source tests disabled; run
the desktop test preset first, then the [exact ZIP/MSI checks](windows-desktop.md#installer-presentation-checks).
MSI packaging requires CPack 4.3+ and WiX 4. Published previews pass exact-archive
checks and an installed updater preflight. Interactive SCM lifecycle tests use
a signed-in Windows session. See [setup and updates](windows-desktop.md#monitor-setup-and-updates).
The `shin-windows-client-features` native test covers
configuration preservation, stale-review/hardlink refusal, download/inventory
validation and active-history collection. It is included in the hosted smoke preset.
Run this fixture as an unelevated user: elevated Windows processes can create
SQLite files owned by Administrators, and post-MSI project preparation refuses
an elevated token. Hosted CI runs this fixture through the existing disposable
standard-user harness, while the remaining source tests retain their normal
preset. Its native output and token proof are uploaded with the source reports.
The harness waits up to five seconds for Windows sharing locks to settle during
private TEMP cleanup. Access/ownership errors and locks beyond that deadline
still fail qualification.

Do not run an unfiltered CTest against a manually configured packaging build
with `BUILD_TESTING=ON`: enabling the Core CLI also registers POSIX-only Core
gates. The desktop preset and the Core smoke preset are the supported native
Windows source-test inventories; neither requires Bash/jq.

## Continuous integration

To publish from the GitHub interface, use **Actions → Release preview**. See the
[maintainer release guide](releasing.md) for the three workflows and recovery.

### ThreadSanitizer

Run `make sanitizer-thread` on Linux or macOS. It uses Ninja and a separate
Observer build in `build/observer-tsan`. For example, on Ubuntu 24.04 with
the prerequisites above, use the same toolchain as CI.

```sh
sudo apt-get install -y clang-19 libclang-rt-19-dev llvm-19
CC=clang-19 CXX=clang++-19 make sanitizer-thread
```

On Linux the Make target prefers Clang 19 when installed and neither `CC` nor
`CXX` is set. If an older TSan runtime reports `unexpected memory mapping`,
configure a fresh TSan directory with the toolchain above. Leave host memory
protections enabled.

On the macOS 26.7.3 ARM64 runner, a standalone program that started and joined
one thread exited with `SIGSEGV` under Xcode 26.3's TSan runtime. The same
test passed with Xcode 26.5 and 26.6. To match the CI sanitizer job on a Mac
with multiple Xcode versions, select Xcode 26.5 for this command only.

```sh
DEVELOPER_DIR=/Applications/Xcode_26.5.app/Contents/Developer make sanitizer-thread
```

CMake runs a small instrumented thread check before fetching dependencies.
If it fails, check the selected compiler and runtime in the CMake configuration
log. After it passes, the full suite still verifies worker report delivery and
runs the service concurrency tests.

Set `TSAN_BUILD_DIR` to an external build directory
if needed. Keep it separate from release and ASan/UBSan builds. `make safety`
runs both Core ASan/UBSan and the Observer thread check. `make release-check`
also requires the thread check. The Core-only targets remain available.

The instrumented service, embedded Core and workers exercise refresh, reader
replacement, snapshot-bound reads, simultaneous project startup and disconnects.
Native tests cover the coordinator, filesystem notifications, telemetry,
MCP activity and concurrent first use of the same Core snapshot's row offset
directory. Workers keep
their restricted environment and closed stderr. Only the test build embeds a
report destination. A report in `tsan-report.<pid>` fails the check even if
the parent recovered. See `Testing/Temporary/LastTest.log` in the build tree.
Release packages ship without the sanitizer runtime.

### Platform checks

CI qualifies standalone Core and Observer independently on Linux and macOS.
The macOS Observer job also builds Monitor and qualifies the exact kit archive.
Core checks in that kit exercise the embedded build configuration; they do not
replace the standalone Core job.

The same [source workflow](../.github/workflows/ci.yml) builds both Windows
presets on Windows Server 2022. Its smoke selections avoid POSIX-only drivers.
After source tests pass, the desktop job reconfigures the same build directory
with the production `windows-kit` preset and tests disabled, reusing compiler
outputs. It packages the exact ZIP and MSI with CPack 4.3.5 and
WiX 4.0.6, verifies compiled MSI policy, extracts its payload without installing
it, and compares every file with the ZIP. It runs the relocated ZIP's native
Monitor render and init/query/stop checks under a disposable standard account.
Hosted runner elevation is never used as evidence of a supported user runtime.

Each platform requires matching Core, Observer, ThreadSanitizer and exact-package
checks before publication. Linux and Windows require the Linux thread check
for shared code. Windows-specific code still runs under native MSVC checks.
macOS requires its own thread check. A pending or failed macOS ARM job does not block
qualified Linux or Windows downloads. The publisher verifies that platform's
artifacts against the same source commit, tag, run and attempt; platform receipts
bind its exact asset hashes. Windows runtime evidence remains mandatory for its assets.
These CI package checks complement the real interactive-session MSI lifecycle
rehearsal; they do not claim to repeat logon, installed SCM recovery or upgrade
rehearsals on a hosted runner. See [Windows gates](windows-desktop.md#package-publication-and-remaining-gates).

Configure, compilation, tests and package qualification are separate workflow
steps so their durations are visible. In the Linux/macOS workflow, Ninja schedules
compilation with four jobs. CTest runs up to four isolated suites concurrently,
starting the longest lifecycle suites first. Install tests share a resource lock
because CMake writes one build-tree install manifest; native layout renders also share a lock.
The short client-hook deadline suite runs alone to preserve its real one-second
process deadline without unrelated CPU contention.
Timeouts, assertions, resource bounds and the complete test inventory remain in
force. The macOS archive is uploaded only after its own installation and UI checks.

The Linux/macOS workflow uses [ccache](https://ccache.dev/manual/latest.html) for compiler outputs,
partitioned by operating system, architecture and component. Compiler contents,
flags and source/header inputs still determine cache validity. Build trees,
test state, indexes and qualification results are never restored from this cache.
A cache miss runs a normal build; a cache hit still runs every test. Cache
statistics are printed separately. Superseded runs on the same branch or pull
request are cancelled automatically.

To use the same Linux/macOS test scheduling locally, add `--parallel 4` to the CTest
command. Ninja and ccache are optional development tools, not application runtime
dependencies. Compare cold and warm CI runs separately; job time also includes
failure/recovery scenarios that deliberately wait for deadlines and watchers.

The Windows presets use Visual Studio x64 Release builds with four build jobs
and two CTest jobs. The shared refresh suite reserves three processors for its
isolated subprocess groups while retaining one 45-second CTest deadline; see
the [test guide](../tests/README.md#shared-refresh-regressions).
