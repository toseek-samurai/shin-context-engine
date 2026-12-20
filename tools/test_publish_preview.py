#!/usr/bin/env python3
"""Offline publication gates and uncertain-outcome readback; no GitHub mutations."""
import copy
import hashlib
import io
import json
from itertools import product
import re
from pathlib import Path
import subprocess
import tempfile
import tarfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

import publish_preview as publisher

SHA = 'b' * 40
REPO = 'fixture/shin'
VERSION = '2.0.5-dev.21'
TAG = 'v' + VERSION


def fixtures(platform='macos', attempt=1, inline_attestation=False):
    run = dict(id=123, head_sha=SHA, head_branch=TAG, run_attempt=attempt, event='push', path='.github/workflows/ci.yml',
               repository={'full_name': REPO}, head_repository={'full_name': REPO},
               status='queued', conclusion=None)
    jobs = [dict(name=name, status='completed', conclusion='success', steps=[])
            for name in sorted(publisher.MATRIX)]
    jobs += [dict(name=f'ThreadSanitizer ({os})', status='completed', conclusion='success',
                  steps=[dict(name='Run ThreadSanitizer', conclusion='success')])
             for os in ('linux', 'macos')]
    for target, spec in publisher.PLATFORMS.items():
        steps = (*spec['package_steps'], spec['inline_attestation']) if inline_attestation else spec['package_steps']
        next(j for j in jobs if j['name'] == spec['package_job'])['steps'] = [
            dict(name=name, conclusion='success') for name in steps]
        if not inline_attestation:
            jobs.append(dict(name=f'attest-preview ({target})', status='completed', conclusion='success',
                             steps=[dict(name=name, conclusion='success') for name in publisher.ATTESTATION_STEPS]))
    jobs += [dict(name=f'publish-preview ({target})',
                  status='in_progress' if target == platform else 'queued', conclusion=None)
             for target in publisher.PLATFORMS]
    artifacts = [dict(name=name, expired=False, workflow_run={'id': 123, 'head_sha': SHA})
                 for name in sorted(publisher.artifact_names(123, attempt, platform))]
    return run, jobs, artifacts


def kit(directory):
    directory.mkdir(parents=True)
    name = f'shin-local-{VERSION}-macos-arm64.zip'
    data = b'independent synthetic kit payload'
    updater_payload = b'independent synthetic updater'
    updater_manifest = dict(schema_version='shin.updater.v1', protocol=1, version=VERSION,
        files=[dict(path='bin/shin-updater', size=len(updater_payload), executable=True,
                    sha256=hashlib.sha256(updater_payload).hexdigest())])
    payloads = {'bin/fixture': data, 'bin/shin-updater': updater_payload,
                'shin-updater.json': json.dumps(updater_manifest).encode()}
    manifest = dict(schema_version='shin.local-kit.v1', version=VERSION, core_version='2.0.5-dev.3',
                    files=[dict(path=path, size=len(value), executable=path.startswith('bin/'),
                                sha256=hashlib.sha256(value).hexdigest()) for path, value in payloads.items()])
    with zipfile.ZipFile(directory / name, 'w') as archive:
        archive.writestr(f'shin-local-{VERSION}-macos-arm64/shin-kit.json', json.dumps(manifest))
        for path, value in payloads.items():
            archive.writestr(f'shin-local-{VERSION}-macos-arm64/' + path, value)
    from package_updater import package
    package(directory / name, directory)
    digest = hashlib.sha256((directory / name).read_bytes()).hexdigest()
    (directory / (name + '.sha256')).write_text(f'{digest}  {name}\n')
    (directory / 'install.sh').write_text(f"version='{VERSION}'\n")


def windows_kit(directory, attempt=1):
    directory.mkdir(parents=True)
    stem = f'shin-desktop-{VERSION}-windows-AMD64'
    paths = ['bin/' + n for n in ('shin-ce.exe', 'shin-context.exe', 'shin-observer.exe',
                                 'shin-mcp.exe', 'shin-tray.exe', 'vcruntime140.dll', 'msvcp140.dll')]
    payload = b'independent synthetic Windows payload'
    manifest = dict(schema_version='shin.local-kit.v1', version=VERSION, core_version='2.0.5-dev.3',
                    files=[dict(path=p, size=len(payload), sha256=hashlib.sha256(payload).hexdigest()) for p in paths])
    with zipfile.ZipFile(directory / (stem + '.zip'), 'w') as kit:
        kit.writestr(stem + '/shin-kit.json', json.dumps(manifest))
        for p in paths:
            kit.writestr(stem + '/' + p, payload)
    (directory / (stem + '.msi')).write_bytes(bytes.fromhex('d0cf11e0a1b11ae1') + b'synthetic MSI header')
    for suffix in ('.zip', '.msi'):
        path = directory / (stem + suffix)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        (directory / (path.name + '.sha256')).write_text(f'{digest}  {path.name}\n')
    assets = {p.name: 'sha256:' + hashlib.sha256(p.read_bytes()).hexdigest() for p in directory.iterdir()}
    receipt = dict(schema_version='shin.windows-qualification.v1', version=VERSION, core_version='2.0.5-dev.3',
                   render_scope='headless',
                   source_sha=SHA, run_id=123, attempt=attempt, assets=assets,
                   checks=['msi-metadata', 'msi-payload', 'archive-inventory', 'unelevated-runtime', 'installed-update-preflight'])
    (directory / 'windows-qualification.json').write_text(json.dumps(receipt))


def linux_kit(directory, attempt=1):
    import linux_package as linux
    directory.mkdir(parents=True)
    name = f'shin-terminal-{VERSION}-linux-x86_64'
    archive = directory / (name + '.tar.gz')
    payload = {path: b'independent synthetic Linux payload' for path in linux.REQUIRED_FILES}
    payload['share/shin-context/VERSION'] = b'2.0.5-dev.3\n'
    payload['share/shin-observer/VERSION'] = (VERSION+'\n').encode()
    manifest = dict(schema_version='shin.terminal-kit.v1', version=VERSION, core_version='2.0.5-dev.3',
                    platform='linux', architecture='x86_64', runtime=linux.RUNTIME,
                    files=[dict(path=p,size=len(b),sha256=hashlib.sha256(b).hexdigest(),executable=p.startswith('bin/'))
                           for p,b in sorted(payload.items())])
    with tarfile.open(archive, 'w:gz') as kit:
        for path,value in [(linux.MANIFEST,json.dumps(manifest).encode()), *payload.items()]:
            item=tarfile.TarInfo(name+'/'+path);item.size=len(value);item.mode=0o755 if path.startswith('bin/') else 0o644
            kit.addfile(item,io.BytesIO(value))
    (directory/(archive.name+'.sha256')).write_text(hashlib.sha256(archive.read_bytes()).hexdigest()+'  '+archive.name+'\n')
    receipt=linux.qualification_receipt(archive,manifest,SHA,123,attempt,
        dict(system='linux',distribution='ubuntu',distribution_version='24.04',architecture='x86_64',glibc='2.39'),linux.CHECKS)
    (directory/'linux-qualification.json').write_text(json.dumps(receipt))


