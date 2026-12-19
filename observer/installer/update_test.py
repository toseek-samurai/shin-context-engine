#!/usr/bin/env python3
"""Exercise native update, legacy adoption and crash recovery in disposable homes.

Older release identities are synthetic manifest fixtures; executable compatibility
with a real previous release is additionally checked during the owner rollout.
"""
import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from integration_test import Fixture
from agent_skill_fixture import previous_instructions

parser = argparse.ArgumentParser()
parser.add_argument('cmake')
parser.add_argument('build')
parser.add_argument('--archive', type=Path)
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='shin-up-', dir='/tmp') as temporary:
    work = Path(temporary).resolve()
    source = work / 'new kit'
    if args.archive:
        unpacked = work / 'archive'
        unpacked.mkdir()
        subprocess.run([args.cmake, '-E', 'tar', 'xf', str(args.archive.resolve())], cwd=unpacked,
                       check=True, capture_output=True, timeout=90)
        entries = list(unpacked.iterdir())
        assert len(entries) == 1 and entries[0].is_dir()
        entries[0].rename(source)
    else:
        subprocess.run([args.cmake, '--install', args.build, '--prefix', str(source)],
                       check=True, capture_output=True, timeout=90)
    tool = source / 'bin/shin-ce'
    user = work / 'user'
    user.mkdir(mode=0o700)
    prefix, bin_dir, home = user / 'kit', user / 'bin', user / 'data'
    bin_dir.mkdir()
    root = user / 'project'
    root.mkdir()
    (root / 'quota.cpp').write_text('int updateQuota() { return 41; }\n')
    env = {**os.environ, 'HOME': str(user), 'PATH': ''}
    for key in ('CODEX_HOME', 'CLAUDE_CONFIG_DIR'):
        env.pop(key, None)
    shutil.copytree(source, prefix)
    names = ['shin-ce', 'shin-context', 'shin-observer', 'shin-mcp', 'shin-usage']
    for name in names:
        (bin_dir / name).symlink_to(prefix / 'bin' / name)
    manifest = json.loads((source / 'shin-kit.json').read_text())
    asset_name = next(f['path'] for f in manifest['files'] if f['path'].endswith('/local-kit.md'))
    asset = source / asset_name
    old_versions = iter(['2.0.5-dev.0', '2.0.5-dev.1', '2.0.5-dev.2'])

    def write_json(path, value, private=False):
        path.write_text(json.dumps(value))
        if private:
            path.chmod(0o600)

    @contextmanager
    def refuse_payload_removal(payload, moved, relative):
        directory = payload / relative
        original = directory.stat()
        mode = stat.S_IMODE(original.st_mode)
        directory.chmod(mode & ~stat.S_IWUSR)
        try:
            yield
        finally:
            for location in (directory, moved / relative):
                if location.is_dir() and location.stat().st_ino == original.st_ino:
                    location.chmod(mode)
                    break

    def previous_fixture(owned=False, version=None, core_version=None):
        value = json.loads((prefix / 'shin-kit.json').read_text())
        value['version'] = version or next(old_versions)
        if core_version is not None:
            value['core_version'] = core_version
        old_asset = prefix / asset_name
        old_asset.write_text(old_asset.read_text() + '\nPrevious release fixture.\n')
        for row in value['files']:
            if row['path'] == asset_name:
                row.update(sha256=hashlib.sha256(old_asset.read_bytes()).hexdigest(), size=old_asset.stat().st_size)
        write_json(prefix / 'shin-kit.json', value)
        if owned:
            state = json.loads(state_file.read_text())
            receipt = state['receipt']
            receipt['manifest_sha256'] = hashlib.sha256((prefix / 'shin-kit.json').read_bytes()).hexdigest()
            write_json(prefix / '.shin-installation.json', receipt, True)
            state['kit'] = value
            write_json(state_file, state, True)

    def call(*words, executable=tool, error=None, progress=None, language=None):
        if progress:
            words = (*words, "--progress-json" if progress == "json" else "--progress")
        call_env = {**env, **({"LC_ALL": language} if language else {})}
        result = subprocess.run([str(executable), *map(str, words)], cwd=root, env=call_env,
                                capture_output=True, text=True, timeout=90)
        if error:
            assert result.returncode == 2, (words, result.stdout, result.stderr)
            receipt_lines, observed = [], []
            for line in result.stderr.splitlines(keepends=True):
                try:
                    row = json.loads(line)
                except ValueError:
                    row = None
                if progress == 'json' and isinstance(row, dict) and set(row) == {'step', 'received', 'total'}:
                    observed.append(row['step'])
                else:
                    receipt_lines.append(line)
            value = json.loads(''.join(receipt_lines))
            assert value['error']['code'] == error, value
            if progress == 'json':
                assert 16 in observed and observed[-1] == 18 and 17 not in observed, observed
        else:
            assert result.returncode == 0, (words, result.stdout, result.stderr)
            if progress == 'json':
                frames = [json.loads(line) for line in result.stderr.splitlines()]
                assert frames and all(set(row) == {'step', 'received', 'total'} for row in frames)
                stages = [row['step'] for row in frames]
                assert stages[0] == 0 and stages[-1] == 17, stages
                if '--adopt-existing' in words:
                    for step in (5, 9, 10, 11, 12, 7):
                        assert step in stages, (step, stages)
                    assert any(row['step'] == 9 and row['received'] == row['total'] == 2 for row in frames), frames
                    assert any(row['step'] == 10 and row['received'] == row['total'] > 0 for row in frames), frames
            elif progress:
                assert ('Обновление завершено' if language else 'Update completed') in result.stderr, result.stderr
                assert '\x1b' not in result.stderr, 'redirected human progress contains terminal controls'
            else:
                assert not result.stderr, result.stderr
            value = json.loads(result.stdout)
            assert value['ok'], value
        return value

    def stop_service():
        if not (home / 'service/rpc.sock').exists(): return
        call('service-stop', '--home', home, executable=prefix / 'bin/shin-ce')
        until = time.monotonic() + 15
        while (home / 'service/rpc.sock').exists():
            assert time.monotonic() < until, 'service did not release its endpoint'
            time.sleep(0.01)

    # An installed kit may have no enrolled projects yet. Updating it must not
    # require a registry that only the first project connection creates.
    empty_prefix, empty_home, empty_bin = user / 'empty-kit', user / 'empty-data', user / 'empty-bin'
    initial = call('install', '--prefix', empty_prefix, '--home', empty_home, '--bin-dir', empty_bin)
    assert initial['agent_skills'] == {agent: {'state': 'unmanaged'} for agent in ('codex', 'claude')}
    assert not (user / '.codex').exists() and not (user / '.claude').exists()
    previous_instructions(call, 'claude', user / '.claude')
    empty_manifest = json.loads((empty_prefix / 'shin-kit.json').read_text())
    empty_manifest['version'] = '2.0.5-dev.0'
    write_json(empty_prefix / 'shin-kit.json', empty_manifest)
    empty_receipt_path = empty_prefix / '.shin-installation.json'
    empty_receipt = json.loads(empty_receipt_path.read_text())
    empty_receipt['manifest_sha256'] = hashlib.sha256((empty_prefix / 'shin-kit.json').read_bytes()).hexdigest()
    write_json(empty_receipt_path, empty_receipt, True)
    empty_state_path = Path(empty_receipt['control']) / 'state.json'
    empty_state = json.loads(empty_state_path.read_text())
    empty_state.update(kit=empty_manifest, receipt=empty_receipt)
    write_json(empty_state_path, empty_state, True)
    assert not (empty_home / 'registry').exists()
    empty_stage = empty_state_path.parent / 'update-payload'
    # Simulate a failed deletion after activation has successfully committed.
    with refuse_payload_removal(empty_prefix, empty_stage, 'share/shin-context/profiles'):
        empty_update = call('update', '--prefix', empty_prefix)
    assert empty_update['changed'] and empty_update['data_preserved'], empty_update
    assert empty_update['agent_skills']['claude']['state'] == 'updated', empty_update
    assert call('claude-skill')['state'] == 'current' and not (user / '.codex').exists()
    assert empty_update['previous_kit_retained'] and empty_update['previous_kit_cleanup_error'], empty_update
    assert empty_state_path.is_file() and json.loads(empty_state_path.read_text())['previous']['removing']
    assert not (empty_stage / 'bin/shin-ce').exists(), 'expected partial removal of the retiring kit'
    assert call('installation', '--prefix', empty_prefix)['version'] == manifest['version']
    extra = empty_stage / 'unowned-file'
    extra.write_text('preserve')
    call('installation', '--cleanup-previous', '--prefix', empty_prefix, error='installation-extra-file')
    assert extra.read_text() == 'preserve'
    extra.unlink()
    # The process can also be interrupted after removing the two metadata files.
    (empty_stage / 'shin-kit.json').unlink()
    (empty_stage / '.shin-installation.json').unlink()
    assert call('installation', '--cleanup-previous', '--prefix', empty_prefix)['previous_kit_cleaned']
    assert not empty_stage.exists() and 'previous' not in json.loads(empty_state_path.read_text())
    assert not call('installation', '--cleanup-previous', '--prefix', empty_prefix)['previous_kit_cleaned']
    assert not (empty_home / 'registry').exists(), 'update created a project registry without enrollment'

    managed = os.environ.get('SHIN_TEST_LAUNCHD') == '1'
    update = ['update', '--prefix', str(prefix)]
    adoption = [*update, '--adopt-existing', '--home', str(home), '--bin-dir', str(bin_dir)]
    previous_fixture()
    # The old kit had a different private bootstrap policy on the same Core.
    previous_profile = prefix / 'share/shin-context/profiles/generic-source.json'
    previous_policy = json.loads(previous_profile.read_text())
    assert previous_policy['sourceFactMaxFiles'] == 30000
    previous_policy['sourceFactMaxFiles'] = 15000
    previous_policy['sourceFactMaxFileBytes'] = 1048576
    write_json(previous_profile, previous_policy)
    previous_manifest = json.loads((prefix / 'shin-kit.json').read_text())
    entry = next(row for row in previous_manifest['files'] if row['path'] == 'share/shin-context/profiles/generic-source.json')
    entry.update(size=previous_profile.stat().st_size, sha256=hashlib.sha256(previous_profile.read_bytes()).hexdigest())
    write_json(prefix / 'shin-kit.json', previous_manifest)
    try:
        call('init', '--home', home, executable=prefix / 'bin/shin-ce')
        bootstrap_binding_path = home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest() / 'state.json'
        call('query', 'updateQuota', '--home', home, executable=prefix / 'bin/shin-ce')
        quality = Fixture(work, 'quality-canonical')
        quality.write_source('# Contract\n\nThe retry ceiling belongs to readLimit.\n')
        (quality.root / 'limits.js').write_text('export function readLimit() { return 17; }\n')
        profile = json.loads(quality.profile_path.read_text())
        profile.update(bootstrapOnly=False, sourceFactRoots=['.'], sourceFactExtensions=['.js'],
            evalCases=[{'id': 'contract', 'query': 'retry ceiling', 'mustPaths': ['README.md']}],
            packEvalCases=[{'id': 'contract-pack', 'mustPaths': ['README.md'], 'expectedComplete': True,
                'request': {'schema_version': 'shin.task-request.v1', 'request_id': 'contract-pack',
                    'task': {'objective': 'Find the retry ceiling', 'must': [{'id': 'rule', 'query': 'retry ceiling'}]},
                    'budget': {'max_evidence_bytes': 8192, 'max_records': 4,
                               'per_query_records': 4, 'per_document_records': 2}}}])
        quality.profile_path.write_text(json.dumps(profile))
        call('--root', quality.root, '--profile', 'observer-fixture', '--profile-dir', quality.profiles,
             '--out-dir', quality.out, 'build', executable=prefix / 'bin/shin-context')
        call('sample', '--config', quality.config, executable=prefix / 'bin/shin-observer')
        stop_service()
        # The old package here is simulated by a manifest around this candidate
        # executable. Seed the prior registration shape after obtaining a real
        # native external binding, identity, token and qualified publication.
        call('init', '--no-service', '--root', quality.root, '--home', home, '--observer-config', quality.config,
             '--manage-index', executable=prefix / 'bin/shin-ce')
        previous_binding = json.loads(bootstrap_binding_path.read_text())
        previous_binding.pop('source_selection')
        write_json(bootstrap_binding_path, previous_binding, True)
        quality_ws = home / 'projects' / hashlib.sha256(str(quality.root).encode()).hexdigest()
        attached = json.loads((quality_ws / 'state.json').read_text())
        inventory = json.loads((home / 'registry/state.json').read_text())
        inventory['projects'].append({key: attached[key] for key in ('root', 'root_identity', 'workspace_identity')})
        write_json(home / 'registry/state.json', inventory, True)
        old_external = (quality.out / 'docs/kb/generated/manifest.json').read_bytes()
        if managed:
            call('service-install', '--home', home, executable=prefix / 'bin/shin-ce')
        registry = (home / 'registry/state.json').read_bytes()
        identity = (home / 'identity/state.json').read_bytes()
        history = home / 'service/history/telemetry.sqlite'
        history_inode = history.stat().st_ino
        with sqlite3.connect(f'file:{history}?mode=ro', uri=True) as db:
            events_before = db.execute('SELECT COUNT(*) FROM events').fetchone()[0]
        # Fixture manifests differ from the current binaries: version-pinned RPC
        # is covered with a real previous release, not by lying about a live service.
        stop_service()
        call(*update, error='installation-not-owned')
        assert not (prefix / '.shin-installation.json').exists()
        assert not (home / 'installation').exists()
        call(*adoption[:-2], error='invalid-arguments')
        extra = prefix / 'personal-file'
        extra.write_text('preserve')
        call(*adoption, error='installation-extra-file')
        assert extra.read_text() == 'preserve'
        extra.unlink()
        # A current, safe project with a search warning must not block adoption.
        # Stale publications during a Core transition are exercised below.
        quality.write_source('# Other\n\nNo relevant evidence here.\n')
        migrated = call(*adoption, progress="json")
        assert migrated['changed'] and migrated['data_preserved'] and migrated['service_restored']
        assert not migrated['previous_kit_retained'] and 'previous_kit_cleanup_error' not in migrated
        next_binding = json.loads(bootstrap_binding_path.read_text())
        assert previous_binding == next_binding
        assert (quality.out / 'docs/kb/generated/manifest.json').read_bytes() == old_external
        receipt = json.loads((prefix / '.shin-installation.json').read_text())
        state_file = Path(receipt['control']) / 'state.json'
        stage = Path(receipt['control']) / 'update-payload'
        assert not stage.exists() and 'previous' not in json.loads(state_file.read_text())

        def update_with_retained_fixture(retiring):
            # Keep an intact previous payload for tests that model earlier transaction phases.
            prior = json.loads((retiring / 'shin-kit.json').read_text())
            first_parent = Path(prior['files'][0]['path']).parent
            with refuse_payload_removal(retiring, stage, first_parent):
                result = call(*update)
            assert result['changed'] and result['previous_kit_retained'] and result['previous_kit_cleanup_error'], result
            return result

        assert call('installation', '--prefix', prefix)['integrity_verified']
        assert not (home / 'service/rpc.sock').exists()
        call('service-start', executable=prefix / 'bin/shin-ce')
        available = call('query', 'readLimit', '--root', quality.root, '--home', home, executable=prefix / 'bin/shin-ce')
        assert available['local_ready'] and not available['canonical_ready']
        assert available['readiness_scope'] == 'automatic-project-files'
        assert Path(available['index']) == quality_ws / 'automatic/index'
        assert 'return 17;' in available['source_context']
        assert not call(*update, progress='text')['changed']
        assert not call(*update, progress='text', language='ru_RU.UTF-8')['changed']
        assert (prefix / asset_name).read_bytes() == asset.read_bytes()
        call('update', executable=prefix / 'bin/shin-ce', error='installation-update-source')
        with (Path(receipt['control']) / 'operation/observer.lock').open('r+') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            call(*update, error='writer-busy')
            call('uninstall', '--prefix', prefix, error='writer-busy')
            call('installation', '--cleanup-previous', '--prefix', prefix, error='writer-busy')

        # Newer-version admission precedes replacement; modified same-version kit fails.
        pristine = (source / 'shin-kit.json').read_bytes()
        source_manifest = json.loads(pristine)
        asset_bytes = asset.read_bytes()
        asset.write_bytes(asset_bytes + b'\nChanged release fixture.\n')
        for row in source_manifest['files']:
            if row['path'] == asset_name:
                row.update(sha256=hashlib.sha256(asset.read_bytes()).hexdigest(), size=asset.stat().st_size)
        write_json(source / 'shin-kit.json', source_manifest)
        call(*update, error='installation-version-not-newer')
        (source / 'shin-kit.json').write_bytes(pristine)
        asset.write_bytes(asset_bytes)

        # This invariant runs on every candidate, including Core releases where
        # no published previous kit can yet share the new Core identity.
        stop_service()
        previous_fixture(owned=True, version='2.0.5-dev.0', core_version=manifest['core_version'])
        before_source = (root / 'quota.cpp').read_bytes()
        (root / 'quota.cpp').write_text('int updateQuota() { return 99; }\n')
        ordinary = call(*update)
        assert ordinary['changed'] and ordinary['projects_pending'] == 1
        assert not ordinary['all_projects_ready'] and not (home / 'service/rpc.sock').exists()
        assert (home / 'registry/state.json').read_bytes() == registry
        assert not call('installation', '--prefix', prefix)['recovery_pending']
        (root / 'quota.cpp').write_bytes(before_source)

        # Real process interruption while staging. The old payload remains intact.
        assert not (home / 'service/rpc.sock').exists()
        previous_fixture(owned=True, core_version='unsupported-core')
        call(*update, error='installation-manifest-invalid')
        # Source rebuilding does not depend on a list of previous engine versions.
        binding_path = home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest() / 'state.json'
        for previous_core in ('1.2.3-dev.4', '3.4.5'):
            previous_fixture(owned=True, version='2.0.5-dev.15', core_version=previous_core)
            old_patch_binding = json.loads(binding_path.read_text())
            old_patch_binding['core_version'] = previous_core
            write_json(binding_path, old_patch_binding, True)
            assert call(*update)['changed']
            current_binding = json.loads(binding_path.read_text())
            assert current_binding == old_patch_binding
        # Core ordering is not a derived-data compatibility promise. The kit
        # version must advance; its engine always builds current source anew.
        previous_fixture(owned=True, version='2.0.5-dev.15', core_version='9.9.9')
        binding_before_update = binding_path.read_bytes()
        assert call(*update)['changed']
        assert binding_path.read_bytes() == binding_before_update
        previous_fixture(owned=True, version='2.0.5-dev.1', core_version='2.0.5-dev.1')
        # New engine recovery must refresh the stale publication using its grant;
        # pre-admission must not demand that the old engine repair itself first.
        (root / 'quota.cpp').write_text('int updateQuota() { return 42; }\n')
        quality.write_source('# Changed again\n\nStill no relevant evidence.\n')
        binding_path = home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest() / 'state.json'
        old_binding = json.loads(binding_path.read_text())
        old_binding['core_version'] = '2.0.5-dev.1'
        write_json(binding_path, old_binding, True)
        previous_manifest = (prefix / 'shin-kit.json').read_bytes()
        child = subprocess.Popen([str(tool), *update], cwd=root, env=env,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        killed = False
        until = time.monotonic() + 20
        while child.poll() is None and time.monotonic() < until:
            state = json.loads(state_file.read_text())
            if state.get('update', {}).get('step') == 'copying' and stage.exists() and len(list(stage.rglob('*'))) > 12:
                child.kill()
                killed = True
                break
            time.sleep(0.001)
        out, err = child.communicate(timeout=20)
        assert killed, (out, err)
        pending_recovery = json.loads(state_file.read_text())['update']
        assert pending_recovery['runtime']['unready_roots'] == []
        assert pending_recovery['runtime']['running'] is False
        assert (prefix / 'shin-kit.json').read_bytes() == previous_manifest
        assert (home / 'registry/state.json').read_bytes() == registry
        recovery_child = subprocess.Popen([str(tool), *update], cwd=root, env=env,
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        interrupted_recovery = False
        until = time.monotonic() + 25
        while recovery_child.poll() is None and time.monotonic() < until:
            journal = json.loads(state_file.read_text())
            if journal['phase'] == 'activating':
                recovery_child.kill()
                interrupted_recovery = True
                break
            time.sleep(0.001)
        out, err = recovery_child.communicate(timeout=20)
        assert interrupted_recovery, (out, err)
        assert json.loads(state_file.read_text())['phase'] == 'activating'
        call('installation', '--cleanup-previous', '--prefix', prefix, error='installation-incomplete')
        resumed = update_with_retained_fixture(stage)
        assert resumed['changed'] and resumed['data_preserved']
        call('service-start', executable=prefix / 'bin/shin-ce')
        recovered_query = call('query', 'updateQuota', executable=prefix / 'bin/shin-ce')
        assert recovered_query['local_ready'] and 'return 42;' in recovered_query['source_context']
        migrated_binding = json.loads(binding_path.read_text())
        assert migrated_binding == old_binding
        assert json.loads((binding_path.parent / 'automatic/state.json').read_text())['core_version'] == manifest['core_version']

        # Model the atomic rename committing just before the journal acknowledgement.
        # Both real payloads/identities are those produced by the successful update.
        stop_service()
        completed = json.loads(state_file.read_text())
        target_receipt, target_kit = completed['receipt'], completed['kit']
        old = completed['previous']
        journal = {'receipt': target_receipt, 'kit': target_kit, 'old_receipt': old['receipt'],
                   'old_kit': old['kit'], 'runtime': {'managed': managed, 'running': True},
                   'registry_sha256': hashlib.sha256(registry).hexdigest(), 'step': 'swapping'}
        pending = {**completed, 'phase': 'updating', 'receipt': old['receipt'], 'kit': old['kit'], 'update': journal}
        pending.pop('previous')
        write_json(state_file, pending, True)
        update_with_retained_fixture(stage)
        assert call('query', 'updateQuota', executable=prefix / 'bin/shin-ce')['local_ready']

        # A damaged newly switched payload is rolled back before reporting success.
        stop_service()
        entry, owner = previous_instructions(call, 'codex', user / '.codex')
        previous_owner = owner.read_bytes()
        completed = json.loads(state_file.read_text())
        pending = {**completed, 'phase': 'activating', 'update': {**journal, 'step': 'swapping'}}
        pending.pop('previous')
        write_json(state_file, pending, True)
        (prefix / 'bin/shin-context').chmod(0o600)
        call(*update, error='installation-update-rolled-back', progress='json')
        assert owner.read_bytes() == previous_owner and entry.read_bytes() == b'# Previous guidance\n'
        assert call('installation', '--prefix', prefix)['version'] == old['kit']['version']
        assert call('query', 'updateQuota', executable=prefix / 'bin/shin-ce')['local_ready']
        assert (home / 'registry/state.json').read_bytes() == registry
        assert (home / 'identity/state.json').read_bytes() == identity
        assert history.stat().st_ino == history_inode
        with sqlite3.connect(f'file:{history}?mode=ro', uri=True) as db:
            assert db.execute('PRAGMA quick_check').fetchone()[0] == 'ok'
            assert db.execute('SELECT COUNT(*) FROM events').fetchone()[0] >= events_before
        stop_service()
        # Retained corruption is never silently deleted, even from a rollback kit.
        call(*update, error='installation-file-changed')
        (stage / 'bin/shin-context').chmod(0o755)
        update_with_retained_fixture(prefix)
        assert call('installation', '--prefix', prefix)['version'] == manifest['version']

        # A source edit and maintenance lock can arrive after candidate admission.
        # Model that activation boundary with the verified payloads retained above.
        completed = json.loads(state_file.read_text())
        if (home / 'service/rpc.sock').exists():
            stop_service()
        pending = {**completed, 'phase': 'activating', 'update': {
            'receipt': completed['receipt'], 'kit': completed['kit'],
            'old_receipt': completed['previous']['receipt'], 'old_kit': completed['previous']['kit'],
            'runtime': {'managed': managed, 'running': True},
            'registry_sha256': hashlib.sha256(registry).hexdigest(), 'step': 'swapping'}}
        pending.pop('previous')
        write_json(state_file, pending, True)
        with (binding_path.parent / 'observer.lock').open('r+') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            (root / 'quota.cpp').write_text('int updateQuota() { return 43; }\n')
            installed_pending = update_with_retained_fixture(stage)
            assert installed_pending['changed'] and installed_pending['projects_pending'] == 1
            diagnostic = installed_pending['project_preparation']['diagnostic']
            assert diagnostic['schema_version'] == 'shin.validation-diagnostic.v1'
            assert any(code in json.dumps(diagnostic) for code in ['project-busy', 'writer-busy']), diagnostic
            assert str(root) not in json.dumps(diagnostic)
            restored = json.loads(state_file.read_text())
            assert 'resume_runtime' not in restored and 'update' not in restored
            assert not restored['project_preparation']['all_projects_ready']
            assert restored['project_preparation']['pending_projects'] == 1
            receipt_status = call('installation', '--prefix', prefix)
            assert not receipt_status['recovery_pending']
            assert receipt_status['project_preparation']['pending_projects'] == 1
            assert receipt_status['project_preparation']['diagnostic'] == diagnostic
            live = call('service-status', '--home', home, executable=prefix / 'bin/shin-ce')
            assert live['service_running'] and live['enrollment_errors']
            assert (home / 'registry/state.json').read_bytes() == registry
            assert (home / 'identity/state.json').read_bytes() == identity
            assert history.stat().st_ino == history_inode
        # Ordinary background refresh, rather than the updater, repairs freshness.
        until = time.monotonic() + 35
        while True:
            result = subprocess.run([str(prefix / 'bin/shin-ce'), 'query', 'updateQuota', '--home', str(home)],
                                    cwd=root, env=env, capture_output=True, text=True, timeout=30)
            if result.returncode == 0 and 'return 43;' in json.loads(result.stdout).get('source_context', ''):
                break
            assert time.monotonic() < until, (result.stdout, result.stderr)
            time.sleep(0.2)
        stop_service()

        # A hard engine/identity refusal is not a transient readiness condition.
        # Preserve the recovery journal until the test restores its own binding.
        completed = json.loads(state_file.read_text())
        pending = {**completed, 'phase': 'activating', 'update': {
            'receipt': completed['receipt'], 'kit': completed['kit'],
            'old_receipt': completed['previous']['receipt'], 'old_kit': completed['previous']['kit'],
            'runtime': {'managed': managed, 'running': True},
            'registry_sha256': hashlib.sha256(registry).hexdigest(), 'step': 'swapping'}}
        pending.pop('previous')
        binding_bytes = binding_path.read_bytes()
        unsupported = json.loads(binding_bytes)
        unsupported['root_identity'] = 'replaced-checkout-identity'
        write_json(binding_path, unsupported, True)
        try:
            # Settle the enrollment refusal before activation. Otherwise this
            # cause can arrive through either service startup or qualification.
            refused_start = call('service-start', '--home', home, executable=prefix / 'bin/shin-ce')
            assert refused_start['enrollment_errors'].get(str(root)) == 'local-identity-conflict', refused_start
            write_json(state_file, pending, True)
            rejected = call(*update, error='installation-update-recovery-required')
            assert 'local-identity-conflict' in json.dumps(rejected['error']['diagnostic']), rejected
            activation = [gate for gate in rejected['error']['diagnostic']['gates'] if gate['id'] == 'activation']
            assert any('local-identity-conflict' in case.get('reasons', [])
                       for gate in activation for case in gate['cases']), rejected
            assert str(root) not in json.dumps(rejected['error']['diagnostic']), rejected
            assert 'resume_runtime' in json.loads(state_file.read_text())
            # Removed historical recovery overrides cannot waive authority failures.
            call(*update, '--accept-degraded-rollback', error='invalid-arguments')
            assert 'resume_runtime' in json.loads(state_file.read_text())
        finally:
            binding_path.write_bytes(binding_bytes)
        until = time.monotonic() + 35
        while call('service-status', '--home', home, executable=prefix / 'bin/shin-ce')['enrollment_errors']:
            assert time.monotonic() < until, 'Restored fixture binding did not readmit normally'
            time.sleep(0.2)
        call(*update, error='installation-update-rolled-back')
        assert not call('installation', '--prefix', prefix)['recovery_pending']
        call('uninstall', '--prefix', prefix)
        assert not prefix.exists() and not stage.exists() and history.exists()
        assert (home / 'registry/state.json').read_bytes() == registry
        print(json.dumps({'ok': True, 'legacy_adoption': True, 'native_update': True,
                          'interrupted_copy_resumed': True, 'atomic_switch_resumed': True,
                          'failed_activation_rolled_back': True, 'history_preserved': True,
                          'managed_service': managed, 'live_installation_changed': False}))
    finally:
        if managed and (home / 'supervision/state.json').exists():
            supervision = json.loads((home / 'supervision/state.json').read_text())
            agent = Path(supervision['agent_path'])
            assert supervision['definition']['unit']['Program'] == str(prefix / 'bin/shin-ce')
            subprocess.run(['/bin/launchctl', 'bootout', f"gui/{os.getuid()}/{supervision['label']}"],
                           capture_output=True, timeout=20)
            if agent.exists():
                assert agent.read_text() == supervision['definition']['plist']
                agent.unlink()
        if prefix.exists() and (home / 'service/rpc.sock').exists():
            subprocess.run([str(prefix / 'bin/shin-ce'), 'service-stop', '--home', str(home)],
                           env=env, capture_output=True, timeout=20)
