#!/usr/bin/env python3
"""Qualify a real previous/candidate kit pair in disposable homes, without fetching or installing live."""
import argparse
from contextlib import closing
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import shutil
import stat
import sqlite3
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from integration_test import Fixture

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--previous-kit', required=True, type=Path)
parser.add_argument('--candidate-kit', required=True, type=Path)
parser.add_argument('--report', required=True, type=Path)
parser.add_argument('--scenario', choices=['forward', 'rollback', 'rollback-resume', 'interrupted', 'missing-profile', 'edited-marker'], default='forward')
parser.add_argument('--with-marker', action='store_true')
parser.add_argument('--managed', action='store_true', help='enroll both folders with plain init')
parser.add_argument('--fresh-updater', action='store_true', help='exercise the independent updater entry for the forward transition')
args = parser.parse_args()
if args.fresh_updater and args.scenario != 'forward':
    parser.error('--fresh-updater requires the forward scenario')
if args.managed and (args.with_marker or args.scenario in ('missing-profile', 'edited-marker')):
    parser.error('Profile and marker fixtures require the legacy enrollment path')
old, candidate = args.previous_kit.resolve(), args.candidate_kit.resolve()
old_manifest = json.loads((old / 'shin-kit.json').read_text())
new_manifest = json.loads((candidate / 'shin-kit.json').read_text())
old_identity = json.loads(subprocess.check_output([str(old / 'bin/shin-context'), '--version'], text=True))
new_identity = json.loads(subprocess.check_output([str(candidate / 'bin/shin-context'), '--version'], text=True))
assert old_identity['version'] == old_manifest['core_version'] and new_identity['version'] == new_manifest['core_version']
evidence = {'previous': old_manifest['version'], 'candidate': new_manifest['version'],
            'scenario': args.scenario, 'managed': args.managed, 'live_installation_changed': False}

