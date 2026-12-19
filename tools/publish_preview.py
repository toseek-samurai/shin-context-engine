#!/usr/bin/env python3
"""Publish each exact platform kit after its own source and package qualification."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import zipfile

PLATFORMS = {
    'linux': dict(jobs={'native (ubuntu-24.04, core)', 'native (ubuntu-24.04, observer)'},
                  package_job='native (ubuntu-24.04, observer)',
                  package_steps=('Exact Linux kit qualification', 'Upload qualified Linux kit'),
                  inline_attestation='Attest qualified Linux kit',
                  artifact='shin-terminal-linux-X64'),
    'macos': dict(jobs={'native (macos-26, core)', 'native (macos-26, observer)'},
                  package_job='native (macos-26, observer)',
                  package_steps=('Exact macOS kit qualification', 'Upload qualified macOS kit'),
                  inline_attestation='Attest qualified macOS kit',
                  artifact='shin-local-macos-ARM64'),
    'windows': dict(jobs={'windows (native)', 'windows (desktop)'},
                    package_job='windows (desktop)',
                    package_steps=('Exact Windows kit qualification', 'Upload qualified Windows kit'),
                    inline_attestation='Attest qualified Windows kit',
                    artifact='shin-desktop-windows-X64'),
}
MATRIX = set().union(*(spec['jobs'] for spec in PLATFORMS.values()))
# The Linux run exercises shared code for Windows. A native Mac run is
# required only for Mac publication, including recovery of an earlier attempt.
TSAN_RUNNERS = {'linux': 'linux', 'windows': 'linux', 'macos': 'macos'}
TSAN_STEP = 'Run ThreadSanitizer'
ATTESTATION_STEPS = ('Attest qualified kit', 'Upload attested kit')
MACOS_UPDATER = 'shin-updater-v1-macos-arm64.zip'
VERSION = r'(?:0|[1-9][0-9]{0,8})\.(?:0|[1-9][0-9]{0,8})\.(?:0|[1-9][0-9]{0,8})-dev\.(?:0|[1-9][0-9]{0,8})'


def require(condition, message):
    if not condition:
        raise ValueError(message)


class PackageProofPending(ValueError):
    """Completed-job step metadata has not reached the API yet."""


def require_steps(job, names):
    for name in names:
        matches = [row for row in job['steps'] if row['name'] == name]
        if not matches or (len(matches) == 1 and matches[0]['conclusion'] is None):
            raise PackageProofPending(f'Package proof metadata is pending: {name}')
        require(len(matches) == 1 and matches[0]['conclusion'] == 'success', f'Missing package proof: {name}')


def successful_job(jobs, name):
    matches = [job for job in jobs if job['name'] == name]
    require(len(matches) == 1 and matches[0]['status'] == 'completed'
            and matches[0]['conclusion'] == 'success', f'Unqualified matrix job: {name}')
    return matches[0]


def source_qualification(run, jobs, repo, sha, run_id, attempt, recover_publisher=False,
                         platform='macos', existing=False):
    require(platform in PLATFORMS, 'Unknown platform')
    require(run['head_sha'] == sha and run['id'] == run_id and run['run_attempt'] == attempt,
            'CI identity or attempt differs from the requested source')
    require(run['repository']['full_name'] == repo and run['head_repository']['full_name'] == repo
            and run['event'] in ('push', 'workflow_dispatch')
            and run['path'] == '.github/workflows/ci.yml', 'Wrong CI provenance')
    # A queued or failed unrelated platform cannot invalidate a qualified kit.
    # An explicit cancellation still prevents a new publication. Previously
    # published bytes remain verifiable through their exact historical attempt.
    if not existing:
        require(run['status'] in ('queued', 'in_progress', 'completed', 'waiting', 'pending')
                and run['conclusion'] in (None, 'success', 'failure', 'timed_out'),
                'CI run is not eligible for publication')
        publishers = [j for j in jobs if j['name'] == f'publish-preview ({platform})']
        require(len(publishers) == 1, 'Platform publisher is missing or ambiguous')
        publisher = publishers[0]
        require(publisher['status'] == 'in_progress' or
                (publisher['status'] == 'completed' and publisher['conclusion'] == 'success') or
                (recover_publisher and publisher['status'] == 'completed'
                 and publisher['conclusion'] == 'failure'), 'Platform publisher is not eligible')
    spec = PLATFORMS[platform]
    matrix = {name: successful_job(jobs, name) for name in spec['jobs']}
    tsan = successful_job(jobs, f'ThreadSanitizer ({TSAN_RUNNERS[platform]})')
    require_steps(tsan, (TSAN_STEP,))
    job = matrix[spec['package_job']]
    require_steps(job, spec['package_steps'])
    attestors = [row for row in jobs if row['name'] == f'attest-preview ({platform})']
    if attestors:
        require(len(attestors) == 1 and attestors[0]['status'] == 'completed'
                and attestors[0]['conclusion'] == 'success', 'Platform attestation job is not qualified')
        require_steps(attestors[0], ATTESTATION_STEPS)
    else:
        # Immutable earlier tags performed attestation inside the packaging job.
        require_steps(job, (spec['inline_attestation'],))


def qualification(run, jobs, artifacts, repo, sha, run_id, attempt, recover_publisher=False,
                  platform='macos', existing=False):
    source_qualification(run, jobs, repo, sha, run_id, attempt, recover_publisher, platform, existing)
    require(artifacts is not None and len(artifacts) == 1
            and {a['name'] for a in artifacts} == artifact_names(run_id, attempt, platform),
            'Qualified platform artifact is missing or ambiguous')
    for artifact in artifacts:
        require(not artifact['expired'] and artifact['workflow_run']['id'] == run_id
                and artifact['workflow_run']['head_sha'] == sha,
                'Artifact does not belong to this qualified run')


def artifact_names(run_id, attempt, platform=None):
    return {f"{spec['artifact']}-{run_id}-{attempt}" for name, spec in PLATFORMS.items()
            if platform is None or name == platform}


def verify_windows_assets(directory, version, core, sha, run_id, attempt):
    stem = f'shin-desktop-{version}-windows-AMD64'
    names = {stem + suffix for suffix in ('.zip', '.zip.sha256', '.msi', '.msi.sha256')}
    require({p.name for p in directory.iterdir()} == names | {'windows-qualification.json'},
            'Expected qualified Windows ZIP, MSI, checksums and receipt')
    expected = {}
    for name in names:
        path = directory / name
        require(0 < path.stat().st_size <= 128 * 1024 * 1024, 'Windows asset exceeds release bound')
        expected[name] = 'sha256:' + hashlib.sha256(path.read_bytes()).hexdigest()
    for suffix in ('.zip', '.msi'):
        name = stem + suffix
        require((directory / (name + '.sha256')).read_text() in
                (f'{expected[name][7:]}  {name}', f'{expected[name][7:]}  {name}\n'), 'Windows checksum mismatch')
    require((directory / (stem + '.msi')).read_bytes()[:8] == bytes.fromhex('d0cf11e0a1b11ae1'),
            'Invalid Windows Installer database')
    receipt = json.loads((directory / 'windows-qualification.json').read_text())
    require(receipt == dict(schema_version='shin.windows-qualification.v1', version=version, core_version=core,
                           render_scope='headless',
                           source_sha=sha, run_id=run_id, attempt=attempt, assets=expected,
                           checks=['msi-metadata', 'msi-payload', 'archive-inventory', 'unelevated-runtime', 'installed-update-preflight']),
            'Windows qualification receipt differs from this source, attempt or package')
    with zipfile.ZipFile(directory / (stem + '.zip')) as kit:
        prefix = stem + '/'
        entries = kit.infolist()
        require(len(entries) <= 2048 and len({i.filename for i in entries}) == len(entries),
                'Duplicate or excessive Windows archive members')
        require(all(i.filename.startswith(prefix) and '..' not in Path(i.filename).parts
                    and '\\' not in i.filename and ':' not in i.filename
                    and (i.external_attr >> 16) & 0o170000 != 0o120000 for i in entries), 'Unsafe Windows kit paths')
        require(sum(i.file_size for i in entries) <= 512 * 1024 * 1024, 'Windows payload exceeds release bound')
        manifest = json.loads(kit.read(prefix + 'shin-kit.json'))
        require(manifest['schema_version'] == 'shin.local-kit.v1' and manifest['version'] == version
                and manifest['core_version'] == core, 'Windows kit component identity mismatch')
        paths = [row['path'] for row in manifest['files']]
        require(0 < len(paths) <= 1024 and len(set(paths)) == len(paths), 'Invalid Windows inventory')
        require({prefix + p for p in paths} | {prefix + 'shin-kit.json'} ==
                {i.filename for i in entries if not i.is_dir()}, 'Unlisted Windows payload')
        require({'bin/shin-ce.exe', 'bin/shin-context.exe', 'bin/shin-observer.exe', 'bin/shin-mcp.exe',
                 'bin/shin-tray.exe', 'bin/vcruntime140.dll', 'bin/msvcp140.dll'} <= set(paths),
                'Incomplete Windows runtime')
        for row in manifest['files']:
            require(not Path(row['path']).is_absolute(), 'Unsafe Windows manifest path')
            value = kit.read(prefix + row['path'])
            require(len(value) == row['size'] and hashlib.sha256(value).hexdigest() == row['sha256'],
                    'Windows manifest hash mismatch')
    expected['windows-qualification.json'] = 'sha256:' + hashlib.sha256((directory / 'windows-qualification.json').read_bytes()).hexdigest()
    return expected


def verify_assets(directory, version, core):
    name = f'shin-local-{version}-macos-arm64.zip'
    require({p.name for p in directory.iterdir()} == platform_assets('macos', version),
            'Expected the qualified kit, updater, both checksums and installer')
    archive = directory / name
    require(archive.stat().st_size <= 128 * 1024 * 1024, 'Archive exceeds the release bound')
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    require((directory / (name + '.sha256')).read_text() in (f'{digest}  {name}', f'{digest}  {name}\n'),
            'Archive checksum mismatch')
    require(f"version='{version}'" in (directory / 'install.sh').read_text(), 'Installer version mismatch')
    with zipfile.ZipFile(archive) as kit:
        prefix = f'shin-local-{version}-macos-arm64/'
        require(all(n.startswith(prefix) and '..' not in Path(n).parts for n in kit.namelist()), 'Unsafe kit paths')
        manifest = json.loads(kit.read(prefix + 'shin-kit.json'))
        require(manifest['version'] == version and manifest['core_version'] == core, 'Kit component identity mismatch')
        require(0 < len(manifest['files']) <= 1024, 'Invalid kit inventory')
        for row in manifest['files']:
            info = kit.getinfo(prefix + row['path'])
            require(info.file_size <= 128 * 1024 * 1024, 'Kit file exceeds the release bound')
            value = kit.read(info)
            require(len(value) == row['size'] and hashlib.sha256(value).hexdigest() == row['sha256'],
                    'Kit manifest hash mismatch')
    updater_name = MACOS_UPDATER
    updater = directory / updater_name
    updater_hash = hashlib.sha256(updater.read_bytes()).hexdigest()
    require(updater.stat().st_size <= 64 * 1024 * 1024 and
            (directory / (updater_name + '.sha256')).read_text() in
            (f'{updater_hash}  {updater_name}', f'{updater_hash}  {updater_name}\n'), 'Updater checksum mismatch')
    with zipfile.ZipFile(archive) as kit, zipfile.ZipFile(updater) as envelope:
        root = 'shin-updater-v1/'
        value = envelope.read(root + 'shin-updater.json')
        manifest = json.loads(value)
        require(manifest['schema_version'] == 'shin.updater.v1' and manifest['protocol'] == 1
                and manifest['version'] == version, 'Updater protocol/version mismatch')
        require(value == kit.read(prefix + 'shin-updater.json'), 'Updater differs from qualified kit')
        expected_paths = {root + 'shin-updater.json', *(root + row['path'] for row in manifest['files'])}
        directories = {'shin-updater-v1/'}
        for row in manifest['files']:
            directories.update(root + str(parent) + '/' for parent in Path(row['path']).parents if str(parent) != '.')
        expected_paths |= directories
        require(len(envelope.namelist()) == len(expected_paths) and set(envelope.namelist()) == expected_paths,
                'Unexpected updater inventory')
        require(root + 'bin/shin-updater' in expected_paths, 'Missing updater executable')
        for row in manifest['files']:
            require(not Path(row['path']).is_absolute() and '..' not in Path(row['path']).parts, 'Unsafe updater path')
            payload = envelope.read(root + row['path'])
            require(len(payload) == row['size'] and hashlib.sha256(payload).hexdigest() == row['sha256']
                    and payload == kit.read(prefix + row['path']), 'Updater payload differs from qualified kit')
    return {p.name: 'sha256:' + hashlib.sha256(p.read_bytes()).hexdigest() for p in directory.iterdir()}


def release_matches(receipt, sha, expected, complete=True):
    require(receipt['source_sha'] == sha, 'Existing release targets different source')
    assets = receipt['assets']
    require(len({a['name'] for a in assets}) == len(assets), 'Duplicate release assets')
    for asset in assets:
        require(asset['name'] in expected and asset['state'] == 'uploaded'
                and asset['digest'] == expected[asset['name']], 'Existing release assets differ; no replacement allowed')
    if complete:
        require({a['name'] for a in assets} == set(expected), 'Release assets are incomplete')


def command(*args, timeout=180):
    result = subprocess.run(list(args), check=True, capture_output=True, text=True, timeout=timeout)
    require(len(result.stdout) <= 4 * 1024 * 1024, 'GitHub response exceeds the publication bound')
    return result.stdout


def download(destination, *args):
    """Retry reads in fresh staging; never replay release mutations."""
    require(args[:3] in (('gh', 'release', 'download'), ('gh', 'run', 'download')),
            'Only GitHub downloads may be retried')
    require(not destination.exists() and not destination.is_symlink(), 'Download destination already exists')
    deadline = time.monotonic() + 180
    failure = None
    attempts = 0
    for attempt in range(3):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        attempts += 1
        try:
            with tempfile.TemporaryDirectory(prefix='download-', dir=destination.parent) as staging:
                payload = Path(staging) / 'payload'
                command(*args, '--dir', str(payload), timeout=remaining)
                require(payload.is_dir() and not payload.is_symlink(), 'Download did not produce a directory')
                payload.rename(destination)
            return
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            failure = error
            remaining = deadline - time.monotonic()
            if attempt < 2 and remaining > 0:
                time.sleep(min(attempt + 1, remaining))
    detail = getattr(failure, 'stderr', None) or str(failure or 'Read deadline exceeded')
    if isinstance(detail, bytes):
        detail = detail.decode('utf-8', errors='replace')
    detail = re.sub(r'https?://\S+', '[URL]', detail)
    detail = ''.join(c for c in detail[-2048:] if c.isprintable() or c == '\n').strip()
    raise ValueError(f'GitHub download failed after {attempts} attempts: {detail}') from None


def mutation(*args):
    """Attempt once; callers must confirm the outcome with a separate read."""
    try:
        command(*args)
    except subprocess.SubprocessError as error:
        detail = getattr(error, 'stderr', None) or str(error)
        if isinstance(detail, bytes):
            detail = detail.decode('utf-8', errors='replace')
        # Preserve CLI/API failures without terminal escapes or unbounded logs.
        return ''.join(c for c in detail[-4096:] if c.isprintable() or c == '\n').strip()
    return ''


def macos_payload_order(version):
    # Another platform may have made the tag public already. Installed launchers
    # offer an update as soon as the updater ZIP and its checksum are visible.
    # Confirm the full kit first, then complete that pair.
    kit = f'shin-local-{version}-macos-arm64.zip'
    return ['install.sh', kit + '.sha256', MACOS_UPDATER, kit, MACOS_UPDATER + '.sha256']


def platform_assets(platform, version):
    if platform == 'macos':
        return set(macos_payload_order(version))
    if platform == 'windows':
        stem = f'shin-desktop-{version}-windows-AMD64'
        return {stem + suffix for suffix in ('.zip', '.zip.sha256', '.msi', '.msi.sha256')} | {'windows-qualification.json'}
    name = f'shin-terminal-{version}-linux-x86_64.tar.gz'
    return {name, name + '.sha256', 'linux-qualification.json'}


def verify_linux_assets(directory, version, core, sha, run_id, attempt):
    from linux_package import CHECKS, qualification_receipt, verify_archive
    require({p.name for p in directory.iterdir()} == platform_assets('linux', version),
            'Expected qualified Linux archive, checksum and receipt')
    archive = directory / f'shin-terminal-{version}-linux-x86_64.tar.gz'
    manifest = verify_archive(archive, version, core)
    expected = {p.name: 'sha256:' + hashlib.sha256(p.read_bytes()).hexdigest()
                for p in directory.iterdir() if p.name != 'linux-qualification.json'}
    receipt = json.loads((directory / 'linux-qualification.json').read_text())
    require(receipt == qualification_receipt(archive, manifest, sha, run_id, attempt, receipt['runtime'], CHECKS),
            'Linux qualification receipt differs from this source, attempt or package')
    expected['linux-qualification.json'] = 'sha256:' + hashlib.sha256((directory / 'linux-qualification.json').read_bytes()).hexdigest()
    return expected


def marker_name(platform):
    return f'shin-preview-{platform}.json'


def marker(repo, sha, version, core, platform, run_id, attempt, assets, package_attempt=None):
    proof = dict(schema_version='shin.preview-platform.v1', repository=repo, source_sha=sha,
                 version=version, core_version=core, platform=platform, run_id=run_id, attempt=attempt,
                 assets=assets)
    if package_attempt is not None and package_attempt != attempt:
        proof['package_attempt'] = package_attempt
    return proof


def marker_bytes(value):
    return (json.dumps(value, indent=2, sort_keys=True) + '\n').encode()


def package_assets(directory, version, core, sha, run_id, attempt, platform):
    if platform == 'macos':
        return verify_assets(directory, version, core)
    if platform == 'windows':
        return verify_windows_assets(directory, version, core, sha, run_id, attempt)
    return verify_linux_assets(directory, version, core, sha, run_id, attempt)


def source_identity(repo, sha, tag, run_id, attempt, source_root, platform):
    require(platform in PLATFORMS, 'Unknown platform')
    require(re.fullmatch(r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+', repo), 'Invalid repository')
    require(re.fullmatch(r'[0-9a-f]{40}', sha) and re.fullmatch('v' + VERSION, tag), 'Invalid source or preview tag')
    require(run_id > 0 and attempt > 0, 'Invalid CI operation')
    root = Path(source_root).resolve() if source_root else Path(__file__).resolve().parents[1]
    version = tag[1:]
    core = (root / 'VERSION').read_text().strip()
    require((root / 'observer/VERSION').read_text().strip() == version, 'Tag differs from Observer VERSION')
    require(command('git', '-C', str(root), 'rev-parse', 'HEAD').strip() == sha, 'Checkout differs from CI source')
    return root, version, core


def prepare_marker(directory, repo, sha, tag, run_id, attempt, source_root=None, platform='macos'):
    """Create the canonical receipt after exact-package checks, before CI signs it."""
    _, version, core = source_identity(repo, sha, tag, run_id, attempt, source_root, platform)
    # CPack also leaves intermediate directories here. Qualify exactly the
    # files selected for upload, as the publisher does after artifact download.
    with tempfile.TemporaryDirectory(prefix='shin-platform-receipt-') as folder:
        staging = Path(folder)
        for name in platform_assets(platform, version):
            source = directory / name
            require(source.is_file() and not source.is_symlink() and 0 < source.stat().st_size <= 128 * 1024 * 1024,
                    'Missing or oversized platform asset: ' + name)
            shutil.copyfile(source, staging / name)
        assets = package_assets(staging, version, core, sha, run_id, attempt, platform)
    path = directory / marker_name(platform)
    path.write_bytes(marker_bytes(marker(repo, sha, version, core, platform, run_id, attempt, assets)))
    return path


def verify_attestation(path, repo, sha, tag):
    # gh verifies the signature and certificate identities, including the exact
    # source and signer commits. The signed bytes bind the run, attempt and all
    # package hashes without trusting mutable release metadata alone.
    try:
        verified = json.loads(command('gh', 'attestation', 'verify', str(path), '--repo', repo,
            '--signer-workflow', repo + '/.github/workflows/ci.yml', '--signer-digest', sha,
            '--source-digest', sha, '--source-ref', 'refs/tags/' + tag,
            '--deny-self-hosted-runners', '--format', 'json'))
    except subprocess.SubprocessError:
        raise ValueError('Platform attestation could not be verified; source fixes require a new preview') from None
    require(isinstance(verified, list) and 0 < len(verified) <= 64, 'No verified platform attestation')


def read_platform_marker(directory, platform):
    path = directory / marker_name(platform)
    require(path.is_file() and not path.is_symlink() and 0 < path.stat().st_size <= 32768,
            'Qualified package requires its platform receipt')
    return path, path.read_bytes()


def checked_package_assets(path, raw, version, core, sha, run_id, package_attempt, platform):
    # Existing package validators intentionally accept only the exact payload
    # set. The platform receipt is checked separately.
    path.unlink()
    try:
        return package_assets(path.parent, version, core, sha, run_id, package_attempt, platform)
    finally:
        path.write_bytes(raw)


def prepare_attestation(directory, repo, sha, tag, run_id, attempt, source_root=None, platform='macos'):
    """Recheck the immutable staged kit and bind it to this signing attempt."""
    _, version, core = source_identity(repo, sha, tag, run_id, attempt, source_root, platform)
    path, raw = read_platform_marker(directory, platform)
    package_attempt = json.loads(raw)['attempt']
    require(type(package_attempt) is int and 0 < package_attempt <= attempt, 'Invalid package build attempt')
    assets = checked_package_assets(path, raw, version, core, sha, run_id, package_attempt, platform)
    staged = marker(repo, sha, version, core, platform, run_id, package_attempt, assets)
    require(raw == marker_bytes(staged), 'Staged platform receipt differs from qualified source or package')
    path.write_bytes(marker_bytes(marker(repo, sha, version, core, platform, run_id, attempt, assets,
                                         package_attempt)))
    return path


def signed_package(directory, repo, sha, version, core, platform, run_id, attempt):
    path, raw = read_platform_marker(directory, platform)
    package_attempt = json.loads(raw).get('package_attempt', attempt)
    require(type(package_attempt) is int and 0 < package_attempt <= attempt, 'Invalid package build attempt')
    assets = checked_package_assets(path, raw, version, core, sha, run_id, package_attempt, platform)
    proof = marker(repo, sha, version, core, platform, run_id, attempt, assets, package_attempt)
    require(raw == marker_bytes(proof), 'Platform receipt differs from qualified source or package')
    verify_attestation(path, repo, sha, 'v' + version)
    return {**assets, path.name: 'sha256:' + hashlib.sha256(raw).hexdigest()}, proof


def upload_order(names, platform, version):
    marker = marker_name(platform)
    require(names == platform_assets(platform, version) | {marker}, 'Unexpected platform upload inventory')
    payload = macos_payload_order(version) if platform == 'macos' else sorted(names - {marker})
    return payload + [marker]


def publish(repo, sha, tag, run_id, attempt, source_root=None, recover_publisher=False, platform='macos'):
    root, version, core = source_identity(repo, sha, tag, run_id, attempt, source_root, platform)
    notes = (root / 'docs/releases' / (tag + '.md')).read_text()

    def api(path):
        return json.loads(command('gh', 'api', f'repos/{repo}/{path}'))

    def gate_once(target, target_run, target_attempt, existing=False, artifact_required=True):
        run = api(f'actions/runs/{target_run}/attempts/{target_attempt}')
        page = api(f'actions/runs/{target_run}/attempts/{target_attempt}/jobs?per_page=100')
        require(page['total_count'] == len(page['jobs']), 'CI job list is incomplete')
        selected = None
        if artifact_required:
            artifacts = api(f'actions/runs/{target_run}/artifacts?per_page=100')
            require(artifacts['total_count'] == len(artifacts['artifacts']), 'Artifact list is incomplete')
            selected = [a for a in artifacts['artifacts'] if a['name'] in artifact_names(target_run, target_attempt, target)]
        require(run['head_branch'] == tag, 'Qualification did not run for this preview tag')
        if artifact_required:
            qualification(run, page['jobs'], selected, repo, sha, target_run, target_attempt,
                          recover_publisher, target, existing)
        else:
            source_qualification(run, page['jobs'], repo, sha, target_run, target_attempt,
                                 recover_publisher, target, existing)
        require(api(f'commits/{tag}')['sha'] == sha, 'Release tag moved away from qualified source')
        return selected[0]['name'] if selected else None

    def gate(target, target_run, target_attempt, existing=False, artifact_required=True):
        for retry in range(10):
            try:
                return gate_once(target, target_run, target_attempt, existing, artifact_required)
            except PackageProofPending:
                if retry == 9:
                    raise
                time.sleep(3)  # Read-only metadata convergence, never mutation replay.

    def receipt():
        result = subprocess.run(['gh', 'release', 'view', tag, '--repo', repo, '--json',
                                 'isDraft,isPrerelease,tagName,assets,url,body'], capture_output=True, text=True, timeout=30)
        if result.returncode:
            require('release not found' in result.stderr.lower(), 'Release state is unknown; refusing mutation')
            return None
        value = json.loads(result.stdout)
        require(value['tagName'] == tag, 'Release tag differs from qualified preview')
        # target_commitish is only a tag-creation hint; GitHub ignores it for
        # an existing tag. Resolve the actual release tag on every readback.
        value['source_sha'] = api(f'commits/{tag}')['sha']
        require(value['source_sha'] == sha, 'Release tag moved away from qualified source')
        return value

    # Source proof precedes all downloads. Fresh/interrupted publication also
    # requires the exact Actions artifact before any release mutation; complete
    # published platforms instead retain their signed original package proof.
    gate(platform, run_id, attempt, artifact_required=False)
    with tempfile.TemporaryDirectory(prefix='shin-qualified-release-') as folder:
        directory = Path(folder)
        checked = {}
        def qualified(target, target_run, target_attempt, existing=False, published=False):
            key = (target, target_run, target_attempt)
            if key not in checked:
                artifact = gate(target, target_run, target_attempt, existing, artifact_required=not published)
                destination = directory / f'{target}-{target_run}-{target_attempt}'
                if published:
                    patterns = [arg for name in sorted(platform_assets(target, version) | {marker_name(target)})
                                for arg in ('--pattern', name)]
                    download(destination, 'gh', 'release', 'download', tag, '--repo', repo, *patterns)
                else:
                    download(destination, 'gh', 'run', 'download', str(target_run), '--repo', repo,
                             '--name', artifact)
                assets, proof = signed_package(destination, repo, sha, version, core, target, target_run, target_attempt)
                checked[key] = (destination, assets, proof)
            return checked[key]

        def existing_assets(current):
            allowed = {}
            completed = set()
            if current is None:
                return allowed, completed
            require(current['isPrerelease'], 'Existing release is not a preview')
            require(current['source_sha'] == sha, 'Existing release targets different source')
            names = {a['name'] for a in current['assets']}
            require(len(names) == len(current['assets']), 'Duplicate release assets')
            for target in PLATFORMS:
                name = marker_name(target)
                if name in names:
                    location = Path(tempfile.mkdtemp(prefix='existing-' + target + '-', dir=directory)) / 'receipt'
                    download(location, 'gh', 'release', 'download', tag, '--repo', repo, '--pattern', name)
                    raw = (location / name).read_bytes()
                    require(len(raw) <= 32768, 'Platform receipt exceeds bound')
                    proof = json.loads(raw)
                    require(type(proof.get('run_id')) is int and type(proof.get('attempt')) is int
                            and proof['run_id'] > 0 and proof['attempt'] > 0, 'Invalid platform provenance')
                    _, expected, identity = qualified(target, proof['run_id'], proof['attempt'], True, published=True)
                    require(proof == identity and raw == marker_bytes(identity), 'Existing platform receipt differs from qualified source')
                    allowed.update(expected)
                    require(platform_assets(target, version) | {name} <= names, 'Published platform assets are incomplete')
                    completed.add(target)
                elif names & platform_assets(target, version):
                    # Resume an interrupted same-attempt upload only when its
                    # exact files are still backed by qualified CI artifacts.
                    _, expected, _ = qualified(target, run_id, attempt, target != platform)
                    allowed.update(expected)
            release_matches(current, sha, allowed, complete=False)
            return allowed, completed

        current = receipt()
        allowed, completed = existing_assets(current)
        artifact_required = platform not in completed
        if platform in completed:
            previous = [entry for entry in checked.values() if entry[2]['platform'] == platform]
            require(len(previous) == 1, 'Published platform provenance is ambiguous')
            destination, own, _ = previous[0]
        else:
            destination, own, _ = qualified(platform, run_id, attempt)
        allowed.update(own)
        if current is None:
            body = directory / 'notes.md'
            body.write_text(notes)
            gate(platform, run_id, attempt, artifact_required=artifact_required)
            # The verified tag already exists. Sending --target can make
            # GITHUB_TOKEN fail GitHub's ref/workflow permission checks.
            failure = mutation('gh', 'release', 'create', tag, '--repo', repo, '--draft', '--prerelease',
                               '--title', f'Shin {version} preview', '--notes-file', str(body), '--verify-tag')
            current = receipt()
            require(current is not None and current['isDraft'] and current['isPrerelease'],
                    f'Draft creation did not confirm completion: {failure or "CLI returned success"}')
        release_matches(current, sha, allowed, complete=False)
        uploaded = {a['name'] for a in current['assets']}
        for name in upload_order(set(own), platform, version):
            if name in uploaded:
                continue
            gate(platform, run_id, attempt, artifact_required=artifact_required)
            failure = mutation('gh', 'release', 'upload', tag, '--repo', repo, str(destination / name))
            current = receipt()
            require(current is not None and current['isPrerelease'], 'Release disappeared during upload')
            release_matches(current, sha, allowed, complete=False)
            observed = {a['name'] for a in current['assets']}
            require(name in observed, f'Upload did not confirm completion: {failure or "CLI returned success"}')
            require(uploaded <= observed, 'Previously confirmed release assets disappeared during upload')
            uploaded = observed
        gate(platform, run_id, attempt, artifact_required=artifact_required)
        current = receipt()
        release_matches(current, sha, allowed, complete=False)
        require(set(own) <= {a['name'] for a in current['assets']}, 'Platform assets are incomplete')
        _, completed = existing_assets(current)
        notes += f'\nQualified source: `{sha}`. Platform assets appear independently after their own CI source and exact-archive checks pass.\n'
        notes += '\n| Platform | Availability |\n| --- | --- |\n'
        for target in PLATFORMS:
            notes += f"| {target} | {'Qualified downloads available' if target in completed else 'Not published for this version'} |\n"
        notes += '\nEach `shin-preview-PLATFORM.json` binds its downloads to the exact source, CI run, attempt and SHA-256 values.\n'
        body = directory / 'notes.md'
        body.write_text(notes)
        if not current['isDraft'] and current.get('body') == notes:
            return current['url']
        gate(platform, run_id, attempt, artifact_required=artifact_required)
        failure = mutation('gh', 'release', 'edit', tag, '--repo', repo, '--notes-file', str(body), '--draft=false', '--prerelease')
        current = receipt()
        require(current is not None and not current['isDraft'] and current['isPrerelease'],
                f'Publication did not confirm completion: {failure or "CLI returned success"}')
        require(current.get('body') == notes, f'Release notes update did not confirm completion: {failure or "CLI returned success"}')
        release_matches(current, sha, allowed, complete=False)
        require(set(own) <= {a['name'] for a in current['assets']}, 'Published platform assets are incomplete')
        return current['url']


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('repo', 'sha', 'tag'):
        parser.add_argument('--' + name, required=True)
    parser.add_argument('--platform', choices=PLATFORMS, required=True)
    for name in ('run-id', 'attempt'):
        parser.add_argument('--' + name, type=int, required=True)
    parser.add_argument('--source-root', type=Path, help='Checkout of the exact qualified source commit')
    prepare = parser.add_mutually_exclusive_group()
    prepare.add_argument('--prepare-marker', type=Path, metavar='PACKAGES',
                         help='Prepare a platform receipt for a newly qualified package')
    prepare.add_argument('--prepare-attestation', type=Path, metavar='PACKAGES',
                         help='Validate a staged package and prepare its receipt for attestation')
    parser.add_argument('--recover-publisher', action='store_true', help='Resume this platform publisher after a failed publication')
    args = parser.parse_args()
    if args.prepare_marker is not None:
        require(not args.recover_publisher, 'Marker preparation cannot recover a publisher')
        print(prepare_marker(args.prepare_marker, args.repo, args.sha, args.tag, args.run_id, args.attempt,
                             args.source_root, args.platform))
    elif args.prepare_attestation is not None:
        require(not args.recover_publisher, 'Attestation preparation cannot recover a publisher')
        print(prepare_attestation(args.prepare_attestation, args.repo, args.sha, args.tag, args.run_id, args.attempt,
                                  args.source_root, args.platform))
    else:
        print(publish(args.repo, args.sha, args.tag, args.run_id, args.attempt,
                      args.source_root, args.recover_publisher, args.platform))
