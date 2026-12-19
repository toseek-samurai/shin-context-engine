#!/usr/bin/env python3
"""Native per-user install lifecycle. All state, links and services are isolated."""
import fcntl
import argparse
import hashlib
import json
import os
import select
from pathlib import Path
import signal
import shutil
import subprocess
import tempfile
import time
from agent_skill_fixture import previous_instructions
from macos_image_fixture import future_macos

parser = argparse.ArgumentParser()
parser.add_argument('cmake')
parser.add_argument('build')
parser.add_argument('--archive', type=Path)
args = parser.parse_args()
cmake, build = args.cmake, args.build

with tempfile.TemporaryDirectory(prefix='shin-ins-', dir='/tmp') as temporary:
    work = Path(temporary).resolve()
    source = work / 'extracted kit'
    if args.archive:
        unpacked = work / 'unpacked'
        unpacked.mkdir()
        run = subprocess.run([cmake, '-E', 'tar', 'xf', str(args.archive.resolve())], cwd=unpacked,
                             capture_output=True, text=True, timeout=90)
        assert run.returncode == 0, run.stdout + run.stderr
        entries = list(unpacked.iterdir())
        assert len(entries) == 1 and entries[0].is_dir()
        entries[0].rename(source)
    else:
        run = subprocess.run([cmake, '--install', build, '--prefix', str(source)],
                             capture_output=True, text=True, timeout=90)
    assert run.returncode == 0, run.stdout + run.stderr
    tool = source / 'bin/shin-ce'
    user = work / 'user'
    user.mkdir(mode=0o700)
    env = {**os.environ, 'HOME': str(user), 'PATH': ''}
    for key in ('CODEX_HOME', 'CLAUDE_CONFIG_DIR'):
        env.pop(key, None)
    prefix, bin_dir, data = user / 'opt/kit', user / 'commands', user / 'state'
    root = user / 'project'
    root.mkdir()
    (root / 'quota.cpp').write_text('int portableQuota() { return 17; }\n')
    command = ['install', '--prefix', str(prefix), '--bin-dir', str(bin_dir), '--home', str(data)]

    def call(*args, executable=tool, error=None):
        result = subprocess.run([str(executable), *map(str, args)], cwd=root, env=env,
                                capture_output=True, text=True, timeout=90)
        if error:
            assert result.returncode == 2, (args, result.stdout, result.stderr)
            payload = json.loads(result.stderr)
            assert payload['error']['code'] == error, (args, payload)
        else:
            assert result.returncode == 0 and not result.stderr, (args, result.stdout, result.stderr)
            payload = json.loads(result.stdout)
            assert payload['ok']
        return payload

    def status():
        return call('installation', '--prefix', prefix)

    def uninstall():
        return call('uninstall', '--prefix', prefix)

    def save_state(state):
        state_file.write_text(json.dumps(state))
        state_file.chmod(0o600)

    # An update may change an opted-in skill without touching client settings.
    codex_home, claude_home = user / 'Codex settings', user / 'Claude settings'
    env.update(CODEX_HOME=str(codex_home), CLAUDE_CONFIG_DIR=str(claude_home))
    entry, owner = previous_instructions(call, 'codex', codex_home)
    other, other_owner = previous_instructions(call, 'claude', claude_home)
    other.write_bytes(b'# My instructions\n')
    notes = entry.parent / 'notes.md'
    notes.write_bytes(b'local notes')
    settings = codex_home / 'config.toml'
    settings.write_bytes(b'# personal settings\n')
    original_owner, original_other = owner.read_bytes(), other_owner.read_bytes()
    # Missing, extra, changed and linked source files fail before an install.
    extra = source / 'foreign.txt'
    extra.write_text('not a kit file')
    call(*command, error='installation-extra-file')
    extra.unlink()
    asset = source / 'share/shin-context/profiles/generic-source.json'
    original = asset.read_bytes()
    asset.write_bytes(original + b' ')
    call(*command, error='installation-file-changed')
    asset.write_bytes(original)
    alias = source / 'foreign-link'
    alias.symlink_to(asset)
    call(*command, error='installation-extra-file')
    alias.unlink()

    # Both the app and its dependency must be checked before starting a
    # candidate or reserving an installation. Keep all inventory hashes valid.
    def reject_incompatible_kit():
        candidate = work / 'incompatible kit'
        shutil.copytree(source, candidate)
        manifest_path = candidate / 'shin-kit.json'
        manifest_bytes = manifest_path.read_bytes()
        for binary in [candidate / 'Shin Monitor.app/Contents/MacOS/Shin Monitor', *candidate.rglob('*.dylib')]:
            original = binary.read_bytes()
            changed = future_macos(original)
            manifest = json.loads(manifest_bytes)
            row = next(row for row in manifest['files'] if row['path'] == str(binary.relative_to(candidate)))
            row['sha256'] = hashlib.sha256(changed).hexdigest()
            try:
                binary.write_bytes(changed)
                manifest_path.write_text(json.dumps(manifest))
                call('install-local', '--kit', candidate, *command[1:], executable=source / 'bin/shin-updater',
                     error='update-macos-incompatible')
                assert not prefix.exists() and not data.exists()
            finally:
                binary.write_bytes(original)
                manifest_path.write_bytes(manifest_bytes)

        shutil.rmtree(candidate)

    reject_incompatible_kit()

    # Never adopt a pre-existing prefix or a pre-existing project data home.
    prefix.mkdir(parents=True)
    (prefix / 'keep').write_text('keep')
    call(*command, error='installation-not-owned')
    (prefix / 'keep').unlink()
    prefix.rmdir()
    data.mkdir(mode=0o700)
    (data / 'keep').write_text('keep')
    call(*command, error='installation-home-conflict')
    (data / 'keep').unlink()

    # Existing user commands survive refusal; retry resumes the recorded intent.
    bin_dir.mkdir(exist_ok=True)
    foreign = bin_dir / 'shin-ce'
    foreign.write_text('user-owned command')
    call(*command, error='installation-command-conflict')
    assert foreign.read_text() == 'user-owned command' and not prefix.exists()
    foreign.unlink()
    assert owner.read_bytes() == original_owner and entry.read_bytes() == b'# Previous guidance\n'
    installed = call(*command)
    assert installed['agent_skills'] == {'codex': {'state': 'updated'}, 'claude': {'state': 'customized'}}, installed
    assert entry.read_bytes() == (source / 'share/shin-observer/agent-skills/codex/shin-context/SKILL.md').read_bytes()
    assert not (entry.parent / 'retired.md').exists() and notes.read_bytes() == b'local notes'
    assert settings.read_bytes() == b'# personal settings\n' and call('codex-skill')['state'] == 'current'
    assert other.read_bytes() == b'# My instructions\n' and other_owner.read_bytes() == original_other
    unchanged = owner.stat().st_mtime_ns
    assert call(*command)['agent_skills']['codex']['state'] == 'current'
    assert owner.stat().st_mtime_ns == unchanged
    # A matching reinstall still repairs outdated guidance. A status query
    # cannot adopt, restore or overwrite any of these copies.
    retry = user / 'another codex'
    env['CODEX_HOME'] = str(retry)
    entry, owner = previous_instructions(call, 'codex', retry)
    assert status()['integrity_verified'] and call('codex-skill')['state'] == 'update-available'
    repeated = call(*command)
    assert not repeated['changed'] and repeated['agent_skills']['codex']['state'] == 'updated'
    entry.unlink()
    assert call(*command)['agent_skills']['codex']['state'] == 'customized' and not entry.exists()
    newer = user / 'future codex'
    env['CODEX_HOME'] = str(newer)
    entry, owner = previous_instructions(call, 'codex', newer, '999.0.0')
    assert call(*command)['agent_skills']['codex']['code'] == 'agent-skill-version-conflict'
    assert entry.read_bytes() == b'# Previous guidance\n'
    saved = json.loads(owner.read_bytes())
    saved['version'] = '2.0.5-dev.0'
    saved['pending'] = {'directories': {'': saved['directory_identity']}, 'edits': [
        {'path': 'SKILL.md', 'before': entry.read_text(), 'after': hashlib.sha256(b'new').hexdigest()}]}
    owner.write_text(json.dumps(saved))
    interrupted = owner.read_bytes()
    assert call(*command)['agent_skills']['codex']['state'] == 'recovery-required'
    assert owner.read_bytes() == interrupted and entry.read_bytes() == b'# Previous guidance\n'
    del saved['pending']
    saved['bundle_revision'] = '0' * 64
    owner.write_text(json.dumps(saved))
    assert call(*command)['agent_skills']['codex']['code'] == 'agent-skill-state-invalid'
    assert entry.read_bytes() == b'# Previous guidance\n'
    owner.unlink()
    assert call(*command)['agent_skills']['codex']['state'] == 'unmanaged'
    assert not owner.exists() and entry.read_bytes() == b'# Previous guidance\n'
    env.pop('CODEX_HOME')
    env.pop('CLAUDE_CONFIG_DIR')
    assert installed['schema_version'] == 'shin.local-install-response.v1' and not installed['readiness_assessed']
    assert installed['changed'] and not installed['client_settings_changed']
    assert not installed['autostart_installed']
    receipt = json.loads((prefix / '.shin-installation.json').read_text())
    state_file = Path(receipt['control']) / 'state.json'
    assert status()['integrity_verified']

    # Kit-owned policy follows each fresh generation, without a historical
    # whitelist of permitted default edits. Project-owned registries stay pinned
    # in local_project_test; this fixture uses the extracted kit's real locator.
    probe_root, probe_home = user / 'bootstrap-policy', user / 'bootstrap-state'
    probe_root.mkdir()
    (probe_root / 'quota.cpp').write_text('int bootstrapQuota() { return 3; }\n')
    probe_args = ('init', '--no-service', '--root', probe_root, '--home', probe_home)
    call(*probe_args)
    probe_workspace = probe_home / 'projects' / hashlib.sha256(str(probe_root).encode()).hexdigest()
    before_binding = json.loads((probe_workspace / 'state.json').read_text())
    generation_file = probe_workspace / 'index-generation/state.json'
    previous_generation = json.loads(generation_file.read_text())
    previous_generation['kit_version'] = '0.0.0'
    generation_file.write_text(json.dumps(previous_generation))
    changed_policy = json.loads(original)
    changed_policy['sourceFactMaxFiles'] -= 137
    try:
        asset.write_text(json.dumps(changed_policy) + '\n')
        assert call(*probe_args)['rebuilt']
        after_binding = json.loads((probe_workspace / 'state.json').read_text())
        assert before_binding['profile_config_hash'] != after_binding['profile_config_hash']
        for key in before_binding.keys() - {'profile_config_hash', 'prepared_snapshot'}:
            assert before_binding[key] == after_binding[key], key
        assert (probe_root / 'quota.cpp').read_text() == 'int bootstrapQuota() { return 3; }\n'
    finally:
        asset.write_bytes(original)

    # The installed command must infer its owned prefix, including via its link.
    assert call('update-status', executable=bin_dir / 'shin-ce')['phase'] == 'idle'

    # Offline release-result review must not bypass an unfinished native journal.
    updates = data / 'updates'
    updates.mkdir(mode=0o700)
    update_state = updates / 'state.json'
    review = {'ok': False, 'phase': 'review-required', 'from_version': status()['version'],
              'version': status()['version'], 'error': {'code': 'fixture-outcome-unknown'}}
    update_state.write_text(json.dumps(review)); update_state.chmod(0o600)
    def update_status():
        run = subprocess.run([str(tool), 'update-status', '--prefix', str(prefix)], env=env,
                             capture_output=True, text=True, timeout=15)
        assert run.returncode == 1 and not run.stderr, (run.stdout, run.stderr)
        return json.loads(run.stdout)
    result = update_status()
    assert result['can_acknowledge'] and result['review_revision']
    before_review = update_state.read_bytes()
    call('update-acknowledge', '--prefix', prefix, '--revision', 'old-review', error='update-offer-changed')
    assert update_state.read_bytes() == before_review
    original_install_state = state_file.read_bytes()
    pending = json.loads(original_install_state)
    pending['resume_runtime'] = {'managed': False, 'running': False}
    save_state(pending)
    try:
        assert status()['recovery_pending']
        assert not update_status()['can_acknowledge']
        call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'], error='update-outcome-unknown')
        assert update_state.read_bytes() == before_review
    finally:
        state_file.write_bytes(original_install_state)
    assert not status()['recovery_pending']
    acknowledged = call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'])
    assert acknowledged['phase'] == 'reviewed' and acknowledged['ok']

    # A direct repair can supersede a failed older release. Explicit review is
    # bound to the verified current installation, not only the old attempt.
    with tempfile.TemporaryDirectory(prefix='shin-release.', dir='/tmp') as vanished:
        missing_stage = Path(vanished).resolve()
    superseded = {**review, 'from_version': '0.0.0', 'version': '0.0.1',
                  'staging': str(missing_stage), 'stage_identity': 'retired-temporary-directory'}
    update_state.write_text(json.dumps(superseded))
    result = update_status()
    assert result['can_acknowledge'] and result['current_version'] == status()['version']
    assert result['installation_verified'] and not result['native_recovery_pending']
    saved_review = update_state.read_bytes()
    # Even a valid receipt changing after review invalidates that review.
    receipt_file = prefix / '.shin-installation.json'
    original_receipt = receipt_file.read_bytes()
    receipt_file.write_bytes(original_receipt + b'\n')
    try:
        call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'], error='update-offer-changed')
        assert update_state.read_bytes() == saved_review
    finally:
        receipt_file.write_bytes(original_receipt)
    with (Path(receipt['control']) / 'observer.lock').open('r+') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'], error='writer-busy')
        assert update_state.read_bytes() == saved_review
    acknowledged = call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'])
    assert acknowledged['phase'] == 'reviewed' and acknowledged['ok'] and 'staging' not in acknowledged
    assert acknowledged['acknowledged_version'] == status()['version']
    # A substituted stage is retained rather than treated as a disappeared one.
    update_state.write_text(json.dumps(superseded))
    missing_stage.symlink_to(data, target_is_directory=True)
    try:
        result = update_status()
        call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'], error='update-staging-changed')
        assert missing_stage.is_symlink() and update_state.read_bytes() == saved_review
    finally:
        missing_stage.unlink()
    # A receiptless native installation is still not an acknowledgeable result.
    update_state.write_text(json.dumps({**review, 'phase': 'installing'}))
    result = update_status()
    assert not result['can_acknowledge']
    call('update-acknowledge', '--prefix', prefix, '--revision', result['review_revision'], error='update-outcome-unknown')
    update_state.write_text(json.dumps(acknowledged))
    again = call(*command)
    assert not again['changed']
    assert (bin_dir / 'shin-ce').is_symlink()

    # Native operation lock fences mutations, without serializing read requests.
    with (Path(receipt['control']) / 'observer.lock').open('r+') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        call('uninstall', '--prefix', prefix, error='writer-busy')
        call('init', executable=bin_dir / 'shin-ce', error='writer-busy')
    call('status', '--home', user / 'wrong-home', executable=bin_dir / 'shin-ce',
         error='installation-home-conflict')
    call('service-start', '--home', data, error='installation-home-conflict')
    assert not (user / 'wrong-home').exists()
    # Runtime uses the pinned data home even when caller HOME changes.
    alien = work / 'alien'
    alien.mkdir()
    changed_env = {**env, 'HOME': str(alien)}
    try:
        initialized = subprocess.run([str(bin_dir / 'shin-ce'), 'init'], cwd=root, env=changed_env,
                                     capture_output=True, text=True, timeout=90)
        assert initialized.returncode == 0, initialized.stdout + initialized.stderr
        query = call('query', 'portableQuota', executable=bin_dir / 'shin-ce')
        assert 'return 17' in query['source_context']
        assert not (alien / '.shin-ce').exists() and not (user / '.shin-ce').exists()
        wrong = subprocess.run([str(bin_dir / 'shin-mcp'), '--root', str(root), '--home', str(user / 'wrong-home')],
                               cwd=root, env=env, input='', capture_output=True, text=True, timeout=15)
        assert wrong.returncode == 2, (wrong.returncode, wrong.stdout, wrong.stderr)
        child = subprocess.Popen([str(bin_dir / 'shin-mcp'), '--root', str(root)], cwd=root, env=changed_env,
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            messages = [
                {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {
                    'protocolVersion': '2024-11-05', 'capabilities': {},
                    'clientInfo': {'name': 'native-install-test', 'version': '1'}}},
                {'jsonrpc': '2.0', 'method': 'notifications/initialized'},
                {'jsonrpc': '2.0', 'id': 2, 'method': 'tools/call', 'params': {
                    'name': 'shin_query', 'arguments': {'query': 'portableQuota'}}}]
            responses = {}
            for message in messages:
                child.stdin.write((json.dumps(message) + '\n').encode())
                child.stdin.flush()
                if 'id' not in message:
                    continue
                while message['id'] not in responses:
                    ready, _, _ = select.select([child.stdout], [], [], 15)
                    assert ready, 'MCP did not respond'
                    reply = json.loads(child.stdout.readline())
                    if 'id' in reply:
                        responses[reply['id']] = reply
            assert not responses[2]['result'].get('isError', False), responses
            assert 'return 17' in json.dumps(responses[2])
            child.stdin.close()
            child.stdin = None
            child.communicate(timeout=10)
            assert child.returncode == 0
        finally:
            if child.poll() is None:
                child.kill()
                child.communicate(timeout=10)
        verify = subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', str(prefix / 'Shin Monitor.app')],
                                capture_output=True, text=True, timeout=15)
        assert verify.returncode == 0, verify.stderr

        # Uninstall refuses changed/unowned files before stopping a service or deleting payload.
        unexpected = prefix / 'personal-note'
        unexpected.write_text('keep me')
        call('uninstall', '--prefix', prefix, error='installation-extra-file')
        assert unexpected.read_text() == 'keep me'
        unexpected.unlink()
        target_asset = prefix / asset.relative_to(source)
        target_asset.write_bytes(original + b' ')
        call('uninstall', '--prefix', prefix, error='installation-file-changed')
        target_asset.write_bytes(original)
        # A second artifact, even with the same version, cannot overwrite this kit.
        manifest_file = source / 'shin-kit.json'
        original_manifest = manifest_file.read_bytes()
        manifest = json.loads(original_manifest)
        asset.write_bytes(original + b' ')
        for entry in manifest['files']:
            if entry['path'] == str(asset.relative_to(source)):
                entry['sha256'] = hashlib.sha256(asset.read_bytes()).hexdigest()
                entry['size'] = asset.stat().st_size
        manifest_file.write_text(json.dumps(manifest))
        call(*command, error='installation-replacement-refused')
        manifest_file.write_bytes(original_manifest)
        asset.write_bytes(original)
        registry = (data / 'registry/state.json').read_bytes()
        history = list((data / 'service/history').iterdir())
        assert history
        removed = uninstall()
        assert removed['data_preserved'] and not prefix.exists()
        assert not (bin_dir / 'shin-ce').is_symlink()
        assert (data / 'registry/state.json').read_bytes() == registry
        assert (root / 'quota.cpp').read_text() == 'int portableQuota() { return 17; }\n'
        assert list((data / 'service/history').iterdir())
        assert not (data / 'service/rpc.sock').exists()
        assert uninstall()['phase'] == 'removed'
    finally:
        if (data / 'service/rpc.sock').exists():
            subprocess.run([str(prefix / 'bin/shin-ce'), 'service-stop'], cwd=root, env=env,
                           capture_output=True, text=True, timeout=20)

    # Reinstall preserves the original data and index route.
    call(*command)
    assert (data / 'registry/state.json').read_bytes() == registry
    assert status()['integrity_verified']
    state = json.loads(state_file.read_text())
    # Model interruption after publication, before link completion/installed receipt.
    state['phase'] = 'installing'
    save_state(state)
    (bin_dir / 'shin-mcp').unlink()
    call('status', executable=bin_dir / 'shin-ce', error='installation-incomplete')
    call(*command)
    assert status()['integrity_verified']

    # Model interruption late in uninstall, with payload and receipt already absent.
    state = json.loads(state_file.read_text())
    state['phase'] = 'removing'
    save_state(state)
    (prefix / '.shin-installation.json').unlink()
    (prefix / 'bin/shin-ce').unlink()
    (prefix / 'shin-kit.json').unlink()
    uninstall()
    assert not prefix.exists() and data.exists()

    # Real process interruption during a copy must remain resumable.
    child = subprocess.Popen([str(tool), *command], cwd=root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.monotonic() + 20
    stage = Path(receipt['control']) / 'payload'
    interrupted = False
    while time.monotonic() < deadline and child.poll() is None:
        if (stage / 'bin/shin-ce').exists():
            child.send_signal(signal.SIGKILL)
            interrupted = True
            break
        time.sleep(0.001)
    out, err = child.communicate(timeout=20)
    assert interrupted, (out, err)
    call(*command)
    assert status()['integrity_verified']
    uninstall()
    assert not stage.exists()
    # Interrupted staging allocation and the home claim's atomic journal resume.
    state = json.loads(state_file.read_text())
    state['phase'] = 'installing'
    state['receipt']['prefix_identity'] = ''
    save_state(state)
    stage.mkdir(mode=0o700)
    claim_file = data / 'installation/state.json'
    claim_file.with_name('state.pending').write_text('{"interrupted":')
    claim_file.with_name('state.pending').chmod(0o600)
    call(*command)
    assert status()['integrity_verified']

    # A foreground service releases its startup fence and remains stoppable.
    foreground = subprocess.Popen([str(bin_dir / 'shin-ce'), 'serve', '--registered'], cwd=root, env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 20
        while not (data / 'service/rpc.sock').exists() and foreground.poll() is None and time.monotonic() < deadline:
            time.sleep(0.02)
        assert (data / 'service/rpc.sock').exists()
        uninstall()
        out, err = foreground.communicate(timeout=15)
        assert foreground.returncode == 0, (out, err)
    finally:
        if foreground.poll() is None:
            foreground.kill()
            foreground.communicate(timeout=10)

    # Custom prefix overlaps the unused default home, not its actual data home.
    unusual = user / '.shin-ce/kit'
    unusual_args = ['install', '--prefix', str(unusual), '--bin-dir', str(user / 'other-bin'), '--home', str(user / 'other-data')]
    call(*unusual_args)
    assert call('installation', '--prefix', unusual)['integrity_verified']
    call('uninstall', '--prefix', unusual)
    fresh = work / 'fresh-user'
    fresh.mkdir(mode=0o700)
    env['HOME'] = str(fresh)
    fresh_claim = fresh / '.shin-ce/installation'
    fresh_claim.mkdir(mode=0o700, parents=True)
    (fresh / '.shin-ce').chmod(0o700)
    (fresh_claim / 'state.pending').write_text('{"interrupted":')
    (fresh_claim / 'state.pending').chmod(0o600)
    simple = call('install')
    assert simple['prefix'] == str(fresh / '.local/opt/shin-local')
    assert simple['home'] == str(fresh / '.shin-ce')
    assert call('installation')['integrity_verified']
    # Review both scopes using only known client settings in this disposable home.
    for key in ('CODEX_HOME', 'CLAUDE_CONFIG_DIR', 'XDG_CONFIG_HOME', 'OPENCODE_CONFIG', 'HERMES_HOME'):
        env.pop(key, None)
    fresh_prefix, fresh_data = Path(simple['prefix']), Path(simple['home'])
    installed = fresh_prefix / 'bin/shin-ce'
    server = {'command': str(fresh_prefix / 'bin/shin-mcp'), 'args': ['--home', str(fresh_data)]}
    codex = fresh / '.codex/config.toml'
    codex.parent.mkdir()
    codex_other = '# user comment\n[mcp_servers.peer]\ncommand = "peer"\n'
    codex.write_text(codex_other + '[mcp_servers.shin]\ncommand = ' + json.dumps(server['command']) +
                     '\nargs = ' + json.dumps(server['args']) + '\n')
    command_code = fresh / '.commandcode/mcp.json'
    command_code.parent.mkdir()
    command_code.write_text(json.dumps({'mcpServers': {'shin': server, 'peer': {'command': 'peer'}}}))
    claude = fresh / '.claude.json'
    foreign = json.dumps({'mcpServers': {'shin': {'command': '/another/shin-mcp', 'args': []}}})
    claude.write_text(foreign)
    state_probe = fresh_data / 'retained-history'
    state_probe.write_text('private history')
    (fresh_data / 'source-link').symlink_to(root, target_is_directory=True)
    before = codex.read_bytes()
    kit_review = call('uninstall', '--preview', executable=installed)
    assert not kit_review['full'] and not kit_review['client_settings']
    assert kit_review['home'] == str(fresh_data) and (fresh_prefix / 'bin/shin-ce').exists()
    assert call('uninstall', '--revision', kit_review['revision'], executable=installed)['data_preserved']
    assert codex.read_bytes() == before and claude.read_text() == foreign
    assert state_probe.read_text() == 'private history'
    call('install')

    # A stale or absent review must leave the service, binaries and settings intact.
    call('uninstall', '--full', executable=installed, error='uninstall-review-required')
    review = call('uninstall', '--preview', '--full', executable=installed)
    assert review['full'] and review['home'] == str(fresh_data)
    assert {row['path'] for row in review['client_settings']} == {str(codex), str(command_code)}
    assert 'private history' not in json.dumps(review) and 'user comment' not in json.dumps(review)
    codex.write_text(codex.read_text() + '# concurrent edit\n')
    call('uninstall', '--full', '--revision', review['revision'], executable=installed, error='uninstall-review-changed')
    assert state_probe.exists() and installed.exists() and codex.read_text().endswith('# concurrent edit\n')
    review = call('uninstall', '--preview', '--full', executable=installed)
    assert not call('uninstall', '--full', '--revision', review['revision'], executable=installed)['data_preserved']
    assert not fresh_data.exists() and not fresh_prefix.exists()
    assert codex.read_text() == codex_other + '# concurrent edit\n'
    assert json.loads(command_code.read_text()) == {'mcpServers': {'peer': {'command': 'peer'}}}
    assert claude.read_text() == foreign
    assert (root / 'quota.cpp').read_text() == 'int portableQuota() { return 17; }\n'

    # A resumed removal uses the old data directory's identity after its rename.
    call('install')
    receipt = json.loads((fresh_prefix / '.shin-installation.json').read_text())
    journal = Path(receipt['control']) / 'state.json'
    saved = json.loads(journal.read_text())
    saved.update(phase='removing', full_uninstall=True, retiring_data=True, data_staged=True)
    journal.write_text(json.dumps(saved))
    staged = fresh_data.parent / ('.shin-uninstall-' + hashlib.sha256(receipt['home_identity'].encode()).hexdigest()[:24])
    fresh_data.rename(staged)
    fresh_data.mkdir(mode=0o700)
    (fresh_data / 'replacement').write_text('preserve replacement data')
    resumed = call('uninstall', '--preview', '--full', executable=installed)
    assert resumed['resuming'] and resumed['data_path'] == str(staged)
    assert not call('uninstall', '--full', '--revision', resumed['revision'], executable=installed)['data_preserved']
    assert not staged.exists() and (fresh_data / 'replacement').read_text() == 'preserve replacement data'
    print(json.dumps({'ok': True, 'native_installation': True, 'data_preserved': True,
                      'copy_interruption_resumed': True, 'home_routing': True,
                      'reviewed_full_removal': True,
                      'archive_verified': bool(args.archive),
                      'client_settings_changed': False, 'live_installation_changed': False}))