with tempfile.TemporaryDirectory(prefix='shin-format-update-', dir=Path.home() if args.fresh_updater else '/tmp') as temporary:
    work = Path(temporary).resolve()
    user = work / 'user'; user.mkdir(mode=0o700)
    prefix, home, commands = user / 'kit', user / 'data', user / 'bin'
    env = {'HOME': str(user), 'PATH': '', 'LC_ALL': 'C'}
    f = Fixture(work, 'canonical')
    profile = json.loads(f.profile_path.read_text())
    profile.update(sourceFactRoots=['src'], sourceFactExtensions=['.cpp'], bootstrapOnly=False,
        evalCases=[{'id':'limit-owner','query':'readLimit','mustPaths':['src/limit.cpp'],'limit':8,'perDocLimit':2}],
        packEvalCases=[{'id':'limit-pack','mustPaths':['src/limit.cpp'],'expectedComplete':True,'request':{
            'schema_version':'shin.task-request.v1','request_id':'limit-pack',
            'task':{'objective':'Locate the declared limit.','must':[{'id':'limit','query':'readLimit'}]},
            'budget':{'max_evidence_bytes':12000,'max_records':8,'per_query_records':8,'per_document_records':2}}}])
    marker = None
    if args.with_marker:
        marker = f.root / 'docs/machine/shin-project-adoption-v1.json'
        marker.parent.mkdir(parents=True)
        template = Path(__file__).resolve().parents[2] / 'tests/fixtures/adoption/root/docs/machine/shin-project-adoption-v1.json'
        adoption = json.loads(template.read_text())
        adoption['engine']['generatorIdentity'] = old_identity['generator_version']
        adoption['profile']['id'] = 'observer-fixture'
        adoption['index']['key'] = 'index'
        marker.write_text(json.dumps(adoption, indent=2) + '\n')
        (f.root / 'AGENTS.md').write_text('Context epoch: fixture-shin-v1.12-2026-07-19.\n'
            'Use docs/machine/shin-project-adoption-v1.json and profile observer-fixture.\n')
        profile['agentStartPaths'] += ['AGENTS.md', 'docs/machine/shin-project-adoption-v1.json']
    f.profile_path.write_text(json.dumps(profile))
    (f.root / 'src').mkdir(); (f.root / 'src/limit.cpp').write_text('int readLimit() { return 7; }\n')
    bootstrap = user / 'project'; bootstrap.mkdir()
    (bootstrap / 'limit.cpp').write_text('int readLimit() { return 17; }\n')
    roots = [f.root, bootstrap]
    workspaces = [home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest() for root in roots]
    outputs = [workspaces[0] / 'index' if args.managed else f.out, workspaces[1] / 'index']

    def call(tool, *words, error=None):
        result = subprocess.run([str(tool), *map(str, words)], cwd=work, env=env,
                                capture_output=True, text=True, timeout=150)
        value = json.loads(result.stdout or result.stderr)
        if error:
            assert result.returncode == 2 and value['error']['code'] == error, value
        else:
            assert result.returncode == 0 and value.get('ok'), value
        return value

    def ce(*words):
        return call(prefix / 'bin/shin-ce', *words, '--home', home)

    def generators():
        return [json.loads((out / 'docs/kb/generated/manifest.json').read_text())['generator_version'] for out in outputs]

    child = None
    try:
        call(old / 'bin/shin-ce', 'install', '--prefix', prefix, '--bin-dir', commands, '--home', home)
        if args.managed:
            (f.root / '.shinignore').write_text('excluded.cpp\n')
            (f.root / 'excluded.cpp').write_text('int excludedLimit() { return 33; }\n')
            ce('init', '--root', f.root)
        else:
            call(prefix / 'bin/shin-context', '--root', f.root, '--profile', 'observer-fixture',
                 '--profile-dir', f.profiles, '--out-dir', f.out, 'build')
            call(prefix / 'bin/shin-observer', 'sample', '--config', f.config)
            ce('init', '--root', f.root, '--observer-config', f.config, '--manage-index')
        ce('init', '--root', bootstrap)
        ce('service-start')
        for root in roots:
            assert ce('query', 'readLimit', '--service', '--root', root)['local_ready']
        before_generators = generators()
        assert before_generators == [old_identity['generator_version']] * 2, before_generators
        bindings = [json.loads((workspace / 'state.json').read_text()) for workspace in workspaces]
        protected = {p: p.read_bytes() for p in [home / 'registry/state.json', home / 'identity/state.json', f.config, f.profile_path,
                                                bootstrap / 'limit.cpp', f.root / 'src/limit.cpp', f.root / 'README.md']}
        if marker:
            protected[marker] = marker.read_bytes()
            marker_permissions = stat.S_IMODE(marker.stat().st_mode)
            protected[f.root / 'AGENTS.md'] = (f.root / 'AGENTS.md').read_bytes()
        grant_path = workspaces[0] / 'publication/state.json'
        if args.managed:
            assert not grant_path.exists()
            assert all(b['source_selection'] == 'automatic-project-files' for b in bindings)
            for path in (f.root / '.shinignore', f.root / 'excluded.cpp'):
                protected[path] = path.read_bytes()
        else:
            grant = grant_path.read_bytes()
        history = home / 'service/history/telemetry.sqlite'; inode = history.stat().st_ino
        history_deadline = time.monotonic() + 5
        while True:
            with closing(sqlite3.connect(f'file:{history}?mode=ro', uri=True)) as db:
                retained = db.execute('SELECT kind,at_ms,project,method,outcome,request_id FROM events').fetchall()
            if sum(row[0] == 'request' and row[3] == 'query' for row in retained) >= 2: break
            assert time.monotonic() < history_deadline, 'both service queries must reach retained history'
            time.sleep(.02)
        if args.scenario == 'edited-marker':
            assert marker
            edited = json.loads(marker.read_text()); edited['summary'] += ' Owner edit awaiting review.'
            marker.write_text(json.dumps(edited, indent=2) + '\n')
            protected[marker] = marker.read_bytes()
        if args.scenario == 'missing-profile':
            protected.pop(f.profile_path)
            f.profile_path.unlink()
        if args.scenario in ('forward', 'missing-profile', 'edited-marker'):
            evidence['update'] = call(candidate / 'bin/shin-updater', 'install-local', '--kit', candidate, '--prefix', prefix) if args.fresh_updater else \
                call(candidate / 'bin/shin-ce', 'update', '--prefix', prefix)
            evidence['fresh_updater'] = args.fresh_updater
        else:
            # At metadata migration/readiness observation, interrupt the process
            # or inject a hard engine-identity conflict. Ordinary maintenance
            # locks now mean project pending, not a reason to roll back binaries.
            with (workspaces[1] / 'observer.lock').open('r+') as lock:
                child = subprocess.Popen([str(candidate / 'bin/shin-ce'), 'update', '--prefix', str(prefix), '--progress-json'],
                    cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                pending = b''; injected = False; final_response = None; until = time.monotonic() + 150
                boundary_binding = None
                binding_file = workspaces[1] / 'state.json'
                while child.poll() is None:
                    assert time.monotonic() < until, 'update progress timeout'
                    if not select.select([child.stderr], [], [], .1)[0]: continue
                    block = os.read(child.stderr.fileno(), 8192)
                    if not block: break
                    pending += block
                    while b'\n' in pending:
                        line, pending = pending.split(b'\n', 1); frame = json.loads(line)
                        if 'error' in frame: final_response = frame
                        if frame.get('step') == 14 and not frame.get('received') and not injected:
                            os.kill(child.pid, signal.SIGSTOP)
                            assert json.loads((prefix / 'shin-kit.json').read_text())['version'] == new_manifest['version']
                            injected = True
                            if args.scenario == 'interrupted': child.kill(); break
                            boundary_binding = binding_file.read_bytes()
                            invalid = json.loads(boundary_binding)
                            invalid['root_identity'] = 'fixture-replaced-root'
                            binding_file.write_text(json.dumps(invalid)); binding_file.chmod(0o600)
                            os.kill(child.pid, signal.SIGCONT)
                        if frame.get('step') == 16 and injected and args.scenario != 'rollback-resume':
                            os.kill(child.pid, signal.SIGSTOP)
                            binding_file.write_bytes(boundary_binding)
                            os.kill(child.pid, signal.SIGCONT)
                output, error = child.communicate(timeout=20)
                assert injected, (output, error, pending)
                if args.scenario in ['rollback', 'rollback-resume']:
                    for line in (output + error + pending).splitlines():
                        frame = json.loads(line)
                        if 'error' in frame: final_response = frame
                    value = final_response
                    evidence['update'] = value
                    expected_error = 'installation-update-recovery-required' if args.scenario == 'rollback-resume' else 'installation-update-rolled-back'
                    assert child.returncode == 2 and value['error']['code'] == expected_error, value
                    if args.scenario == 'rollback-resume':
                        binding_file.write_bytes(boundary_binding)
                        # The protected previous CLI can refuse ordinary commands
                        # before its rollback journal completes. Resume only via
                        # the same verified candidate. A prior controller's
                        # still-observed fixture identity refusal can settle
                        # after the filesystem binding is restored.
                        admission_deadline = time.monotonic() + 60
                        while True:
                            resumed = subprocess.run([str(candidate / 'bin/shin-ce'), 'update', '--prefix', str(prefix)],
                                cwd=work, env=env, capture_output=True, text=True, timeout=150)
                            finish = json.loads(resumed.stdout or resumed.stderr)
                            assert resumed.returncode == 2, finish
                            code = finish['error']['code']
                            if code == 'installation-update-rolled-back': break
                            diagnostic = json.dumps(finish['error'].get('diagnostic', {}))
                            assert code in ('installation-service-not-ready', 'installation-update-recovery-required') and (
                                'binding-identity-changed' in diagnostic or 'local-identity-conflict' in diagnostic), finish
                            assert time.monotonic() < admission_deadline, finish
                            time.sleep(.2)
                        evidence['resumed_rollback'] = finish
                else:
                    evidence['update'] = call(candidate / 'bin/shin-ce', 'update', '--prefix', prefix)
                child = None
        old_preserved = args.scenario in ['rollback','rollback-resume']
        expected = old_manifest if old_preserved else new_manifest
        installed = call(prefix / 'bin/shin-ce', 'installation', '--prefix', prefix)
        assert installed['version'] == expected['version'] and installed['integrity_verified'] and not installed['recovery_pending'], installed
        for root in roots:
            ready_deadline = time.monotonic() + 60
            while True:
                probe = subprocess.run([str(prefix / 'bin/shin-ce'), 'query', 'readLimit', '--service', '--root', str(root), '--home', str(home)],
                    cwd=work, env=env, capture_output=True, text=True, timeout=35)
                if probe.returncode == 0:
                    result = json.loads(probe.stdout); break
                assert time.monotonic() < ready_deadline, (probe.stdout, probe.stderr)
                time.sleep(.1)
            assert result['local_ready'] and 'readLimit' in result['source_context'] and result['transport'] == 'local-socket-v1', result
        # The old publication and receipt remain usable by the previous kit
        # during rollback. Only current private outputs qualify the new kit.
        assert generators() == before_generators
        selected = outputs if old_preserved else [workspace / 'automatic/index' for workspace in workspaces]
        after_generators = [json.loads((out / 'docs/kb/generated/manifest.json').read_text())['generator_version'] for out in selected]
        assert after_generators == [old_identity['generator_version'] if old_preserved else new_identity['generator_version']] * 2
        for workspace, before in zip(workspaces, bindings):
            assert json.loads((workspace / 'state.json').read_text()) == before
            if not old_preserved:
                current = json.loads((workspace / 'automatic/state.json').read_text())
                assert current['source_selection'] == 'automatic-project-files'
                assert current['workspace_identity'] == before['workspace_identity']
        if marker:
            assert marker.read_bytes() == protected[marker]
            assert stat.S_IMODE(marker.stat().st_mode) == marker_permissions
            evidence['marker_preserved'] = True
        if args.managed:
            assert not grant_path.exists()
            active = json.loads((selected[0] / 'docs/kb/generated/manifest.json').read_text())
            paths = {row['path'] for row in active['source_fact_sources']}
            assert 'src/limit.cpp' in paths and 'excluded.cpp' not in paths
            evidence['exclusions_preserved'] = True
        else:
            assert grant_path.read_bytes() == grant
        if args.scenario == 'missing-profile': assert not f.profile_path.exists()
        assert all(p.read_bytes() == content for p, content in protected.items())
        assert history.stat().st_ino == inode
        with closing(sqlite3.connect(f'file:{history}?mode=ro', uri=True)) as db:
            current = db.execute('SELECT kind,at_ms,project,method,outcome,request_id FROM events').fetchall()
            assert all(row in current for row in retained)
            assert db.execute('PRAGMA quick_check').fetchone()[0] == 'ok'
        evidence.update(ok=True, generators=after_generators, retained_events=len(retained),
                        bindings_preserved=True, private_outputs=not old_preserved, authority_preserved=True, history_preserved=True)
    finally:
        if child and child.poll() is None: child.kill(); child.communicate(timeout=20)
        if (home / 'service/rpc.sock').exists():
            for executable in [prefix / 'bin/shin-ce', candidate / 'bin/shin-ce', old / 'bin/shin-ce']:
                result = subprocess.run([str(executable), 'service-stop', '--home', str(home)],
                                        env=env, capture_output=True, timeout=30)
                if result.returncode == 0: break
            assert result.returncode == 0, (result.stdout, result.stderr)
        # Stop acknowledgement precedes the final watch/history flush. Do not
        # remove the fixture while its service still owns the lifetime lease.
        lease = home / 'service/observer.lock'
        if lease.exists():
            with lease.open('r+') as lock:
                deadline = time.monotonic() + 20
                while True:
                    try:
                        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        fcntl.flock(lock, fcntl.LOCK_UN)
                        break
                    except BlockingIOError:
                        assert time.monotonic() < deadline, 'fixture service did not stop'
                        time.sleep(.02)
        args.report.write_text(json.dumps(evidence, indent=2) + '\n')
evidence['cleanup_complete'] = True
args.report.write_text(json.dumps(evidence, indent=2) + '\n')
print(json.dumps({k:v for k,v in evidence.items() if k != 'update'}))
