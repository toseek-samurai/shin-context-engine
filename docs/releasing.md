# Release a preview

Maintainers with repository write access can release from GitHub without a local
Git command or an additional token.

1. Open **Actions → Release preview → Run workflow**.
2. Select **main**. Optionally enter Markdown release notes; leave the field blank
   to use prepared notes or the new commit subjects.
3. Select **Run workflow**. Open its summary and follow **Builds, tests and publication**.

The workflow uses an untagged prepared Observer version when one exists.
Otherwise, new commits since the current preview advance its `dev.N` number by
one. It synchronizes the Observer version and development policy, prepares release
notes, and commits only those release files. Core keeps its independently declared
version. Existing tags and notes are never overwritten. A concurrent `main` update
refuses the handoff; start a fresh run against the updated main.

Release preparation checks that the platform job names, qualification,
attestation, upload steps and artifact names match the publisher's expectations.
Run `python3 -B tools/test_publish_preview.py` locally to catch a rename before
creating a tag.

The preparation run then starts **Build, test and publish** for that exact tag.
Its green preparation step means the platform checks have started, not that all
downloads are ready. Each platform publishes after its Core, Observer,
ThreadSanitizer and exact-package gates pass. Missing macOS runners do not block qualified Windows or
Linux downloads. Monitor offers an update only when its platform's assets are ready.
Download links in maintained guides stay on a fully published preview until they
are explicitly refreshed.

When an existing preview is already public, each new asset is visible immediately.
Installed macOS launchers offer an update once the standalone Updater ZIP and its
checksum are both available. The publisher confirms the installer, the Updater ZIP
and both kit files before uploading the **Updater checksum**. The signed platform
receipt follows last. If a previously confirmed file disappears during upload,
publication stops. Recovery rechecks the qualified files and adds only missing ones.

The [ThreadSanitizer checks](building.md#threadsanitizer) run alongside the
ordinary builds on pull requests, manual runs and preview tags. macOS requires
the macOS job. Linux and Windows require the Linux job covering shared code.
Both attestation and the publisher require a successful check. Recovery verifies
the job and test step for the selected run and attempt. A failed or missing
check blocks publication. Inspect the job diagnostics and rerun failed jobs
for an infrastructure failure. Source fixes need a new preview.

## Check the previous macOS kit

Before the next tag, compare `.github/fixtures/macos-previous-release.json`
with the latest preview that actually shipped the macOS kit and Updater.
Verify the archive size and SHA-256 against the release assets and the
component versions against the extracted manifest. A Linux-only release
does not advance this macOS baseline. The test enrolls folders with plain
`shin-ce init` and checks exclusions, queries, history, MCP handoff and
recovery after an interrupted rollback. Keep `macos-profile-release.json`
and `macos-previous-generator.json` pinned separately. Those fixtures cover
external profile enrollments and retired generators on the same archive.

## After publication

1. Match the tag, commit, run and attempts to the signed platform receipts.
   Check the public assets, including installers, Updater, archives and
   checksum files. A successful job on one platform proves only that platform.
2. Once the complete preview is available, update [README](../README.md),
   the [documentation index](README.md), the [macOS kit](local-kit.md),
   [Linux downloads](building.md#linux-and-wsl2-terminal-tools) and
   [Windows downloads](windows-desktop.md#download-a-preview). Keep the CI
   badge and its link on the same tag and run. Recheck any source-only notes
   against the tagged source. Preserve older release notes and capture dates.
3. Check the [Homebrew tap](homebrew.md) separately. Its workflow tests the
   source build on Apple Silicon and Intel before advancing the formula.
   An installed keg can still be older than the published native kit.

## Verify the macOS deployment target

The macOS 26 build checks every shipped executable and dylib against the
macOS 15.0 baseline, including the independent Updater. To exercise the
same archives on Sequoia, dispatch **Build, test and publish** on a branch
with `verify_macos15` enabled. The optional macOS 15 job takes the exact
artifact ID from that run, checks both ZIPs, tests the relocated kit and
runs the standalone updater protocol. It never rebuilds the kit. Regular
tag publication does not depend on an additional macOS 15 runner.

Keep the original macOS archive names reserved for deployment targets up to
15.0. Older launchers select by those names. Before raising the minimum, use
distinct names for **both** archives and checksums, change the installer and
publisher together, and verify selection with an older launcher. The new
reader recognizes a `-min26.0` suffix immediately before `.zip` as a macOS
26.0 requirement. The publisher continues to emit only the 15.0 names.

## Retry a preview

If preparation created the tag but failed to start CI, start **Release preview**
again from main with Notes empty. With no new commits it resumes the same tag,
without an empty release or another version commit. For an already started CI run,
use **Re-run failed jobs** for infrastructure failures. If only
**attest-preview (platform)** failed, rerun that job and its dependents. It
downloads the same checked package by its saved artifact ID for up to 14 days.
If the attestation passed and only publication failed, use the advanced
publication workflow below. Source fixes belong in main and a new preview.

## Which workflow to choose

| Workflow | Purpose |
| --- | --- |
| **Release preview** | Normal maintainer entry point: prepare the next version and start release CI. |
| **Build, test and publish** | Platform build/test/package runs. PRs and manual branch runs only check source; preview tag runs also publish qualified packages. |
| **Retry artifact publication (advanced)** | Retry an upload failure using an existing tag and the exact already qualified run, attempt and platform. It does not rebuild or bypass failed source/package checks. |

For the advanced workflow, use the run ID from the build run's URL and its exact
attempt number. The normal release path invokes the publisher automatically.
Implementation: [release preparation](../tools/create_preview.py),
[platform checks](../.github/workflows/ci.yml),
[guarded publisher](../tools/publish_preview.py).

The source publisher retries artifact and platform-receipt downloads at most
three times within the original three-minute read deadline. Each attempt uses
fresh temporary staging; partial files cannot enter qualification. Exhaustion
reports a bounded CLI/HTTP error with download URLs removed. Release creation,
uploads and edits remain single attempts followed by independent readback.

After exact-package qualification, tag CI saves the package and its
`shin-preview-PLATFORM.json` receipt as an immutable Actions artifact. A separate
Ubuntu job for each platform checks the same bytes, signs the receipt using
GitHub artifact attestation and uploads the signed package for publication.
The receipt records the attestation attempt and includes `package_attempt` when
the archive was qualified in an earlier attempt of the same run. The publisher
verifies the signature against this repository, workflow, tag and source commit.
It also verifies the receipt, package bytes and successful platform jobs.
Already published platforms are checked from their release downloads and signed
receipts; their verification does not depend on temporary Actions artifacts still
being retained. New uploads and interrupted uploads still require the original
qualified Actions artifact. Missing or invalid signatures stop publication; an
older unsigned release cannot acquire proof retroactively by rerunning it. Source
fixes require a new preview tag. Existing tags and assets remain unchanged.