class GitHubFixture:
    def __init__(self, uncertain=False, lose_upload=False, platform='macos'):
        self.run, self.jobs, self.artifact = fixtures(platform)
        self.state = None
        self.calls = []
        self.payloads = {}
        self.artifact_payloads = {}
        self.attestations = set()
        self.history = {}
        self.uncertain, self.lose_upload = uncertain, lose_upload
        self.pending_steps = 0

    def command(self, *args, timeout=180):
        self.calls.append(args)
        if args[0] == 'git':
            return SHA + '\n'
        if args[:3] == ('gh', 'attestation', 'verify'):
            digest = hashlib.sha256(Path(args[3]).read_bytes()).hexdigest()
            if digest not in self.attestations:
                raise subprocess.CalledProcessError(1, args, stderr='No matching verified attestation')
            return '[{}]'
        if args[:2] == ('gh', 'api'):
            endpoint = args[2]
            if '/commits/' in endpoint:
                return json.dumps({'sha': SHA})
            match = re.search(r'/runs/([0-9]+)(?:/attempts/([0-9]+))?', endpoint)
            attempt = int(match[2] or self.run['run_attempt'])
            run, source_jobs = self.history.get(attempt, (self.run, self.jobs))
            if '/jobs?' in endpoint:
                jobs = copy.deepcopy(source_jobs)
                if self.pending_steps:
                    self.pending_steps -= 1
                    next(j for j in jobs if j['name'] == 'native (macos-26, observer)')['steps'] = []
                return json.dumps(dict(total_count=len(jobs), jobs=jobs))
            if '/artifacts?' in endpoint:
                return json.dumps(dict(total_count=len(self.artifact), artifacts=self.artifact))
            return json.dumps(run)
        if args[:3] == ('gh', 'run', 'download'):
            name = args[args.index('--name') + 1]
            target = Path(args[args.index('--dir') + 1])
            if name in self.artifact_payloads:
                target.mkdir(parents=True)
                for path,value in self.artifact_payloads[name].items():(target/path).write_bytes(value)
                return ''
            if name.startswith('shin-desktop-windows-'):
                windows_kit(target, attempt=int(name.rsplit('-', 1)[1]))
            elif name.startswith('shin-terminal-linux-'):
                linux_kit(target, attempt=int(name.rsplit('-', 1)[1]))
            else:
                kit(target)
            platform = next(p for p, spec in publisher.PLATFORMS.items() if name.startswith(spec['artifact']))
            attempt = int(name.rsplit('-', 1)[1])
            assets = publisher.package_assets(target, VERSION, '2.0.5-dev.3', SHA, 123, attempt, platform)
            raw = publisher.marker_bytes(publisher.marker(REPO, SHA, VERSION, '2.0.5-dev.3', platform, 123, attempt, assets))
            (target / publisher.marker_name(platform)).write_bytes(raw)
            self.attestations.add(hashlib.sha256(raw).hexdigest())
            self.artifact_payloads[name]={p.name:p.read_bytes() for p in target.iterdir()}
            return ''
        if args[:3] == ('gh', 'release', 'download'):
            directory = Path(args[args.index('--dir') + 1])
            directory.mkdir(exist_ok=True)
            for index, argument in enumerate(args):
                if argument != '--pattern':
                    continue
                name = args[index + 1]
                if (directory / name).exists():
                    raise subprocess.CalledProcessError(1,args,stderr='file already exists')
                (directory / name).write_bytes(self.payloads[name])
            return ''
        if args[:3] == ('gh', 'release', 'create'):
            if '--target' in args:
                raise subprocess.CalledProcessError(1, args,
                    stderr='HTTP 403: Resource not accessible by integration')
            self.state = dict(isDraft=True, isPrerelease=True, tagName=TAG,
                              targetCommitish='main', assets=[], url='fixture-release',
                              body=Path(args[args.index('--notes-file')+1]).read_text())
        elif args[:3] == ('gh', 'release', 'upload'):
            asset = Path(args[-1])
            if not self.lose_upload:
                self.payloads[asset.name] = asset.read_bytes()
                self.state['assets'].append(dict(name=asset.name, state='uploaded',
                    digest='sha256:' + hashlib.sha256(asset.read_bytes()).hexdigest()))
            if self.lose_upload:
                raise subprocess.CalledProcessError(1, args)
        elif args[:3] == ('gh', 'release', 'edit'):
            self.state['isDraft'] = False
            self.state['body'] = Path(args[args.index('--notes-file')+1]).read_text()
        else:
            raise AssertionError(args)
        if self.uncertain:
            raise subprocess.CalledProcessError(1, args)
        return ''

    def receipt(self, args, **kwargs):
        if args[:3] != ['gh', 'release', 'view']:
            raise AssertionError(args)
        return SimpleNamespace(returncode=0 if self.state else 1,
                               stdout=json.dumps(self.state) if self.state else '', stderr='release not found')


class DownloadReads(unittest.TestCase):
    def test_partial_download_is_retried_in_clean_staging(self):
        locations = []
        def run(*args, timeout=180):
            path = Path(args[args.index('--dir') + 1])
            self.assertFalse(path.exists())
            locations.append(path)
            path.mkdir()
            (path / 'receipt.json').write_text('partial' if len(locations) == 1 else 'verified')
            if len(locations) == 1:
                (path / 'leftover').write_text('must not survive')
                raise subprocess.CalledProcessError(1, args, stderr='HTTP 502: Bad Gateway')
        with tempfile.TemporaryDirectory() as folder, patch.object(publisher, 'command', run), \
                patch.object(publisher.time, 'sleep') as sleep:
            destination = Path(folder) / 'download'
            publisher.download(destination, 'gh', 'release', 'download', TAG)
            self.assertEqual((destination / 'receipt.json').read_text(), 'verified')
            self.assertEqual(list(destination.iterdir()), [destination / 'receipt.json'])
            self.assertEqual(len(set(locations)), 2)
            self.assertTrue(all(not path.exists() for path in locations))
            sleep.assert_called_once_with(1)

    def test_download_failure_is_bounded_and_reports_sanitized_reason(self):
        for error in (subprocess.CalledProcessError(1, ['gh'], stderr='HTTP 502: Bad Gateway https://asset.test/?signed=value\x1b'),
                      subprocess.TimeoutExpired(['gh'], 180)):
            with self.subTest(error=type(error).__name__), tempfile.TemporaryDirectory() as folder, \
                    patch.object(publisher, 'command', side_effect=error) as run, \
                    patch.object(publisher.time, 'sleep') as sleep:
                destination = Path(folder) / 'download'
                with self.assertRaisesRegex(ValueError, 'GitHub download failed after 3 attempts') as caught:
                    publisher.download(destination, 'gh', 'run', 'download', '123')
                self.assertEqual(run.call_count, 3)
                self.assertEqual(sleep.call_count, 2)
                self.assertFalse(destination.exists())
                self.assertEqual(list(Path(folder).iterdir()), [])
                self.assertNotIn('signed=value', str(caught.exception))
                self.assertNotIn('\x1b', str(caught.exception))

    def test_mutations_and_existing_destinations_are_never_retried(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(publisher, 'command') as run:
            for verb in ('create', 'upload', 'edit', 'delete'):
                with self.assertRaises(ValueError):
                    publisher.download(Path(folder) / 'new', 'gh', 'release', verb, TAG)
            with self.assertRaises(ValueError):
                publisher.download(Path(folder), 'gh', 'release', 'download', TAG)
            run.assert_not_called()

    def test_retries_share_the_original_read_deadline(self):
        with tempfile.TemporaryDirectory() as folder, \
                patch.object(publisher, 'command', side_effect=subprocess.TimeoutExpired(['gh'], 180)) as run, \
                patch.object(publisher.time, 'monotonic', side_effect=[0, 0, 181, 181]), \
                patch.object(publisher.time, 'sleep') as sleep:
            with self.assertRaisesRegex(ValueError, 'failed after 1 attempts'):
                publisher.download(Path(folder) / 'download', 'gh', 'run', 'download', '123')
            self.assertEqual(run.call_count, 1)
            self.assertEqual(run.call_args.kwargs['timeout'], 180)
            sleep.assert_not_called()


class Publication(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='shin-publish-source-')
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        (root / 'observer').mkdir()
        (root / 'observer/VERSION').write_text(VERSION)
        (root / 'VERSION').write_text('2.0.5-dev.3')
        (root / 'docs/releases').mkdir(parents=True)
        (root / 'docs/releases' / (TAG + '.md')).write_text('Independent preview fixture.\n')
        replacement = patch.object(publisher, '__file__', str(root / 'tools/publish_preview.py'))
        replacement.start()
        self.addCleanup(replacement.stop)

    def check_gate(self, run, jobs, artifact):
        publisher.qualification(run, jobs, artifact, REPO, SHA, 123, 1)

    def test_matching_matrix_while_publisher_is_running(self):
        self.check_gate(*fixtures())

    def test_immutable_inline_attestation_still_verifies(self):
        self.check_gate(*fixtures(inline_attestation=True))

    def test_publication_refuses_missing_or_failed_separate_attestation(self):
        for platform, spec in publisher.PLATFORMS.items():
            run, jobs, artifacts = fixtures(platform)
            attestor = next(job for job in jobs if job['name'] == f'attest-preview ({platform})')
            package = next(job for job in jobs if job['name'] == spec['package_job'])
            stage = next(step for step in package['steps'] if step['name'] == spec['package_steps'][1])
            with self.subTest(platform=platform):
                with self.assertRaisesRegex(ValueError, spec['inline_attestation']):
                    publisher.qualification(run, [job for job in jobs if job != attestor],
                                            artifacts, REPO, SHA, 123, 1, platform=platform)
                attestor['conclusion'] = 'failure'
                with self.assertRaisesRegex(ValueError, 'attestation job is not qualified'):
                    publisher.qualification(run, jobs, artifacts, REPO, SHA, 123, 1, platform=platform)
                attestor['conclusion'] = 'success'
                for step in [stage, *attestor['steps']]:
                    step['conclusion'] = 'failure'
                    with self.assertRaisesRegex(ValueError, 'Missing package proof'):
                        publisher.qualification(run, jobs, artifacts, REPO, SHA, 123, 1, platform=platform)
                    step['conclusion'] = 'success'
                unsigned = {**artifacts[0], 'name': f'staged-preview-{platform}-123-1'}
                with self.assertRaisesRegex(ValueError, 'Qualified platform artifact'):
                    publisher.qualification(run, jobs, [unsigned], REPO, SHA, 123, 1, platform=platform)

    def test_each_unfinished_failed_or_missing_job_refuses(self):
        for name in publisher.PLATFORMS['macos']['jobs']:
            for status, conclusion in [('queued', None), ('in_progress', None), ('completed', 'failure'),
                                       ('completed', 'cancelled'), ('completed', 'skipped')]:
                with self.subTest(name=name, status=status, conclusion=conclusion):
                    run, jobs, artifact = fixtures()
                    job = next(j for j in jobs if j['name'] == name)
                    job.update(status=status, conclusion=conclusion)
                    with self.assertRaises(ValueError):
                        self.check_gate(run, jobs, artifact)
            run, jobs, artifact = fixtures()
            with self.assertRaises(ValueError):
                self.check_gate(run, [j for j in jobs if j['name'] != name], artifact)

    def test_source_attempt_provenance_and_package_proof(self):
        changes = [lambda r,j,a: r.update(head_sha='c'*40), lambda r,j,a: r.update(run_attempt=2),
                   lambda r,j,a: r.update(event='pull_request'), lambda r,j,a: r.update(path='other.yml'),
                   lambda r,j,a: r.update(conclusion='cancelled'), lambda r,j,a: a[0].update(expired=True),
                   lambda r,j,a: a[0]['workflow_run'].update(head_sha='c'*40),
                   lambda r,j,a: a[0].update(name='shin-local-macos-ARM64-123-2'),
                   lambda r,j,a: r['head_repository'].update(full_name='different/repo'),
                   lambda r,j,a: j.append(copy.deepcopy(next(x for x in j if x['name']=='native (macos-26, core)'))),
                   lambda r,j,a: next(x for x in j if x['name']=='native (macos-26, observer)')['steps'].clear()]
        for change in changes:
            run, jobs, artifact = fixtures()
            change(run, jobs, artifact)
            with self.assertRaises(ValueError):
                self.check_gate(run, jobs, artifact)

    def test_race_check_is_mandatory_for_publication_and_recovery(self):
        for platform, required in [('macos', 'macos'), ('linux', 'linux'), ('windows', 'linux')]:
            run, jobs, _ = fixtures(platform)
            name = f'ThreadSanitizer ({required})'
            for job in jobs:
                if job['name'].startswith('ThreadSanitizer (') and job['name'] != name:
                    job.update(status='queued', conclusion=None)
            def check(rows, **kwargs):
                publisher.source_qualification(run, rows, REPO, SHA, 123, 1, platform=platform, **kwargs)
            check(jobs)
            for fault in ('absent', 'duplicate', 'running', 'failed', 'skipped', 'missing step', 'failed step'):
                rows = copy.deepcopy(jobs)
                gate = next(j for j in rows if j['name'] == name)
                if fault == 'absent': rows.remove(gate)
                if fault == 'duplicate': rows.append(gate)
                if fault == 'running': gate.update(status='in_progress', conclusion=None)
                if fault == 'failed': gate['conclusion'] = 'failure'
                if fault == 'skipped': gate['steps'][0]['conclusion'] = 'skipped'
                if fault == 'missing step': gate['steps'].clear()
                if fault == 'failed step': gate['steps'][0]['conclusion'] = 'failure'
                for mode in ({}, {'recover_publisher': True}, {'existing': True}):
                    with self.subTest(platform=platform, fault=fault, mode=mode), self.assertRaises(ValueError):
                        check(rows, **mode)

    def test_manual_tag_dispatch_preserves_all_publication_gates(self):
        for platform in publisher.PLATFORMS:
            github = GitHubFixture(platform=platform)
            github.run['event'] = 'workflow_dispatch'
            with self.subTest(platform=platform):
                self.assertEqual(self.publish_with(github, platform), 'fixture-release')
        for key, value in [('head_branch', 'main'), ('head_branch', 'other-preview'),
                           ('event', 'repository_dispatch'), ('path', '.github/workflows/release-preview.yml')]:
            github = GitHubFixture()
            github.run['event'] = 'workflow_dispatch'
            github.run[key] = value
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                self.publish_with(github)
            self.assertFalse(any(c[:3] in [('gh', 'release', 'create'), ('gh', 'release', 'upload')]
                                 for c in github.calls))

    def test_each_platform_requires_only_its_own_complete_source_and_archive_proof(self):
        for platform, spec in publisher.PLATFORMS.items():
            run, jobs, artifacts = fixtures(platform)
            for job in jobs:
                if job['name'] in publisher.MATRIX - spec['jobs']:
                    job.update(status='queued', conclusion=None)
            publisher.qualification(run, jobs, artifacts, REPO, SHA, 123, 1, platform=platform)
            for name in spec['jobs']:
                for status, conclusion in [('queued', None), ('completed', 'failure'), ('completed', 'cancelled')]:
                    changed = copy.deepcopy(jobs)
                    next(j for j in changed if j['name'] == name).update(status=status, conclusion=conclusion)
                    with self.subTest(platform=platform, job=name, status=status):
                        with self.assertRaises(ValueError):
                            publisher.qualification(run, changed, artifacts, REPO, SHA, 123, 1, platform=platform)
            changed = copy.deepcopy(jobs)
            next(j for j in changed if j['name'] == spec['package_job'])['steps'][0]['conclusion'] = 'failure'
            with self.assertRaises(ValueError):
                publisher.qualification(run, changed, artifacts, REPO, SHA, 123, 1, platform=platform)
            for altered in ([], artifacts + artifacts):
                with self.assertRaises(ValueError):
                    publisher.qualification(run, jobs, altered, REPO, SHA, 123, 1, platform=platform)

    def test_windows_receipt_binds_packages_source_attempt_and_runtime(self):
        changes = [lambda a, r: r.update(attempt=2), lambda a, r: r.update(source_sha='c'*40),
                   lambda a, r: r.update(core_version='wrong'), lambda a, r: r['checks'].remove('unelevated-runtime'),
                   lambda a, r: r['checks'].remove('installed-update-preflight'),
                   lambda a, r: r.update(render_scope='unverified'),
                   lambda a, r: r.update(assets={}),
                   lambda a, r: (a / f'shin-desktop-{VERSION}-windows-AMD64.msi').write_bytes(b'changed')]
        for change in changes:
            with tempfile.TemporaryDirectory() as folder:
                assets = Path(folder) / 'assets'
                windows_kit(assets)
                self.assertEqual(set(publisher.verify_windows_assets(assets, VERSION, '2.0.5-dev.3', SHA, 123, 1)), publisher.platform_assets('windows', VERSION))
                path = assets / 'windows-qualification.json'
                receipt = json.loads(path.read_text())
                change(assets, receipt)
                path.write_text(json.dumps(receipt))
                with self.assertRaises(ValueError):
                    publisher.verify_windows_assets(assets, VERSION, '2.0.5-dev.3', SHA, 123, 1)

    def test_windows_archive_inventory_is_verified_beyond_receipt_hashes(self):
        for failure in ('extra-file', 'wrong-core', 'changed-file', 'unsafe-path', 'duplicate'):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as folder:
                assets = Path(folder) / 'assets'
                windows_kit(assets)
                name = f'shin-desktop-{VERSION}-windows-AMD64.zip'
                archive = assets / name
                original = archive.read_bytes()
                with zipfile.ZipFile(io.BytesIO(original)) as before, zipfile.ZipFile(archive, 'w') as after:
                    for entry in before.infolist():
                        value = before.read(entry)
                        if failure == 'wrong-core' and entry.filename.endswith('/shin-kit.json'):
                            manifest = json.loads(value); manifest['core_version'] = 'wrong'
                            value = json.dumps(manifest).encode()
                        if failure == 'changed-file' and entry.filename.endswith('/bin/shin-ce.exe'):
                            value += b'changed'
                        after.writestr(entry, value)
                    prefix = f'shin-desktop-{VERSION}-windows-AMD64/'
                    if failure == 'extra-file': after.writestr(prefix + 'unlisted', b'extra')
                    if failure == 'unsafe-path': after.writestr(prefix + '../outside', b'unsafe')
                    if failure == 'duplicate':
                        with self.assertWarns(UserWarning):
                            after.writestr(prefix + 'bin/shin-ce.exe', b'duplicate')
                (assets / (name + '.sha256')).write_text(hashlib.sha256(archive.read_bytes()).hexdigest() + '  ' + name + '\n')
                receipt_file = assets / 'windows-qualification.json'
                receipt = json.loads(receipt_file.read_text())
                receipt['assets'] = {p.name: 'sha256:' + hashlib.sha256(p.read_bytes()).hexdigest()
                                     for p in assets.iterdir() if p != receipt_file}
                receipt_file.write_text(json.dumps(receipt))
                with self.assertRaises(ValueError):
                    publisher.verify_windows_assets(assets, VERSION, '2.0.5-dev.3', SHA, 123, 1)

    def test_windows_gate_is_rechecked_before_making_release_visible(self):
        github = GitHubFixture(platform='windows')
        original = github.command
        def changed(*args, timeout=180):
            result = original(*args)
            if args[:3] == ('gh', 'release', 'upload'):
                next(j for j in github.jobs if j['name'] == 'windows (desktop)')['conclusion'] = 'failure'
            return result
        with patch.object(publisher, 'command', changed), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaises(ValueError):
                publisher.publish(REPO, SHA, TAG, 123, 1, platform='windows')
        self.assertTrue(github.state['isDraft'])
        self.assertFalse(any(c[:3] == ('gh', 'release', 'edit') for c in github.calls))

    def test_gate_precedes_any_download_or_release_mutation(self):
        github = GitHubFixture()
        next(j for j in github.jobs if j['name']=='native (macos-26, core)').update(status='in_progress', conclusion=None)
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaises(ValueError):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertFalse(any(c[:2] == ('gh', 'release') or c[:3] == ('gh','run','download') for c in github.calls))

    def test_delayed_step_metadata_is_refetched_before_download(self):
        github = GitHubFixture()
        github.pending_steps = 2
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt), \
                patch.object(publisher.time, 'sleep') as sleep:
            self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 1), 'fixture-release')
        self.assertEqual(sleep.call_count, 2)
        download = next(i for i,c in enumerate(github.calls) if c[:3] == ('gh','run','download'))
        self.assertEqual(sum(c[:2] == ('gh','api') and '/jobs?' in c[2] for c in github.calls[:download]), 4)
        self.assertEqual(sum(c[:3] == ('gh','release','create') for c in github.calls), 1)

    def test_missing_step_metadata_expires_without_download_or_mutation(self):
        github = GitHubFixture()
        github.pending_steps = 20
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt), \
                patch.object(publisher.time, 'sleep') as sleep:
            with self.assertRaises(publisher.PackageProofPending):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertEqual(sleep.call_count, 9)
        self.assertFalse(any(c[:2] == ('gh','release') or c[:3] == ('gh','run','download') for c in github.calls))

    def test_failed_package_proof_is_not_retried(self):
        github = GitHubFixture()
        next(j for j in github.jobs if j['name'] == 'native (macos-26, observer)')['steps'][0]['conclusion'] = 'failure'
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt), \
                patch.object(publisher.time, 'sleep') as sleep:
            with self.assertRaisesRegex(ValueError, 'Missing package proof'):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        sleep.assert_not_called()
        self.assertFalse(any(c[:2] == ('gh','release') or c[:3] == ('gh','run','download') for c in github.calls))

    def test_failed_unrelated_platform_does_not_block_and_cancelled_run_does(self):
        run, jobs, artifact = fixtures()
        run.update(status='completed', conclusion='failure')
        next(j for j in jobs if j['name'] == 'windows (native)')['conclusion'] = 'failure'
        self.check_gate(run, jobs, artifact)
        run['conclusion'] = 'cancelled'
        with self.assertRaises(ValueError):
            self.check_gate(run, jobs, artifact)

    def test_failed_platform_publisher_requires_explicit_recovery(self):
        run, jobs, artifact = fixtures()
        run.update(status='completed', conclusion='failure')
        next(j for j in jobs if j['name'] == 'publish-preview (macos)').update(status='completed', conclusion='failure')
        with self.assertRaises(ValueError):
            self.check_gate(run, jobs, artifact)
        publisher.qualification(run, jobs, artifact, REPO, SHA, 123, 1, recover_publisher=True)
        next(j for j in jobs if j['name']=='native (macos-26, core)')['conclusion']='failure'
        with self.assertRaises(ValueError):
            publisher.qualification(run, jobs, artifact, REPO, SHA, 123, 1, recover_publisher=True)

    def test_source_tag_is_required_before_download(self):
        github = GitHubFixture()
        github.run['head_branch'] = 'main'
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaisesRegex(ValueError, 'preview tag'):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertFalse(any(c[:2] == ('gh','release') or c[:3] == ('gh','run','download') for c in github.calls))

    def test_recovery_publishes_exact_qualified_source_without_rebuilding(self):
        github = GitHubFixture()
        github.run.update(status='completed', conclusion='failure')
        next(j for j in github.jobs if j['name']=='publish-preview (macos)').update(status='completed', conclusion='failure')
        source = Path(publisher.__file__).parents[1]
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 1, source_root=source,
                                              recover_publisher=True), 'fixture-release')
        self.assertEqual(sum(c[:3] == ('gh','run','download') for c in github.calls), 1)
        self.assertIn(('git', '-C', str(source.resolve()), 'rev-parse', 'HEAD'), github.calls)

    def test_uncertain_mutations_are_read_back_without_replay(self):
        github = GitHubFixture(uncertain=True)
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 1), 'fixture-release')
            before = len(github.calls)
            self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 1), 'fixture-release')
        self.assertEqual(sum(c[:3] == ('gh','release','create') for c in github.calls), 1)
        self.assertEqual(sum(c[:3] == ('gh','release','upload') for c in github.calls), 6)
        self.assertEqual(sum(c[:3] == ('gh','release','edit') for c in github.calls), 1)
        self.assertFalse(any(c[:3] in (('gh','release','upload'), ('gh','release','edit'), ('gh','release','create')) for c in github.calls[before:]))

    def test_unconfirmed_upload_keeps_draft(self):
        github = GitHubFixture(lose_upload=True)
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaises(ValueError):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertTrue(github.state['isDraft'])
        self.assertEqual(sum(c[:3] == ('gh','release','upload') for c in github.calls), 1)
        self.assertFalse(any(c[:3] == ('gh','release','edit') for c in github.calls))

    def test_failed_creation_reports_api_error_without_retry_or_upload(self):
        github = GitHubFixture()
        original = github.command
        def denied(*args, timeout=180):
            if args[:3] == ('gh', 'release', 'create'):
                github.calls.append(args)
                raise subprocess.CalledProcessError(1, args,
                    stderr='HTTP 403: Resource not accessible by integration')
            return original(*args)
        with patch.object(publisher, 'command', denied), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaisesRegex(ValueError, 'Draft creation.*HTTP 403: Resource not accessible'):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertIsNone(github.state)
        self.assertEqual(sum(c[:3] == ('gh', 'release', 'create') for c in github.calls), 1)
        self.assertFalse(any(c[:3] == ('gh', 'release', 'upload') for c in github.calls))

    def test_changed_existing_release_is_never_overwritten(self):
        github = GitHubFixture()
        github.state = dict(isDraft=True, isPrerelease=True, tagName=TAG, targetCommitish=SHA,
                            assets=[dict(name='foreign', state='uploaded', digest='sha256:'+'a'*64)])
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            with self.assertRaises(ValueError):
                publisher.publish(REPO, SHA, TAG, 123, 1)
        self.assertFalse(any(c[:2] == ('gh','release') for c in github.calls))

    def test_archive_checksum_and_manifest_are_checked(self):
        with tempfile.TemporaryDirectory() as folder:
            assets = Path(folder) / 'assets'
            kit(assets)
            publisher.verify_assets(assets, VERSION, '2.0.5-dev.3')
            archive = assets / f'shin-local-{VERSION}-macos-arm64.zip'
            archive.write_bytes(archive.read_bytes() + b'changed')
            with self.assertRaises(ValueError):
                publisher.verify_assets(assets, VERSION, '2.0.5-dev.3')

    def test_updater_must_be_complete_and_match_the_qualified_kit(self):
        for failure in ('missing', 'checksum', 'different-payload'):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as folder:
                assets = Path(folder) / 'assets'
                kit(assets)
                updater = assets / 'shin-updater-v1-macos-arm64.zip'
                if failure == 'missing':
                    updater.unlink()
                elif failure == 'checksum':
                    updater.write_bytes(updater.read_bytes() + b'changed')
                else:
                    original = updater.read_bytes()
                    with zipfile.ZipFile(io.BytesIO(original)) as before, zipfile.ZipFile(updater, 'w') as after:
                        for entry in before.infolist():
                            payload = before.read(entry)
                            after.writestr(entry, b'changed updater' if entry.filename.endswith('/bin/shin-updater') else payload)
                    checksum = hashlib.sha256(updater.read_bytes()).hexdigest()
                    (assets / (updater.name + '.sha256')).write_text(f'{checksum}  {updater.name}\n')
                with self.assertRaises(ValueError):
                    publisher.verify_assets(assets, VERSION, '2.0.5-dev.3')

    def publish_with(self, github, platform='macos'):
        with patch.object(publisher, 'command', github.command), patch.object(publisher.subprocess, 'run', github.receipt):
            return publisher.publish(REPO, SHA, TAG, 123, github.run['run_attempt'], platform=platform)

    def test_final_receipt_download_recovers_without_replaying_uploads(self):
        github = GitHubFixture()
        failures = []
        def flaky(*args, timeout=180):
            if args[:3] == ('gh', 'release', 'download') and not failures:
                failures.append(args)
                location = Path(args[args.index('--dir') + 1])
                location.mkdir()
                (location / 'shin-preview-macos.json').write_text('partial')
                raise subprocess.CalledProcessError(1, args, stderr='HTTP 502: Bad Gateway')
            return github.command(*args)
        with patch.object(publisher, 'command', flaky), patch.object(publisher.subprocess, 'run', github.receipt), \
                patch.object(publisher.time, 'sleep') as sleep:
            self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 1), 'fixture-release')
        self.assertEqual(len(failures), 1)
        sleep.assert_called_once_with(1)
        uploads = [c[-1].split('/')[-1] for c in github.calls if c[:3] == ('gh', 'release', 'upload')]
        self.assertEqual(len(uploads), len(set(uploads)))
        self.assertFalse(github.state['isDraft'])
        self.assertIn('macos | Qualified downloads available', github.state['body'])

    def test_existing_tag_is_authority_instead_of_target_creation_hint(self):
        github = GitHubFixture(platform='linux')
        self.assertEqual(self.publish_with(github, 'linux'), 'fixture-release')
        self.assertEqual(github.state['targetCommitish'], 'main')
        create = [c for c in github.calls if c[:3] == ('gh', 'release', 'create')]
        self.assertEqual(len(create), 1)
        self.assertIn('--verify-tag', create[0])
        self.assertNotIn('--target', create[0])
        self.assertEqual(self.publish_with(github, 'linux'), 'fixture-release')

    def test_different_release_tag_or_moved_tag_in_readback_refuses_mutation(self):
        for failure in ('wrong-tag', 'moved-tag'):
            with self.subTest(failure=failure):
                github = GitHubFixture(platform='linux')
                self.publish_with(github, 'linux')
                before = len(github.calls)
                original = github.command
                if failure == 'wrong-tag':
                    github.state['tagName'] = 'v2.0.5-dev.20'
                else:
                    def moved(*args, timeout=180):
                        if args[:2] == ('gh', 'api') and '/commits/' in args[2]:
                            github.calls.append(args)
                            return json.dumps({'sha': 'c' * 40})
                        return original(*args)
                    github.command = moved
                with self.assertRaisesRegex(ValueError, 'tag differs|tag moved'):
                    self.publish_with(github, 'linux')
                self.assertFalse(any(c[:3] in (('gh','release','create'), ('gh','release','upload'),
                                               ('gh','release','edit')) for c in github.calls[before:]))

    def test_windows_publishes_while_arm_is_queued_then_macos_appends_immutably(self):
        github = GitHubFixture(platform='windows')
        for job in github.jobs:
            if job['name'].startswith('native (macos'):
                job.update(status='queued', conclusion=None)
        self.assertEqual(self.publish_with(github, 'windows'), 'fixture-release')
        previous = copy.deepcopy(github.state['assets'])
        self.assertFalse(github.state['isDraft'])
        self.assertTrue(set(publisher.platform_assets('windows', VERSION)) <= set(github.payloads))
        self.assertFalse(any('macos-arm64.zip' == n for n in github.payloads))
        for job in github.jobs:
            if job['name'].startswith('native (macos'):
                job.update(status='completed', conclusion='success')
            if job['name']=='publish-preview (macos)':job.update(status='in_progress', conclusion=None)
        github.artifact += fixtures('macos')[2]
        self.assertEqual(self.publish_with(github), 'fixture-release')
        self.assertTrue(all(asset in github.state['assets'] for asset in previous))
        self.assertEqual(sum(c[:3] == ('gh','release','create') for c in github.calls), 1)
        self.assertEqual(len(github.state['assets']), 12)

    def test_platform_marker_preserves_previous_successful_attempt(self):
        github = GitHubFixture(platform='windows')
        self.publish_with(github, 'windows')
        previous = copy.deepcopy(github.state['assets'])
        github.history[1] = (copy.deepcopy(github.run), copy.deepcopy(github.jobs))
        github.run, github.jobs, mac_artifacts = fixtures('macos', attempt=2)
        github.artifact += mac_artifacts
        self.assertEqual(self.publish_with(github), 'fixture-release')
        self.assertTrue(all(asset in github.state['assets'] for asset in previous))
        self.assertEqual(json.loads(github.payloads['shin-preview-windows.json'])['attempt'], 1)
        self.assertEqual(json.loads(github.payloads['shin-preview-macos.json'])['attempt'], 2)

    def test_signed_published_platform_survives_deleted_or_expired_actions_artifacts(self):
        for platform in publisher.PLATFORMS:
            for old_artifact in ('deleted', 'expired'):
                with self.subTest(platform=platform, artifact=old_artifact):
                    github = GitHubFixture(platform=platform)
                    self.publish_with(github, platform)
                    before = copy.deepcopy(github.state['assets'])
                    github.history[1] = copy.deepcopy((github.run, github.jobs))
                    old = copy.deepcopy(github.artifact)
                    for entry in old:
                        entry['expired'] = True
                    github.run, github.jobs, github.artifact = fixtures(platform, attempt=2)
                    if old_artifact == 'expired':
                        github.artifact += old
                    github.calls.clear()
                    self.publish_with(github, platform)
                    self.assertEqual(github.state['assets'], before)
                    self.assertEqual(json.loads(github.payloads[publisher.marker_name(platform)])['attempt'], 1)
                    self.assertFalse(any(c[:3] == ('gh', 'run', 'download') for c in github.calls))
                    self.assertTrue(any(c[:3] == ('gh', 'attestation', 'verify') for c in github.calls))

    def test_foreign_platform_can_append_after_previous_actions_artifact_is_gone(self):
        github = GitHubFixture(platform='windows')
        self.publish_with(github, 'windows')
        before = copy.deepcopy(github.state['assets'])
        github.history[1] = copy.deepcopy((github.run, github.jobs))
        github.run, github.jobs, github.artifact = fixtures('macos', attempt=2)
        github.calls.clear()
        self.publish_with(github, 'macos')
        self.assertTrue(all(asset in github.state['assets'] for asset in before))
        self.assertEqual(json.loads(github.payloads['shin-preview-windows.json'])['attempt'], 1)
        self.assertEqual(json.loads(github.payloads['shin-preview-macos.json'])['attempt'], 2)
        downloads = [c for c in github.calls if c[:3] == ('gh', 'run', 'download')]
        self.assertEqual(len(downloads), 1)
        self.assertIn('shin-local-macos-ARM64-123-2', downloads[0])

    def test_signature_is_required_and_bound_to_exact_source_workflow_and_tag(self):
        github = GitHubFixture()
        self.publish_with(github)
        call = next(c for c in github.calls if c[:3] == ('gh', 'attestation', 'verify'))
        for flag, value in (
            ('--repo', REPO), ('--signer-workflow', REPO + '/.github/workflows/ci.yml'),
            ('--signer-digest', SHA), ('--source-digest', SHA), ('--source-ref', 'refs/tags/' + TAG),
            ('--format', 'json'),
        ):
            self.assertEqual(call[call.index(flag) + 1], value)
        self.assertIn('--deny-self-hosted-runners', call)
        github.attestations.clear()
        github.calls.clear()
        with self.assertRaisesRegex(ValueError, 'attestation could not be verified'):
            self.publish_with(github)
        self.assertFalse(any(c[:3] in [('gh', 'release', verb) for verb in ('create', 'upload', 'edit')]
                             for c in github.calls))

    def test_unverified_fresh_artifact_never_creates_or_uploads_a_release(self):
        for response in ('[]', '{}', 'timeout'):
            with self.subTest(response=response):
                github = GitHubFixture()
                original = github.command
                def command(*args, **kwargs):
                    if args[:3] == ('gh', 'attestation', 'verify'):
                        if response == 'timeout':
                            raise subprocess.TimeoutExpired(args, 180)
                        return response
                    return original(*args, **kwargs)
                with patch.object(publisher, 'command', command), \
                        patch.object(publisher.subprocess, 'run', github.receipt):
                    with self.assertRaises(ValueError):
                        publisher.publish(REPO, SHA, TAG, 123, 1)
                self.assertIsNone(github.state)

    def test_coordinated_release_payload_receipt_and_digest_tamper_still_needs_signature(self):
        github = GitHubFixture()
        self.publish_with(github)
        github.payloads['install.sh'] += b'# changed after qualification\n'
        proof = json.loads(github.payloads['shin-preview-macos.json'])
        proof['assets']['install.sh'] = 'sha256:' + hashlib.sha256(github.payloads['install.sh']).hexdigest()
        github.payloads['shin-preview-macos.json'] = publisher.marker_bytes(proof)
        for entry in github.state['assets']:
            entry['digest'] = 'sha256:' + hashlib.sha256(github.payloads[entry['name']]).hexdigest()
        github.calls.clear()
        with self.assertRaisesRegex(ValueError, 'attestation could not be verified'):
            self.publish_with(github)
        self.assertFalse(any(c[:3] == ('gh', 'release', 'upload') for c in github.calls))

    def test_historical_signature_path_cannot_bypass_fresh_artifact_gate(self):
        for platform in publisher.PLATFORMS:
            run, jobs, _ = fixtures(platform)
            for existing in (False, True):
                with self.subTest(platform=platform, existing=existing), self.assertRaisesRegex(ValueError, 'artifact is missing'):
                    publisher.qualification(run, jobs, None, REPO, SHA, 123, 1, platform=platform, existing=existing)

    def test_completed_publication_needs_no_transient_artifact_even_on_original_attempt(self):
        for platform in publisher.PLATFORMS:
            with self.subTest(platform=platform):
                github = GitHubFixture(platform=platform)
                self.publish_with(github, platform)
                before = copy.deepcopy(github.state['assets'])
                github.artifact.clear()
                github.calls.clear()
                self.publish_with(github, platform)
                self.assertEqual(github.state['assets'], before)
                self.assertFalse(any(c[:3] == ('gh', 'run', 'download') for c in github.calls))

    def test_missing_signature_or_historical_source_failure_refuses_foreign_append(self):
        for failure in ('signature', 'source-job', 'package-step'):
            with self.subTest(failure=failure):
                github = GitHubFixture(platform='windows')
                self.publish_with(github, 'windows')
                github.history[1] = copy.deepcopy((github.run, github.jobs))
                github.run, github.jobs, github.artifact = fixtures('macos', attempt=2)
                if failure == 'signature':
                    github.attestations.clear()
                else:
                    jobs = github.history[1][1]
                    job = next(j for j in jobs if j['name'] == 'windows (desktop)')
                    if failure == 'source-job':
                        job['conclusion'] = 'failure'
                    else:
                        job['steps'][0]['conclusion'] = 'failure'
                github.calls.clear()
                with self.assertRaises(ValueError):
                    self.publish_with(github, 'macos')
                self.assertFalse(any(c[:3] in [('gh', 'release', verb) for verb in ('upload', 'edit')]
                                     for c in github.calls))

    def test_prepared_marker_is_exact_and_does_not_mutate_github(self):
        for platform, create in (('linux', linux_kit), ('macos', kit), ('windows', windows_kit)):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as folder:
                directory = Path(folder) / 'packages'
                create(directory)
                (directory / '_CPack_Packages').mkdir()
                (directory / 'build-intermediate').write_text('not a release asset')
                github = GitHubFixture(platform=platform)
                with patch.object(publisher, 'command', github.command):
                    path = publisher.prepare_marker(directory, REPO, SHA, TAG, 123, 1, platform=platform)
                proof = json.loads(path.read_bytes())
                self.assertEqual(path.read_bytes(), publisher.marker_bytes(proof))
                self.assertEqual(set(proof['assets']), publisher.platform_assets(platform, VERSION))
                self.assertEqual((proof['source_sha'], proof['run_id'], proof['attempt']), (SHA, 123, 1))
                self.assertEqual([c[0] for c in github.calls], ['git'])
                self.assertEqual((directory / 'build-intermediate').read_text(), 'not a release asset')

    def test_retried_attestation_publishes_the_original_qualified_bytes(self):
        for platform, create in (('linux', linux_kit), ('macos', kit), ('windows', windows_kit)):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as folder:
                github = GitHubFixture(platform=platform)
                github.run, github.jobs, github.artifact = fixtures(platform, attempt=2)
                directory = Path(folder) / 'staged'
                create(directory)
                original = {path.name: path.read_bytes() for path in directory.iterdir()}
                with patch.object(publisher, 'command', github.command):
                    receipt = publisher.prepare_marker(directory, REPO, SHA, TAG, 123, 1, platform=platform)
                    before = receipt.read_bytes()
                    publisher.prepare_attestation(directory, REPO, SHA, TAG, 123, 1, platform=platform)
                    self.assertEqual(receipt.read_bytes(), before)
                    different = publisher.marker_bytes({**json.loads(before), 'source_sha': 'c' * 40})
                    receipt.write_bytes(different)
                    with self.assertRaisesRegex(ValueError, 'Staged platform receipt differs'):
                        publisher.prepare_attestation(directory, REPO, SHA, TAG, 123, 2, platform=platform)
                    self.assertEqual(receipt.read_bytes(), different)
                    receipt.write_bytes(before)
                    publisher.prepare_attestation(directory, REPO, SHA, TAG, 123, 2, platform=platform)
                signed_bytes = receipt.read_bytes()
                proof = json.loads(signed_bytes)
                self.assertEqual((proof['package_attempt'], proof['attempt']), (1, 2))
                self.assertEqual(proof['assets'], json.loads(before)['assets'])
                artifact = github.artifact[0]['name']
                github.artifact_payloads[artifact] = {p.name: p.read_bytes() for p in directory.iterdir()}
                github.attestations.add(hashlib.sha256(signed_bytes).hexdigest())
                with patch.object(publisher, 'command', github.command), \
                        patch.object(publisher.subprocess, 'run', github.receipt):
                    self.assertEqual(publisher.publish(REPO, SHA, TAG, 123, 2, platform=platform), 'fixture-release')
                self.assertEqual(github.payloads, {**original, receipt.name: signed_bytes})

    def public_release_before_macos(self, first):
        github = GitHubFixture(platform=first)
        self.publish_with(github, first)
        self.assertFalse(github.state['isDraft'])
        github.artifact += fixtures('macos')[2]
        next(j for j in github.jobs if j['name'] == 'publish-preview (macos)').update(
            status='in_progress', conclusion=None)
        return github

    def test_upload_requires_the_complete_qualified_inventory(self):
        for platform in publisher.PLATFORMS:
            names = publisher.platform_assets(platform, VERSION) | {publisher.marker_name(platform)}
            for missing in names:
                with self.subTest(platform=platform, missing=missing), self.assertRaisesRegex(ValueError, 'inventory'):
                    publisher.upload_order(names - {missing}, platform, VERSION)

    def test_macos_offer_never_precedes_kit_on_an_already_public_release(self):
        kit_zip = f'shin-local-{VERSION}-macos-arm64.zip'
        updater = 'shin-updater-v1-macos-arm64.zip'
        marker = 'shin-preview-macos.json'
        for first in ('linux', 'windows'):
            with self.subTest(first=first):
                github = self.public_release_before_macos(first)
                previous = dict(github.payloads)
                start = len(github.calls)
                self.publish_with(github)
                names = [Path(c[-1]).name for c in github.calls[start:] if c[:3] == ('gh','release','upload')]
                visible = set()
                for name in names:
                    visible.add(name)
                    if {updater, updater + '.sha256'} <= visible:
                        self.assertTrue({kit_zip, kit_zip + '.sha256', 'install.sh'} <= visible, name)
                self.assertEqual(names[-2:], [updater + '.sha256', marker])
                self.assertEqual(visible, publisher.platform_assets('macos', VERSION) | {marker})
                self.assertEqual(previous, {key: github.payloads[key] for key in previous})

    def test_interrupted_macos_append_resumes_without_reuploading_the_kit(self):
        github = self.public_release_before_macos('windows')
        kit_zip = f'shin-local-{VERSION}-macos-arm64.zip'
        checksum = 'shin-updater-v1-macos-arm64.zip.sha256'
        original = github.command

        def interrupt(*args, **kwargs):
            if args[:3] == ('gh', 'release', 'upload') and Path(args[-1]).name == checksum:
                raise subprocess.CalledProcessError(1, args, stderr='upload interrupted')
            return original(*args, **kwargs)

        with patch.object(github, 'command', interrupt), self.assertRaisesRegex(ValueError, 'upload interrupted'):
            self.publish_with(github)
        self.assertIn(kit_zip, github.payloads)
        self.assertNotIn(checksum, github.payloads)
        self.assertNotIn('shin-preview-macos.json', github.payloads)
        start = len(github.calls)
        self.assertEqual(self.publish_with(github), 'fixture-release')
        uploads = [Path(c[-1]).name for c in github.calls[start:] if c[:3] == ('gh','release','upload')]
        self.assertEqual(uploads, [checksum, 'shin-preview-macos.json'])

    def test_missing_kit_checksum_on_readback_stops_the_updater_offer(self):
        github = self.public_release_before_macos('linux')
        kit_zip = f'shin-local-{VERSION}-macos-arm64.zip'
        original = github.command

        def drop_checksum(*args, **kwargs):
            result = original(*args, **kwargs)
            if args[:3] == ('gh', 'release', 'upload') and Path(args[-1]).name == kit_zip:
                github.state['assets'] = [a for a in github.state['assets'] if a['name'] != kit_zip + '.sha256']
            return result

        with patch.object(github, 'command', drop_checksum), self.assertRaisesRegex(ValueError, 'disappeared'):
            self.publish_with(github)
        self.assertNotIn('shin-updater-v1-macos-arm64.zip.sha256', github.payloads)
        self.assertNotIn('shin-preview-macos.json', github.payloads)

    def test_changed_foreign_platform_or_receipt_is_never_accepted(self):
        for failure in ('digest', 'marker'):
            github=GitHubFixture(platform='windows');self.publish_with(github,'windows')
            before=len(github.calls)
            github.jobs[-2].update(status='in_progress',conclusion=None)
            github.artifact += fixtures('macos')[2]
            if failure=='digest':github.state['assets'][0]['digest']='sha256:'+'c'*64
            else:
                name='shin-preview-windows.json'
                value=json.loads(github.payloads[name]);value['assets'][next(iter(value['assets']))]='sha256:'+'c'*64
                github.payloads[name]=publisher.marker_bytes(value)
            with self.assertRaises(ValueError):self.publish_with(github)
            self.assertFalse(any(c[:3] in (('gh','release','upload'),('gh','release','edit')) for c in github.calls[before:]))


    def test_linux_publishes_without_any_macos_or_windows_runner(self):
        github=GitHubFixture(platform='linux')
        for job in github.jobs:
            if job['name'] in publisher.MATRIX - publisher.PLATFORMS['linux']['jobs']:
                job.update(status='queued',conclusion=None)
        self.assertEqual(self.publish_with(github,'linux'),'fixture-release')
        self.assertEqual(set(github.payloads),publisher.platform_assets('linux',VERSION)|{'shin-preview-linux.json'})

    def test_incomplete_other_platform_does_not_block_qualified_windows(self):
        github=GitHubFixture()
        original=github.command
        uploads=0
        def interrupted(*args, timeout=180):
            nonlocal uploads
            if args[:3]==('gh','release','upload'):
                uploads+=1
                if uploads==2:raise subprocess.CalledProcessError(1,args)
            return original(*args)
        with patch.object(publisher,'command',interrupted),patch.object(publisher.subprocess,'run',github.receipt):
            with self.assertRaises(ValueError):publisher.publish(REPO,SHA,TAG,123,1)
        self.assertTrue(github.state['isDraft'])
        self.assertNotIn(f'shin-local-{VERSION}-macos-arm64.zip',github.payloads)
        github.artifact += fixtures('windows')[2]
        next(j for j in github.jobs if j['name']=='publish-preview (windows)').update(status='in_progress',conclusion=None)
        self.assertEqual(self.publish_with(github,'windows'),'fixture-release')
        self.assertFalse(github.state['isDraft'])
        self.assertTrue(publisher.platform_assets('windows',VERSION)<=set(github.payloads))
        self.assertNotIn(f'shin-local-{VERSION}-macos-arm64.zip',github.payloads)

    def test_linux_proof_requires_exact_runtime_and_all_checks(self):
        with tempfile.TemporaryDirectory() as folder:
            directory=Path(folder)/'assets';linux_kit(directory)
            publisher.verify_linux_assets(directory,VERSION,'2.0.5-dev.3',SHA,123,1)
            receipt_path=directory/'linux-qualification.json';original=json.loads(receipt_path.read_text())
            for change in (lambda r:r['checks'].pop(),lambda r:r.update(attempt=2),
                           lambda r:r['runtime'].update(distribution_version='22.04')):
                value=copy.deepcopy(original);change(value);receipt_path.write_text(json.dumps(value))
                with self.assertRaises(ValueError):publisher.verify_linux_assets(directory,VERSION,'2.0.5-dev.3',SHA,123,1)

    def test_macos_build_runner_and_optional_runtime_check_are_distinct(self):
        workflow = (Path(__file__).resolve().parents[1] / '.github/workflows/ci.yml').read_text()
        build = workflow.split('\n  macos:\n', 1)[1].split('\n  macos15-runtime:', 1)[0]
        self.assertIn('os: [macos-26]', build)
        self.assertIn('tools/prepare_macos_crypto.py', build)
        self.assertIn('-DOPENSSL_ROOT_DIR="$RUNNER_TEMP/shin-crypto"', build)
        self.assertIn('-DCMAKE_OSX_DEPLOYMENT_TARGET=15.0', build)
        runtime = workflow.split('\n  macos15-runtime:\n', 1)[1].split('\n  windows:', 1)[0]
        for required in ('inputs.verify_macos15', "github.ref_type == 'branch'", 'runs-on: macos-15',
                         'needs.macos.outputs.kit-artifact-id', 'digest-mismatch: error',
                         'local_install_test.py', 'shin-updater --protocol'):
            self.assertIn(required, runtime)
        self.assertNotIn('cmake --build', runtime)
        self.assertNotIn('publish_preview.py', runtime)
        run, jobs, artifacts = fixtures()
        for job in jobs:
            job['name'] = job['name'].replace('macos-26', 'macos-15')
        with self.assertRaisesRegex(ValueError, 'Unqualified matrix job'):
            publisher.qualification(run, jobs, artifacts, REPO, SHA, 123, 1)

    def test_workflow_publishers_have_independent_dependencies_and_one_shared_queue(self):
        root=Path(__file__).resolve().parents[1]
        text=(root/'.github/workflows/ci.yml').read_text()
        events=text.split('\npermissions:',1)[0]
        push=re.search(r'^  push:\n(.*?)(?=^  [a-zA-Z]|\Z)',events,re.M|re.S)
        self.assertIsNotNone(push)
        self.assertEqual(push[1].strip(), "tags:\n      - 'v*'")
        self.assertRegex(events,r'(?m)^  pull_request:\s*$')
        self.assertRegex(events,r'(?m)^  workflow_dispatch:\s*$')
        for target in publisher.PLATFORMS:
            match=re.search(r'^  publish-'+target+r':\n(.*?)(?=^  [a-zA-Z]|\Z)',text,re.M|re.S)
            self.assertIsNotNone(match,target)
            block=match[1]
            self.assertIn(f'needs: [attest-{target}]', block)
            self.assertIn(f"needs.attest-{target}.result == 'success'", block)
            self.assertIn('--platform '+target,block)
            self.assertIn('!cancelled()',block)
            self.assertIn('group: preview-assets-${{ github.ref }}',block)
            self.assertIn('queue: max',block)
            self.assertIn('attestations: read', block)
            self.assertNotIn('cancel-in-progress: true',block)
        recovery=(root/'.github/workflows/publish-preview.yml').read_text()
        self.assertIn('group: preview-assets-refs/tags/${{ inputs.tag }}',recovery)
        self.assertIn('queue: max',recovery)
        self.assertIn('--platform "$PREVIEW_PLATFORM"',recovery)
        self.assertIn('attestations: read', recovery)
        entry=(root/'.github/workflows/release-preview.yml').read_text()
        self.assertIn("if: github.ref == 'refs/heads/main'",entry)
        self.assertIn('persist-credentials: false',entry)
        self.assertIn('actions: write',entry)
        self.assertIn('python3 -B tools/create_preview.py',entry)
        self.assertNotIn('release upload',entry)

    def check_workflow_package_proof(self, workflow):
        # Read only the job, matrix and step metadata used by the publisher.
        jobs = dict(re.findall(r'^  ([\w-]+):\n(.*?)(?=^  [\w-]+:|\Z)',
                               workflow.split('\njobs:\n', 1)[1], re.M | re.S))
        linux = jobs['tsan-linux']
        self.assertIn('runs-on: ubuntu-24.04', linux)
        self.assertIn('steps: &tsan-steps', linux)
        self.assertIn('runs-on: macos-26', jobs['tsan-macos'])
        self.assertIn('steps: *tsan-steps', jobs['tsan-macos'])
        self.assertIn('DEVELOPER_DIR: /Applications/Xcode_26.5.app/Contents/Developer', jobs['tsan-macos'])
        self.assertNotIn('xcode-select --switch', linux)
        self.assertNotIn('DEVELOPER_DIR:', linux)
        step = linux.split('      - name: ' + publisher.TSAN_STEP + '\n', 1)[1].split('      - name:', 1)[0]
        self.assertIn('run: make sanitizer-thread ', step)
        self.assertNotIn('continue-on-error', step)
        self.assertNotIn('if:', step)
        signing = jobs['attest-linux']
        signing_steps = dict(re.findall(r'^      - name: ([^\n]+)\n(.*?)(?=^      - |\Z)', signing, re.M | re.S))
        attestation, upload = publisher.ATTESTATION_STEPS
        for step in ('Require staged kit ID', 'Download exact staged kit', 'Validate staged kit and prepare attestation',
                     attestation, upload):
            self.assertIn(step, signing_steps)
            self.assertNotIn('continue-on-error', signing_steps[step])
        self.assertRegex(signing_steps[attestation], r'(?m)^        uses: actions/attest@[0-9a-f]{40} # v')
        self.assertIn('shin-preview-${{ env.KIT_PLATFORM }}.json', signing_steps[attestation])
        download = signing_steps['Download exact staged kit']
        self.assertIn('artifact-ids: ${{ env.STAGED_KIT_ID }}', download)
        self.assertIn('run-id: ${{ github.run_id }}', download)
        self.assertIn('digest-mismatch: error', download)
        self.assertIn('--prepare-attestation ', signing_steps['Validate staged kit and prepare attestation'])
        self.assertIn('--attempt "$GITHUB_RUN_ATTEMPT" --platform "$KIT_PLATFORM"',
                      signing_steps['Validate staged kit and prepare attestation'])
        self.assertRegex(signing_steps[upload], r'(?m)^        uses: actions/upload-artifact@')
        self.assertLess(list(signing_steps).index(attestation), list(signing_steps).index(upload))
        artifact = re.search(r'^          name: (.+)$', signing_steps[upload], re.M)[1]
        self.assertRegex(signing, r'(?m)^      id-token: write$')
        self.assertRegex(signing, r'(?m)^      attestations: write$')
        for platform, spec in publisher.PLATFORMS.items():
            block = jobs[platform]
            attestor = jobs[f'attest-{platform}']
            self.assertRegex(attestor, rf'(?m)^    name: attest-preview \({platform}\)$')
            tsan = publisher.TSAN_RUNNERS[platform]
            self.assertIn(f'needs: [{platform}, tsan-{tsan}]', attestor)
            self.assertIn(f"needs.tsan-{tsan}.result == 'success'", attestor)
            self.assertIn(f'name: ThreadSanitizer ({tsan})', jobs[f'tsan-{tsan}'])
            self.assertIn(f"needs.{platform}.result == 'success'", attestor)
            self.assertIn('!cancelled()', attestor)
            self.assertIn("github.event_name == 'workflow_dispatch'", attestor)
            self.assertIn("startsWith(github.ref, 'refs/tags/v')", attestor)
            self.assertIn('runs-on: ubuntu-24.04', attestor)
            self.assertIn(f'KIT_PLATFORM: {platform}', attestor)
            self.assertIn(f'STAGED_KIT_ID: ${{{{ needs.{platform}.outputs.kit-artifact-id }}}}', attestor)
            if platform != 'linux':
                self.assertIn('steps: *attestation-steps', attestor)
                self.assertIn('permissions: *attestation-permissions', attestor)
            self.assertNotIn('contents: write', attestor)
            stem = re.search(r'^      KIT_ARTIFACT_STEM: (.+)$', attestor, re.M)[1]
            self.assertEqual({artifact.replace('${{ env.KIT_ARTIFACT_STEM }}', stem)
                                      .replace('${{ github.run_id }}', '123')
                                      .replace('${{ github.run_attempt }}', '2')},
                             publisher.artifact_names(123, 2, platform), platform + ' artifact name')
            name = re.search(r'^    name: (.+)$', block, re.M)[1]
            matrix = re.search(r'^      matrix:\n((?: {8}[^\n]*\n)+)', block, re.M)[1]
            # Matrix rows are currently written as inline axes, or include
            # rows with component as the first key on Windows.
            if matrix.startswith('        include:'):
                rows = [{'component': component} for component in
                        re.findall(r'^          - component: (\S+)\s*$', matrix, re.M)]
            else:
                axes = {axis: values.split(', ') for axis, values in
                        re.findall(r'^        (\w+): \[([^\]]+)\]$', matrix, re.M)}
                rows = [dict(zip(axes, values)) for values in product(*axes.values())]
            actual_jobs = [re.sub(r'\$\{\{ matrix\.(\w+) \}\}', lambda m: row[m[1]], name)
                           for row in rows]
            self.assertCountEqual(actual_jobs, spec['jobs'], platform + ' job names')
            steps = re.findall(r'^      - name: ([^\n]+)\n(.*?)(?=^      - |\Z)', block, re.M | re.S)
            qualification_name, stage_name = spec['package_steps']
            for expected in spec['package_steps']:
                self.assertEqual(sum(name == expected for name, _ in steps), 1,
                                 platform + ' step ' + expected)
            stage = dict(steps)[stage_name]
            self.assertIn('kit-artifact-id: ${{ steps.stage-kit.outputs.artifact-id }}', block)
            self.assertRegex(stage, r'(?m)^        id: stage-kit$')
            self.assertRegex(stage, r'(?m)^        uses: actions/upload-artifact@')
            self.assertIn('/packages/shin-preview-*.json', stage)
            self.assertIn(f'name: staged-preview-{platform}-', stage)
            self.assertIn('outcome == \'success\'', stage)
            self.assertNotIn('overwrite:', stage)
            self.assertNotIn('continue-on-error', stage)
            prepare_name = 'Prepare ' + {'linux': 'Linux', 'macos': 'macOS', 'windows': 'Windows'}[platform] + ' platform receipt'
            preparation = dict(steps)[prepare_name]
            self.assertIn('--prepare-marker ', preparation)
            self.assertIn('--platform ' + platform, preparation)
            self.assertIn("github.ref_type == 'tag'", preparation)
            self.assertNotIn('continue-on-error', preparation)
            self.assertNotIn('id-token: write', block)
            self.assertNotIn('attestations: write', block)
            names = [name for name, _ in steps]
            self.assertLess(names.index(qualification_name), names.index(prepare_name))
            self.assertLess(names.index(prepare_name), names.index(stage_name))

    def test_workflow_package_proof_matches_publisher(self):
        workflow = (Path(__file__).resolve().parents[1] / '.github/workflows/ci.yml').read_text()
        self.check_workflow_package_proof(workflow)
        for original in ('windows (${{ matrix.component }})', 'Exact Windows kit qualification',
                         'shin-desktop-windows-X64', 'Upload qualified Linux kit',
                         'Attest qualified kit', 'Download exact staged kit',
                         'attestations: write', 'id-token: write'):
            with self.subTest(original=original), self.assertRaises(AssertionError):
                self.check_workflow_package_proof(workflow.replace(original, 'Renamed ' + original, 1))

    def test_cancellation_or_tag_movement_stops_public_platform_append_before_kit_visibility(self):
        for failure in ('cancelled','moved-tag'):
            github=GitHubFixture(platform='windows');self.publish_with(github,'windows')
            github.artifact += fixtures('macos')[2]
            next(j for j in github.jobs if j['name']=='publish-preview (macos)').update(status='in_progress',conclusion=None)
            original=github.command;changed=False;before=len(github.calls)
            def cancel(*args, timeout=180):
                nonlocal changed
                if changed and args[:2]==('gh','api') and '/commits/' in args[2] and failure=='moved-tag':
                    github.calls.append(args);return json.dumps({'sha':'c'*40})
                value=original(*args)
                if args[:3]==('gh','release','upload'):
                    changed=True
                    if failure=='cancelled':github.run.update(status='completed',conclusion='cancelled')
                return value
            with patch.object(publisher,'command',cancel),patch.object(publisher.subprocess,'run',github.receipt):
                with self.assertRaises(ValueError):publisher.publish(REPO,SHA,TAG,123,1)
            self.assertFalse(github.state['isDraft'])
            self.assertNotIn(f'shin-local-{VERSION}-macos-arm64.zip',github.payloads)
            self.assertNotIn('shin-preview-macos.json',github.payloads)
            self.assertEqual(sum(c[:3]==('gh','release','upload') for c in github.calls[before:]),1)

    def test_failed_notes_append_is_detected_and_completed_assets_can_repair_it(self):
        github=GitHubFixture(platform='windows');self.publish_with(github,'windows')
        previous=github.state['body']
        github.artifact += fixtures('macos')[2]
        next(j for j in github.jobs if j['name']=='publish-preview (macos)').update(status='in_progress',conclusion=None)
        original=github.command
        def lose_edit(*args, timeout=180):
            if args[:3]==('gh','release','edit'):
                github.calls.append(args);raise subprocess.CalledProcessError(1,args)
            return original(*args)
        with patch.object(publisher,'command',lose_edit),patch.object(publisher.subprocess,'run',github.receipt):
            with self.assertRaisesRegex(ValueError,'notes update did not confirm'):
                publisher.publish(REPO,SHA,TAG,123,1)
        self.assertEqual(github.state['body'],previous)
        self.assertIn('shin-preview-macos.json',github.payloads)
        before=len(github.calls)
        self.assertEqual(self.publish_with(github),'fixture-release')
        self.assertIn('| macos | Qualified downloads available |',github.state['body'])
        self.assertFalse(any(c[:3]==('gh','release','upload') for c in github.calls[before:]))


if __name__ == '__main__':
    unittest.main()
