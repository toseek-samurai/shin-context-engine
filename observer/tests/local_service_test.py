#!/usr/bin/env python3
"""Native Unix-socket service and process-worker boundaries; no runtime Python."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing, contextmanager
import fcntl
import hashlib
import errno
import json
import os
import select
from pathlib import Path
import signal
import shutil
import socket
import sqlite3
import struct
import subprocess
import tempfile
import time
import unittest

import local_project_test as fixtures


class LocalServiceTests(unittest.TestCase):
    run_ce = fixtures.LocalProjectTests.run_ce
    init = fixtures.LocalProjectTests.init
    file_map = fixtures.LocalProjectTests.file_map
    workspace = fixtures.LocalProjectTests.workspace

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='shin-ipc-', dir='/tmp')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name).resolve()
        self.root = self.base / 'project'
        self.root.mkdir()
        (self.root / 'limits.js').write_text('export function readLimit() { return 7; }\n')
        (self.root / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
        self.home = self.base / 'home'
        self.endpoint = self.home / 'service/rpc.sock'
        self.identity = json.loads(subprocess.check_output([str(fixtures.TOOL), '--version'], text=True))
        self.roots = [self.root]
        self.init()

    def start(self, tool=fixtures.TOOL, ready=True):
        args = [str(tool), 'serve', '--home', str(self.home)]
        for root in self.roots:
            args += ['--root', str(root)]
        child = subprocess.Popen(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, umask=0,
                                 env={**os.environ, 'PATH': '', 'LC_ALL': 'C'})
        def cleanup():
            if child.poll() is None:
                child.send_signal(signal.SIGCONT)
                child.terminate()
            try:
                child.communicate(timeout=15)
            except subprocess.TimeoutExpired:
                child.kill()
                child.communicate()
                self.fail('native service failed to stop')
        self.addCleanup(cleanup)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if child.poll() is not None:
                self.fail('service failed startup: ' + str(child.communicate()))
            if self.endpoint.exists():
                self.assertEqual(self.endpoint.stat().st_mode & 0o777, 0o600)
                try:
                    status = self.raw('service-status')
                    readers = status.get('result', {}).get('resident_projects', [])
                    prepared = {row['root'] for row in readers if row['ready']}
                    if status.get('ok') and (not ready or prepared == {str(root) for root in self.roots}):
                        return child
                except (OSError, ValueError):
                    pass
            time.sleep(0.03)
        self.fail('service did not become reachable')

    def frame(self, command, root=None, **extra):
        return {'schema_version': 'shin.local-rpc.v1', 'request_id': 'test-request',
                'observer_version': self.identity['version'], 'core_version': self.identity['core_version'],
                'command': command, 'root': str(root or self.root), 'query': '', 'path': '', 'record': '',
                'snapshot': '', **extra}

    def test_superseded_generator_is_rebuilt_from_source_without_an_allowlist(self):
        self.previous_generator_rebuild('shin-generator-unlisted-fixture')

    def test_direct_automatic_binding_replaces_both_kit_and_lexical_format(self):
        self.previous_generator_rebuild('shin-generator-v29-static-impact', previous_kit=True)

    def test_missing_receipt_runs_full_validation_then_hands_off_to_reader(self):
        receipt = self.workspace() / 'qualification/state.json'
        prior = json.loads(receipt.read_text())
        receipt.unlink()
        self.start()
        state = self.raw('service-status')['result']
        ready = state['resident_projects'][0]['preparation']
        self.assertEqual(ready['snapshot_id'], prior['snapshot_id'])
        self.assertEqual(json.loads(receipt.read_text())['snapshot_id'], ready['snapshot_id'])
        self.assertFalse(ready.get('startup_qualification'))
        self.assertTrue(ready['live_checks_reused'], ready)
        phases = ready['reader_preparation']['phase_ms']
        for stage in ('qualification-snapshot', 'qualification-generation', 'qualification-profile', 'final-verification'):
            self.assertIn(stage, phases)
        self.assertNotIn('qualification-doctor', phases)
        cold = state['telemetry']['refresh_diagnostics'][0]
        for gate in ('profile-check', 'check', 'doctor', 'vacuum', 'freshness'):
            self.assertIn('validation-' + gate, cold['phases'])
        self.assertFalse(cold['work']['live_checks_reused'])
        self.assertNotIn('live_qualification', json.dumps(state))
        self.assertIn('return 7;', self.raw('query', query='readLimit')['result']['source_context'])

    def previous_generator_rebuild(self, previous_generator, previous_kit=False):
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        manifest = workspace / 'index/docs/kb/generated/manifest.json'
        original = manifest.read_text()
        self.assertIn('shin-generator-v32-compact-rows', original)
        prior = original.replace('shin-generator-v32-compact-rows', previous_generator)
        if previous_kit:
            # Only raw integrity is relevant to replacing the private index.
            # The old vocabulary must never be decoded as current data.
            prior = prior.replace('shin.lexical.v2', 'shin.lexical.v1')
        manifest.write_text(prior)
        value = 1469598103934665603
        for byte in prior.encode():
            value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
        binding_path = workspace / 'state.json'
        binding = json.loads(binding_path.read_text())
        expected_kit = binding['source_kit']
        if previous_kit:
            binding['source_kit'] = 'prior-kit/' + previous_generator
        binding['generator_version'] = previous_generator
        binding['prepared_snapshot'] = f'fnv1a64:{value:016x}'
        binding_path.write_text(json.dumps(binding))
        sentinel = self.home / 'retained-user-state'
        sentinel.write_text('not derived from project sources')
        before_sources = self.file_map(self.root)
        self.start()
        response = self.raw('query', query='readLimit')
        self.assertTrue(response['ok'], response)
        self.assertIn('return 7;', response['result']['source_context'])
        current = json.loads(manifest.read_text())
        self.assertEqual(current['generator_version'], 'shin-generator-v32-compact-rows')
        self.assertEqual(current['term_index_format'], 'shin.lexical.v2')
        final_binding = json.loads(binding_path.read_text())
        self.assertEqual(final_binding['generator_version'], current['generator_version'])
        self.assertEqual(final_binding['source_kit'], expected_kit)
        self.assertEqual(sentinel.read_text(), 'not derived from project sources')
        self.assertEqual(before_sources, self.file_map(self.root))

    def test_headless_status_is_read_only_and_json_remains_default(self):
        def text_status(command, *extra, home=None):
            return subprocess.run([str(fixtures.TOOL), command, '--text', '--home', str(home or self.home),
                                   '--root', str(self.root), *extra], capture_output=True, text=True,
                                  timeout=10, env={**os.environ, 'PATH': ''})
        child = self.start()
        before = self.raw('service-status')['result']
        overview = text_status('service-status')
        self.assertEqual(overview.returncode, 0, overview.stderr)
        self.assertIn('Shin service: running', overview.stdout)
        self.assertIn(str(self.root), overview.stdout)
        project = text_status('status', '--service')
        self.assertEqual(project.returncode, 0, project.stderr)
        self.assertIn('Search: ready', project.stdout)
        after = self.raw('service-status')['result']
        self.assertEqual(before['instance_id'], after['instance_id'])
        self.assertEqual(before['telemetry']['request_metrics'], after['telemetry']['request_metrics'])
        self.assertEqual(text_status('service-status', '--text').returncode, 2)
        child.terminate()
        child.communicate(timeout=15)
        stopped = text_status('service-status')
        self.assertEqual(stopped.returncode, 2)
        self.assertIn('Shin status unavailable:', stopped.stderr)
        self.assertFalse(self.endpoint.exists())
        missing = self.base / 'missing-home'
        self.assertEqual(text_status('service-status', home=missing).returncode, 2)
        self.assertFalse(missing.exists())

    def test_reset_clients_cannot_stop_shared_service(self):
        child = self.start()
        before = self.raw('service-status')['result']
        frame = (json.dumps(self.frame('service-status')) + '\n').encode()
        for index in range(256):
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(1)
                try:
                    client.connect(str(self.endpoint))
                    # Exercise peers leaving before a request, during framing,
                    # and before their reply is consumed.
                    if index % 3:
                        client.sendall(frame if index % 3 == 1 else frame[:len(frame) // 2])
                    client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
                except OSError:
                    # A bounded backlog may reject an individual connection.
                    # It must not terminate the service or replace its identity.
                    pass
            if index % 8 == 0:
                time.sleep(0.01)
                self.assertIsNone(child.poll(), 'a reset client terminated the shared service')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            self.assertIsNone(child.poll(), 'a reset client terminated the shared service')
            status = subprocess.run([str(fixtures.TOOL), 'service-status', '--home', str(self.home)],
                                    text=True, capture_output=True, timeout=3)
            if status.returncode == 0:
                after = json.loads(status.stdout)
                break
            self.assertEqual(status.returncode, 2, status.stderr)
            error = json.loads(status.stderr)['error']
            self.assertIn(error['code'], ('service-unavailable', 'service-disconnected', 'service-busy'))
            if error['code'] == 'service-busy':
                self.assertIn(error['diagnostic']['reason'], ('connection-backlog', 'connection-capacity'))
                self.assertFalse(error['diagnostic']['execution_started'])
            time.sleep(0.01)
        else:
            self.fail('service did not become reachable after the reset-client burst')
        self.assertEqual(before['instance_id'], after['instance_id'])
        self.assertIsNone(child.poll())
        self.assertIn('return 7;', self.raw('query', query='readLimit')['result']['source_context'])

    def test_connection_overflow_returns_correlated_busy_without_execution(self):
        child = self.start()
        before = self.raw('service-status')['result']
        os.kill(child.pid, signal.SIGSTOP)
        try:
            occupied = [self.connect() for _ in range(8)]
        finally:
            os.kill(child.pid, signal.SIGCONT)
        # Wait for room in the native backlog without replaying submitted requests.
        # The eight idle clients still hold the normal connection slots.
        connect_deadline = time.monotonic() + 1
        for index in range(4):
            response = self.raw('query', query='readLimit', request_id=f'overflow-{index}',
                                connect_deadline=connect_deadline)
            self.assertFalse(response['ok'], response)
            self.assertEqual(response['request_id'], f'overflow-{index}')
            self.assertEqual(response['error']['code'], 'service-busy')
            self.assertEqual(response['error']['diagnostic']['reason'], 'connection-capacity')
            self.assertFalse(response['error']['diagnostic']['execution_started'])
        # Even a capacity refusal preserves version/shape validation.
        wrong = self.raw('query', query='readLimit', observer_version='0.0.0',
                         connect_deadline=connect_deadline)
        self.assertEqual(wrong['error']['code'], 'service-version-mismatch')
        for client in occupied:
            client.close()
        deadline = time.monotonic() + 2
        while True:
            response = self.raw('service-status')
            if response['ok']:
                after = response['result']
                break
            self.assertEqual(response['error']['code'], 'service-busy', response)
            self.assertLess(time.monotonic(), deadline, response)
            time.sleep(.01)
        self.assertEqual(before['instance_id'], after['instance_id'])
        self.assertEqual(after['query_workers'], 0)
        self.assertEqual(after['waiting_requests'], 0)
        self.assertTrue(self.raw('query', query='readLimit')['ok'])

    def test_full_unix_backlog_is_busy_while_live_lease_is_held(self):
        child = self.start()
        os.kill(child.pid, signal.SIGSTOP)
        try:
            for _ in range(32):
                client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.addCleanup(client.close)
                client.setblocking(False)
                try:
                    client.connect(str(self.endpoint))
                except OSError as error:
                    self.assertIn(error.errno, (errno.EAGAIN, errno.EWOULDBLOCK, errno.ECONNREFUSED))
                    break
            else:
                self.fail('bounded Unix backlog never filled')
            result = subprocess.run([str(fixtures.TOOL), 'service-status', '--home', str(self.home)],
                                    text=True, capture_output=True, timeout=3)
            self.assertEqual(result.returncode, 2)
            error = json.loads(result.stderr)['error']
            self.assertEqual(error['code'], 'service-busy', error)
            self.assertEqual(error['diagnostic']['reason'], 'connection-backlog')
            self.assertFalse(error['diagnostic']['execution_started'])
        finally:
            os.kill(child.pid, signal.SIGCONT)

    def test_stale_unix_socket_without_service_lease_is_unavailable(self):
        directory = self.endpoint.parent
        directory.mkdir(mode=0o700)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stale:
            stale.bind(str(self.endpoint))
            self.endpoint.chmod(0o600)
        result = subprocess.run([str(fixtures.TOOL), 'service-status', '--home', str(self.home)],
                                text=True, capture_output=True, timeout=3)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(json.loads(result.stderr)['error']['code'], 'service-unavailable')

    def connect(self, deadline=None):
        while True:
            client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            client.settimeout(10)
            try:
                client.connect(str(self.endpoint))
            except OSError as error:
                client.close()
                if (deadline is None or time.monotonic() >= deadline or
                        error.errno not in (errno.EAGAIN, errno.EWOULDBLOCK, errno.ECONNREFUSED)):
                    raise
                time.sleep(.01)
            else:
                self.addCleanup(client.close)
                return client

    def receive(self, client):
        data = b''
        while not data.endswith(b'\n'):
            part = client.recv(8192)
            self.assertTrue(part, data)
            data += part
            self.assertLessEqual(len(data), 128 * 1024)
        return json.loads(data)

    def raw(self, command, root=None, *, connect_deadline=None, **extra):
        with self.connect(connect_deadline) as client:
            client.sendall((json.dumps(self.frame(command, root, **extra)) + '\n').encode())
            return self.receive(client)

    def test_five_projects_native_queries_followup_and_automatic_refresh(self):
        for index in range(1, 5):
            root = self.base / f'project-{index}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {7 + index}; }}\n')
            (root / 'README.md').write_text(f'# Project {index}\n\nreadLimit owns the ceiling.\n')
            self.init(root=root)
            self.roots.append(root)
        child = self.start()
        self.assertEqual(self.endpoint.stat().st_mode & 0o777, 0o600)
        for index, root in enumerate(self.roots):
            result = self.run_ce('query', 'readLimit', '--service', root=root)
            self.assertEqual(result['transport'], 'local-socket-v1')
            self.assertEqual(result['root'], str(root))
            self.assertIn(f'return {7 + index};', result['source_context'])
            read = self.run_ce('read', 'limits.js', '--snapshot', result['snapshot_id'], '--service', root=root)
            self.assertTrue(read['ok'])
        (self.root / 'limits.js').write_text('export function readLimit() { return 77; }\n')
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            result = self.raw('query', query='readLimit')
            if result.get('ok') and 'return 77;' in result['result']['source_context']:
                break
            time.sleep(0.1)
        else:
            self.fail('service did not refresh before native query')
        self.assertIn('return 8;', self.run_ce('query', 'readLimit', '--service', root=self.roots[1])['source_context'])
        stopped = self.run_ce('service-stop')
        self.assertTrue(stopped['stop_requested'])
        self.assertNotIn('telemetry', stopped)
        stdout, stderr = child.communicate(timeout=15)
        self.assertEqual(child.returncode, 0, stderr)
        self.assertTrue(json.loads(stdout)['service_stopped'])
        self.assertFalse(self.endpoint.exists())
        self.assertFalse(self.run_ce('status')['watch']['running'])

    def test_publication_wait_allows_another_project_to_rebuild(self):
        other = self.base / 'sibling'
        other.mkdir()
        (other / 'README.md').write_text('# Limits\n\nreadLimit controls the ceiling.\n')
        source = other / 'limits.js'
        source.write_text('export function readLimit() { return 811; }\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()

        def snapshot(state, root):
            return next((q['snapshot_id'] for q in state['qualified_projects'] if q['root'] == str(root)), None)

        def held(state):
            return any(p['root'] == str(self.root) and p.get('active_refresh_stage') == 'publication'
                       for p in state['telemetry']['project_states'])

        initial = self.raw('service-status')['result']
        before = snapshot(initial, other)
        self.assertTrue(before)
        self.assertEqual(initial['max_refresh_workers'], 2)
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 231; }\n')
            self.wait_service_state(held, timeout=10)
            source.write_text('export function readLimit() { return 92847; }\n')

            def advanced(state):
                self.assertTrue(held(state))
                self.assertLessEqual(state['refresh_workers'], 2)
                return state['refresh_pair_refusal'] or (
                    snapshot(state, other) not in (None, before) and
                    any(p['root'] == str(other) and p['ready'] for p in state['resident_projects']))

            changed = self.wait_service_state(advanced, timeout=10)
            if changed['refresh_pair_refusal']:
                # Small machines exercise the sequential fallback instead.
                self.assertIn(changed['refresh_pair_refusal'],
                              ('cpu-capacity', 'memory-budget', 'memory-headroom', 'memory-unknown',
                               'cpu-load', 'storage-latency'))
                self.assertEqual(changed['refresh_workers'], 1)
            else:
                self.assertEqual(changed['peak_refresh_workers'], 2)
                result = self.raw('query', root=other, query='readLimit')
                self.assertTrue(result['ok'], result)
                self.assertIn('return 92847;', result['result']['source_context'])
                self.assertNotIn('return 811;', result['result']['source_context'])
                self.assertTrue(held(self.raw('service-status')['result']))
        self.wait_service_state(lambda s: all(snapshot(s, r) not in (None, snapshot(initial, r))
                                              for r in self.roots), timeout=15)
        for root, expected in [(self.root, 231), (other, 92847)]:
            response = self.run_ce('query', 'readLimit', '--service', root=root)
            self.assertIn(f'return {expected};', response['source_context'])

    def test_blocked_project_does_not_block_other_queries_or_service_control(self):
        other = self.base / 'other-project'
        other.mkdir()
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        (other / 'README.md').write_text('# Other limits\n\nreadLimit owns the ceiling.\n')
        self.init(root=other)
        self.roots.append(other)
        child = self.start()
        workspace = fixtures.LocalProjectTests.workspace(self)
        config = json.loads((workspace / 'config/state.json').read_text())
        response_seconds = 3

        def bounded_rpc(command, **extra):
            deadline = time.monotonic() + response_seconds
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(response_seconds)
                try:
                    client.connect(str(self.endpoint))
                    client.sendall((json.dumps(self.frame(command, **extra)) + '\n').encode())
                    data = b''
                    while not data.endswith(b'\n'):
                        remaining = deadline - time.monotonic()
                        self.assertGreater(remaining, 0, f'{command} exceeded its deadline')
                        client.settimeout(remaining)
                        part = client.recv(8192)
                        self.assertTrue(part, f'{command} disconnected without a response')
                        data += part
                        self.assertLessEqual(len(data), 128 * 1024)
                except socket.timeout:
                    self.fail(f'{command} did not respond within {response_seconds}s while project A remained locked')
            self.assertLess(time.monotonic(), deadline, f'{command} exceeded its deadline')
            return json.loads(data)

        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            try:
                deadline = time.monotonic() + response_seconds
                while True:
                    try:
                        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        self.assertLess(time.monotonic(), deadline, 'could not acquire project A index lock')
                        time.sleep(.02)
                # Keep A locked beyond its poll interval so its refresh is due.
                time.sleep(config['poll_interval_ms'] / 1000 + 1)
                with self.subTest(command='query', root='B'):
                    result = bounded_rpc('query', root=other, query='readLimit')
                    self.assertTrue(result['ok'], result)
                    self.assertEqual(result['result']['root'], str(other))
                    self.assertIn('return 99;', result['result']['source_context'])
                with self.subTest(command='service-status'):
                    result = bounded_rpc('service-status')
                    self.assertTrue(result['ok'], result)
                    self.assertTrue(result['result']['service_running'])
                with self.subTest(command='service-stop'):
                    result = bounded_rpc('service-stop')
                    self.assertTrue(result['ok'], result)
                    self.assertTrue(result['result']['stop_requested'])
                with self.subTest(command='shutdown'):
                    try:
                        output, error = child.communicate(timeout=response_seconds)
                    except subprocess.TimeoutExpired:
                        self.fail('service did not shut down while project A remained locked')
                    self.assertEqual(child.returncode, 0, output + error)
                    self.assertTrue(json.loads(output)['service_stopped'])
                    self.assertFalse(self.endpoint.exists())
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)
                if child.poll() is None:
                    child.terminate()
                    try:
                        child.communicate(timeout=response_seconds)
                    except subprocess.TimeoutExpired:
                        child.kill()
                        child.communicate(timeout=response_seconds)

    def test_stop_during_explicit_root_initial_admission_exits_cleanly(self):
        other = self.base / 'other-project'
        other.mkdir()
        (other / 'README.md').write_text('# Other project\n')
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other)
        self.roots.append(other)
        workspace = fixtures.LocalProjectTests.workspace(self)
        response_seconds = 3

        def bounded_rpc(command):
            deadline = time.monotonic() + response_seconds
            with self.connect() as client:
                client.settimeout(response_seconds)
                try:
                    client.sendall((json.dumps(self.frame(command)) + '\n').encode())
                    data = b''
                    while not data.endswith(b'\n'):
                        remaining = deadline - time.monotonic()
                        self.assertGreater(remaining, 0, f'{command} exceeded its deadline')
                        client.settimeout(remaining)
                        part = client.recv(8192)
                        self.assertTrue(part, f'{command} disconnected without an acknowledgement')
                        data += part
                        self.assertLessEqual(len(data), 128 * 1024)
                except socket.timeout:
                    self.fail(f'{command} timed out during locked initial admission')
            self.assertLess(time.monotonic(), deadline, f'{command} exceeded its deadline')
            return json.loads(data)

        child = None
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            try:
                # A cannot finish initial admission while this pre-start lock is held.
                child = self.start(ready=False)
                status = bounded_rpc('service-status')
                self.assertTrue(status['ok'], status)
                self.assertEqual(status['result']['enrollment_mode'], 'explicit')
                self.assertTrue(status['result']['service_running'])
                with self.subTest(command='service-stop'):
                    stopped = bounded_rpc('service-stop')
                    self.assertTrue(stopped['ok'], stopped)
                    self.assertTrue(stopped['result']['stop_requested'])
                with self.subTest(command='shutdown'):
                    try:
                        output, error = child.communicate(timeout=response_seconds)
                    except subprocess.TimeoutExpired:
                        self.fail('initial-admission shutdown waited for project A index lock')
                    self.assertEqual(child.returncode, 0, output + error)
                    self.assertFalse(error, error)
                    self.assertTrue(json.loads(output)['service_stopped'])
                    self.assertFalse(self.endpoint.exists())
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)
                if child is not None and child.poll() is None:
                    child.terminate()
                    try:
                        child.communicate(timeout=response_seconds)
                    except subprocess.TimeoutExpired:
                        child.kill()
                        child.communicate(timeout=response_seconds)

    def test_protocol_scope_and_write_denials_preserve_sources(self):
        self.start()
        before = self.file_map(self.root)
        cases = [self.frame('init'), self.frame('query', root=self.base),
                 self.frame('query', observer_version='2.0.0-dev.1'), self.frame('query', unexpected=True)]
        expected = ['service-method-denied', 'service-project-denied', 'service-version-mismatch', 'service-request-invalid']
        for request, code in zip(cases, expected):
            with self.connect() as client:
                client.sendall((json.dumps(request) + '\n').encode())
                result = self.receive(client)
                self.assertFalse(result['ok'])
                self.assertEqual(result['error']['code'], code)
        for text in ['{\n', '{"x":1,"x":2}\n', '{}\n{}\n', 'x' * 8193 + '\n']:
            with self.connect() as client:
                client.sendall(text.encode())
                self.assertFalse(self.receive(client)['ok'])
        self.assertEqual(before, self.file_map(self.root))
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])

    def test_status_telemetry_is_bounded_and_does_not_spawn_queries(self):
        self.start()
        status = self.raw('service-status')['result']
        baseline = status['telemetry']['requests_started']
        for _ in range(5):
            status = self.raw('service-status')['result']
            self.assertEqual(status['telemetry']['requests_started'], baseline)
            self.assertEqual(status['query_workers'], 0)
        telemetry = status['telemetry']
        self.assertEqual(telemetry['schema_version'], 'shin.local-service-telemetry.v1')
        self.assertFalse(telemetry['durable'])
        self.assertLessEqual(len(telemetry['samples']), 120)
        self.assertLessEqual(len(telemetry['events']), 32)
        self.assertEqual(telemetry['project_states'][0]['name'], 'project')
        self.assertNotIn('return 7', json.dumps(telemetry))
        self.run_ce('query', 'readLimit', '--service')
        status = self.raw('service-status')['result']['telemetry']
        self.assertEqual(status['requests_started'], baseline + 1)
        metrics = status['request_metrics']
        self.assertEqual(metrics['responses_ready'], 1)
        self.assertEqual(metrics['response_errors'], 0)
        self.assertEqual(metrics['query_sample_count'], 1)
        self.assertGreaterEqual(metrics['query_p50_ms'], 0)
        self.assertGreater(metrics['recent'][0]['response_bytes'], 0)
        measured = metrics['recent'][0]
        self.assertGreaterEqual(measured['service_duration_ms'], measured['duration_ms'])
        self.assertEqual(measured['reader_state'], 'warm')
        self.assertEqual(measured['purpose'], 'unclassified')
        self.assertGreaterEqual(measured['phase_ms']['source'], 0)
        self.assertEqual(metrics['model_attribution'], 'caller-reported-not-verified')
        self.assertNotIn('readLimit', json.dumps(metrics))
        self.assertNotIn(str(self.root), json.dumps(metrics))
        failed = self.raw('read', path='limits.js', snapshot='fnv1a64:0000000000000000')
        self.assertFalse(failed['ok'])
        metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
        self.assertEqual(metrics['response_errors'], 1)
        self.assertEqual(metrics['unobserved'], 0)
        self.assertEqual(metrics['query_sample_count'], 1)
        self.assertEqual(metrics['recent'][-1]['error_code'], 'source-snapshot-mismatch')
        self.assertFalse(self.raw('query', root=self.base)['ok'])
        metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
        self.assertEqual(metrics['rpc_admission_rejections'], 1)

    def test_updating_wait_is_bounded_and_disconnect_releases_capacity(self):
        other = self.base / 'sibling'
        other.mkdir()
        (other / '.gitignore').write_text('ignored.tmp\n')
        (other / 'limits.js').write_text('export function readLimit() { return 52; }\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        sibling_id = hashlib.sha256(str(other).encode()).hexdigest()
        initial = self.raw('service-status')['result']
        sibling = next(r for r in initial['resident_projects'] if r['root'] == str(other))
        self.assertTrue(sibling['preparation']['startup_qualification'], sibling)
        self.assertFalse(sibling['preparation']['live_checks_reused'], sibling)
        self.assertIn('qualification-doctor', sibling['preparation']['reader_preparation']['phase_ms'])
        self.assertNotIn('live_qualification', json.dumps(initial))
        self.assertNotIn('startup_proof', json.dumps(initial))
        # Start with two live primary checkpoints. A stalled publication can
        # run in isolation only when keeping the primary fits the budget.
        watched = {sibling_id, hashlib.sha256(str(self.root).encode()).hexdigest()}
        def both_idle(state):
            hits = {row['project_id'] for row in state['telemetry']['refresh_diagnostics']
                    if row['work'].get('idle_checkpoint_hit')}
            return not state['refresh_workers'] and watched <= hits
        self.wait_service_state(both_idle, timeout=10)
        workspace = fixtures.LocalProjectTests.workspace(self)
        (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
        deadline = time.monotonic() + 5
        while any(r['root'] == str(self.root) for r in self.raw('service-status')['result']['qualified_projects']):
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.01)
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            refresh_deadline = time.monotonic() + 65
            cancelled = self.connect()
            cancelled.sendall((json.dumps(self.frame('query', query='readLimit', request_id='cancelled-wait')) + '\n').encode())
            deadline = time.monotonic() + 3
            while not self.raw('service-status')['result']['waiting_requests']:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            cancelled.close()
            deadline = time.monotonic() + 3
            while self.raw('service-status')['result']['waiting_requests']:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            with self.connect() as client:
                client.settimeout(8)
                start = time.monotonic()
                client.sendall((json.dumps(self.frame('query', query='readLimit', request_id='bounded-wait')) + '\n').encode())
                refused = self.receive(client)
                elapsed = time.monotonic() - start
                self.assertEqual(refused['error']['code'], 'project-updating')
                diagnostic = refused['error']['diagnostic']
                self.assertEqual(diagnostic['reason'], 'waiting-for-qualification')
                self.assertFalse(diagnostic['context_qualified'])
                self.assertFalse(diagnostic['execution_started'])
                self.assertTrue(diagnostic['active_refresh_stage'])
                waits = diagnostic['admission_wait_ms']
                self.assertGreater(sum(waits.values()), 0)
                self.assertTrue(waits.keys() <= {'qualification', 'publication', 'reader', 'project', 'capacity'})
                self.assertGreater(diagnostic['refresh_elapsed_ms'], 0)
                self.assertLessEqual(diagnostic['refresh_elapsed_ms'], 180000)
                self.assertGreaterEqual(elapsed, 4.5)
                self.assertLess(elapsed, 7)
            metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
            self.assertEqual(metrics['rpc_admission_rejections'], 2)
            self.assertEqual([r['error_code'] for r in metrics['recent']], ['client-disconnected', 'project-updating'])
            self.assertEqual(metrics['recent'][-1]['wait_events_ms'], waits)
            self.assertEqual(metrics['admission_waits'], 2)
            # Keep the existing lock fixture until the actual refresh deadline:
            # the final response never arrives, but its last stage must survive.
            while time.monotonic() < refresh_deadline:
                telemetry = self.raw('service-status')['result']['telemetry']
                timed_out = [r for r in telemetry.get('refresh_diagnostics', []) if r['error_code'] == 'refresh-timeout']
                if timed_out:
                    break
                time.sleep(.1)
            self.assertTrue(timed_out, telemetry)
            self.assertTrue(timed_out[-1]['last_stage'])
            self.assertEqual(diagnostic['active_refresh_stage'], timed_out[-1]['last_stage'])
            self.assertGreaterEqual(timed_out[-1]['duration_ms'], 60000)
            history = self.history(lambda h: any(r['error_code'] == 'refresh-timeout' for r in h.get('refresh_diagnostics', [])))
            persisted = next(r for r in history['refresh_diagnostics'] if r['error_code'] == 'refresh-timeout')
            self.assertEqual(persisted['last_stage'], timed_out[-1]['last_stage'])
            peaks = timed_out[-1]['work']['worker_rss_peak_bytes']
            self.assertGreater(peaks[timed_out[-1]['last_stage']], 0)
            self.assertEqual(persisted['work']['worker_rss_peak_bytes'], peaks)
            self.assertIn(persisted['work']['trigger'], ('change', 'publication'))
            self.assertIsInstance(persisted['work']['temporary_worker'], bool)
            self.assertGreaterEqual(persisted['work']['queue_ms'], 0)
            self.assertGreaterEqual(persisted['work']['watch_write_ms'], 0)
            sibling_reply = self.raw('query', query='readLimit', root=other)
            self.assertTrue(sibling_reply['ok'], sibling_reply)
            self.assertIn('return 52', sibling_reply['result']['source_context'])
            # A scheduling event outside the sibling's eligible inputs makes
            # its next turn observable without changing its qualification.
            (other / 'ignored.tmp').write_text('noise\n')
            self.assertEqual(self.raw('status')['error']['code'], 'refresh-timeout')
            probe = self.raw('status', wait_for_ready=False)['error']
            self.assertEqual(probe['code'], 'refresh-timeout')
            self.assertEqual(probe['diagnostic']['reason'], 'waiting-for-qualification')
            self.assertFalse(probe['diagnostic']['context_qualified'])
            self.assertEqual(probe['diagnostic']['waiting_requests'], 0)
            pinned = self.raw('read', path='limits.js', snapshot='fnv1a64:0000000000000000')
            self.assertEqual(pinned['error']['code'], 'refresh-timeout')
            self.assertNotIn('diagnostic', pinned['error'])
            pending = self.connect()
            pending.settimeout(21)
            request = self.frame('query', query='readLimit', request_id='after-timeout', readiness_wait_ms=20000)
            pending.sendall((json.dumps(request) + '\n').encode())
            waiting = self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            stalled = next(p for p in waiting['telemetry']['project_states'] if p['root'] == str(self.root))
            self.assertTrue(stalled['active_issue'] and stalled['recovering'])
            self.assertFalse(stalled['query_ready'])
            self.assertEqual(stalled['error_code'], 'refresh-timeout')
            self.assertEqual(stalled['last_timeout_stage'], persisted['last_stage'])
            self.assertEqual(waiting['query_workers'], 0)
            # A single recovering root cannot take all four waiting slots.
            # No second offer while the first caller owns its retry turn.
            for index in range(3):
                extra = self.raw('query', query='readLimit', request_id=f'extra-{index}')
                self.assertEqual(extra['error']['code'], 'refresh-timeout')
                self.assertNotIn('result', extra)
            occupied = self.raw('status', wait_for_ready=False)['error']
            self.assertEqual(occupied['code'], 'refresh-timeout')
            self.assertNotIn('diagnostic', occupied)
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 1)
            self.assertIn('return 52', self.raw('query', root=other, query='readLimit')['result']['source_context'])
            fcntl.flock(lock, fcntl.LOCK_UN)
        resumed_query = self.receive(pending)
        self.assertTrue(resumed_query['ok'], resumed_query)
        self.assertIn('return 73', resumed_query['result']['source_context'])
        self.assertNotIn('return 7;', resumed_query['result']['source_context'])
        # A confirmed timeout stays visible until a successful requalification.
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            status = self.raw('service-status')['result']
            if len(status['qualified_projects']) == 2 and not any(p['active_issue'] for p in status['telemetry']['project_states']):
                break
            time.sleep(.05)
        self.assertEqual(len(status['qualified_projects']), 2)
        self.assertEqual(next(p['snapshot_id'] for p in status['qualified_projects'] if p['root'] == str(other)),
                         sibling_reply['result']['snapshot_id'])
        def after_timeout(row):
            return (row['project_id'] == sibling_id and row['at_ms'] >= persisted['at_ms']
                    and row['phase'] == 'current' and not row['work']['temporary_worker'])
        recovered = self.history(lambda h: any(map(after_timeout, h.get('refresh_diagnostics', []))))
        # History is newest first. Later turns may have already warmed the
        # replacement worker. Check its first completed turn after the stall.
        resumed = next(filter(after_timeout, reversed(recovered['refresh_diagnostics'])))
        if persisted['work']['temporary_worker']:
            self.assertTrue(resumed['work']['idle_checkpoint_hit'], resumed)
            self.assertNotIn('observation', resumed['phases'])
        else:
            self.assertFalse(resumed['work']['idle_checkpoint_hit'], resumed)
            self.assertTrue(resumed['work']['live_checks_reused'])
            self.assertIn('final-verification', resumed['phases'])
        self.assertNotIn('qualification-doctor', resumed['phases'])
        reread = self.raw('query', query='readLimit', root=other)
        self.assertTrue(reread['ok'], reread)
        self.assertEqual(reread['result']['snapshot_id'], sibling_reply['result']['snapshot_id'])
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])

    def test_unchanged_policy_event_retains_one_query_and_snapshot(self):
        # The worker may notice this event after the refresh process has
        # already verified the same bytes. The caller makes only one request.
        rules = self.root / '.shinignore'
        rules.touch()
        self.start()
        initial = self.raw('query', query='readLimit')
        self.assertTrue(initial['ok'], initial)
        snapshot = initial['result']['snapshot_id']
        state = self.raw('service-status')['result']
        first = state['telemetry']['project_states'][0]['ticks']
        rules.touch()
        def checked(status):
            project = status['telemetry']['project_states'][0]
            return project['ticks'] > first and project.get('query_ready')
        self.wait_service_state(checked)
        request = 'reader-event-recheck'
        answer = self.raw('query', request_id=request, query='readLimit')
        self.assertTrue(answer['ok'], answer)
        self.assertEqual(answer['result']['snapshot_id'], snapshot)
        self.assertIn('return 7;', answer['result']['source_context'])
        recent = self.raw('service-status')['result']['telemetry']['request_metrics']['recent']
        request_hash = hashlib.sha256(request.encode()).hexdigest()
        matched = [row for row in recent if row['request_id'] == request_hash]
        self.assertEqual(len(matched), 1, recent)
        self.assertEqual(matched[0]['error_code'], '')
        self.assertEqual(matched[0]['stage'], 'execution')

    def test_query_immediately_after_same_size_save(self):
        self.start()
        previous = self.raw('query', query='readLimit')['result']
        source = self.root / 'limits.js'
        stat = source.stat()
        source.write_bytes(source.read_bytes().replace(b'return 7;', b'return 8;'))
        os.utime(source, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        self.assertEqual(source.stat().st_size, stat.st_size)
        self.assertEqual(source.stat().st_mtime_ns, stat.st_mtime_ns)
        # Deliberately do not wait for a watch tick. The descriptor read can
        # detect a new file version before its native event reaches the reader.
        request = 'query-immediate-save'
        answer = self.raw('query', request_id=request, query='readLimit')
        self.assertTrue(answer['ok'], answer)
        self.assertIn('return 8;', answer['result']['source_context'])
        self.assertNotIn('return 7;', answer['result']['source_context'])
        self.assertNotEqual(answer['result']['snapshot_id'], previous['snapshot_id'])
        old = self.raw('read', path='limits.js', snapshot=previous['snapshot_id'])
        self.assertEqual(old['error']['code'], 'source-snapshot-mismatch')
        state = self.raw('service-status')['result']
        self.assertEqual(state['waiting_requests'], 0)
        self.assertEqual(len(state['resident_projects']), 1)
        prepared = state['resident_projects'][0]['preparation']
        self.assertEqual(prepared['snapshot_id'], answer['result']['snapshot_id'])
        self.assertEqual(prepared['snapshot_id'], state['qualified_projects'][0]['snapshot_id'])
        stages = prepared['reader_preparation']['phase_ms']
        self.assertIn('final-verification', stages)
        if prepared.get('publication_preloaded'):
            self.assertTrue(prepared['live_checks_reused'])
            self.assertIn('preload-sources', stages)
            self.assertIn('publication-wait', stages)
        recent = state['telemetry']['request_metrics']['recent']
        matches = [row for row in recent if row['request_id'] == hashlib.sha256(request.encode()).hexdigest()]
        self.assertEqual(len(matches), 1)
        self.assertEqual(matches[0]['error_code'], '')

    def test_replacement_reader_uses_only_the_committed_call_graph(self):
        calls = self.root / 'panel.js'
        def route(name):
            return ("import {readLimit} from './limits.js'\n"
                    f"export function {name}() {{ return readLimit(); }}\n")

        def caller(name):
            answer = self.raw('query', query='Who calls readLimit in limits.js?')
            self.assertTrue(answer['ok'], answer.get('error'))
            result = answer['result']
            usage, = result['context_result']['call_usage']
            self.assertEqual((usage['symbol'], usage['sites_found'], usage['sites_shown']), ('readLimit', 1, 1))
            self.assertIn(name, result['source_context'])
            return result

        calls.write_text(route('routeNorth'))
        self.init()
        self.start()
        previous = caller('routeNorth')['snapshot_id']
        before = calls.stat()
        calls.write_text(route('routeSouth'))
        os.utime(calls, ns=(before.st_atime_ns, before.st_mtime_ns))
        self.assertEqual(calls.stat().st_size, before.st_size)
        stale = self.raw('read', path='panel.js', snapshot=previous)
        self.assertEqual(stale['error']['code'], 'source-snapshot-mismatch')
        fresh = caller('routeSouth')
        self.assertNotIn('routeNorth', fresh['source_context'])
        self.assertNotEqual(fresh['snapshot_id'], previous)
        status = self.raw('service-status')['result']
        self.assertEqual(fresh['snapshot_id'], status['qualified_projects'][0]['snapshot_id'])
        reader = status['resident_projects'][0]['preparation']
        self.assertEqual(fresh['snapshot_id'], reader['snapshot_id'])
        if reader.get('publication_preloaded'):
            self.assertIn('preload-graph', reader['reader_preparation']['phase_ms'])

    def test_unchanged_sources_during_automatic_refresh(self):
        stable = self.root / 'stable.js'
        stable.write_text('export function vintageOak() { return 98761; }\n')
        self.init()
        self.start()
        initial = self.raw('query', query='vintageOak')['result']
        snapshot = initial['snapshot_id']
        original = self.raw('service-status')['result']['resident_projects'][0]
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            status = self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            self.assertFalse(status['qualified_projects'])
            self.assertFalse(status['resident_projects'][0]['ready'])
            project = next(p for p in status['telemetry']['project_states'] if p.get('verified_source_selection'))
            self.assertEqual(project['query_phase'], 'verified-sources')
            self.assertFalse(project['query_ready'])
            result = self.raw('query', query='vintageOak')
            self.assertTrue(result['ok'], result)
            selected = result['result']
            self.assertEqual(selected['snapshot_id'], snapshot)
            self.assertEqual(selected['state'], 'refreshing')
            self.assertFalse(selected['local_ready'])
            self.assertTrue(selected['retrieval_ready'])
            self.assertEqual(selected['source_coverage']['reason'], 'project-updating')
            self.assertEqual(selected['context_result']['evidence'], 'partial')
            self.assertEqual(selected['document_context']['evidence'], [])
            self.assertNotIn('background_readiness', selected)
            self.assertIn('return 98761;', selected['source_context'])
            self.assertNotIn('return 7;', json.dumps(selected))
            self.assertNotIn('notification_wait_ms', selected)
            read = self.raw('read', path='stable.js', snapshot=snapshot, range={'start_line': 1, 'end_line': 1},
                            diagnostic=True)
            self.assertTrue(read['ok'], read)
            self.check_notification_timings(read['result'])
            self.assertIn('return 98761;', read['result']['source_context'])
            self.assertEqual(read['result']['freshness_contract']['mode'], 'refresh-selected-sources')
            # Reopening SQLite pages does not require a new process or grant
            # a full read from the stale head. A second selection still works.
            reply = self.raw('query', query='vintageOak')
            self.assertTrue(reply['ok'], reply)
            again = reply['result']
            self.assertEqual(again['snapshot_id'], snapshot)
            self.assertEqual(again['source_context'], selected['source_context'])
            self.assertEqual(again['state'], 'refreshing')
            self.assertTrue(again['freshness_contract']['selected_sources_verified'])
            retained = self.raw('service-status')['result']['resident_projects'][0]
            self.assertEqual(retained['pid'], original['pid'])
            self.assertEqual(retained['preparation'], original['preparation'])
            self.assertFalse(retained['ready'])
            self.assertEqual(self.raw('query', query='vintageOak', refresh_selection=True)['error']['code'],
                             'service-request-invalid')
            self.assertEqual(self.raw('query', query='vintageOak', selection_inventory='a'*64)['error']['code'],
                             'service-request-invalid')
            self.assertNotIn('selection_inventory', json.dumps(status))
            self.assertNotIn('selection_inventory', json.dumps(selected))
            self.assertEqual(self.raw('query', query='vintageOak', preload=True)['error']['code'],
                             'service-request-invalid')
            with self.connect() as client:
                client.sendall((json.dumps(self.frame('query', query='readLimit', request_id='changed-source'))+'\n').encode())
                self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
                fcntl.flock(lock, fcntl.LOCK_UN)
                updated = self.receive(client)
        self.assertTrue(updated['ok'], updated)
        self.assertNotEqual(updated['result']['snapshot_id'], snapshot)
        self.assertIn('return 73;', updated['result']['source_context'])
        self.assertNotIn('return 7;', json.dumps(updated))
        self.assertEqual(self.raw('read', path='stable.js', snapshot=snapshot)['error']['code'],
                         'source-snapshot-mismatch')

    def test_refresh_keeps_a_verified_hit_when_another_match_changed(self):
        stable = self.root / 'primary.js'
        other = self.root / 'secondary.js'
        stable.write_text('export function copperBeacon() { return "copperBeacon"; }\n')
        other.write_text('export const preview = "copperBeacon in an old preview";\n')
        self.init()
        self.start()
        initial = self.raw('query', query='copperBeacon')['result']
        snapshot = initial['snapshot_id']
        self.assertIn('old preview', initial['source_context'])
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            other.write_text('export const preview = "copperBeacon in a new preview";\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            with self.connect() as client:
                client.sendall((json.dumps(self.frame('query', query='copperBeacon'))+'\n').encode())
                self.assertTrue(select.select([client], [], [], 2)[0], 'an unrelated edit blocked the leading hit')
                response = self.receive(client)
            self.assertTrue(response['ok'], response)
            result = response['result']
            self.assertEqual(result['snapshot_id'], snapshot)
            self.assertTrue(result['retrieval_ready'])
            self.assertFalse(result['local_ready'] or result['answer_complete'])
            self.assertEqual(result['context_result']['evidence'], 'partial')
            self.assertEqual(result['source_coverage']['changed_candidates_omitted'], 1)
            self.assertIn('function copperBeacon', result['source_context'])
            self.assertNotIn('secondary.js', json.dumps(result))
            self.assertNotIn('preview', result['source_context'])
            self.assertEqual(result['document_context']['evidence'], [])
            with self.connect() as client:
                frame = self.frame('query', query='copperBeacon in secondary.js')
                client.sendall((json.dumps(frame)+'\n').encode())
                self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
                self.assertFalse(select.select([client], [], [], .1)[0])
                fcntl.flock(lock, fcntl.LOCK_UN)
                updated = self.receive(client)
        self.assertTrue(updated['ok'], updated)
        self.assertNotEqual(updated['result']['snapshot_id'], snapshot)
        self.assertIn('new preview', updated['result']['source_context'])

    def test_refresh_batch_checks_existing_sources_before_edited_files(self):
        (self.root / 'stable.js').write_text('export function vintageOak() { return 98761; }\n')
        self.init()
        self.start()
        head = self.raw('query', query='readLimit')['result']['snapshot_id']
        kb = self.workspace() / 'index/docs/kb'
        with (kb / '.shin-context-writer.lock').open('a+b') as writer, \
                self.connect() as edited, self.connect() as stable, self.connect() as another:
            fcntl.flock(writer, fcntl.LOCK_EX)
            # Form a fixed queue before the publisher can admit a selection.
            # Two edits must keep their order after the ordinary selection.
            with (kb / '.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
                self.wait_service_state(lambda s: not s['qualified_projects'])
                batch = [(edited, 'edit-a', 'Where is readLimit defined?'),
                         (stable, 'stable', 'Where is vintageOak defined in stable.js?'),
                         (another, 'edit-b', 'Where is readLimit defined in limits.js?')]
                for n, (client, rid, question) in enumerate(batch, 1):
                    command = self.frame('query', query=question, request_id=rid, readiness_wait_ms=20000)
                    client.sendall((json.dumps(command) + '\n').encode())
                    self.wait_service_state(lambda s: s['waiting_requests'] == n)
            result = self.receive(stable)['result']
            self.assertEqual(result['snapshot_id'], head)
            self.assertIn('return 98761;', result['source_context'])
            for client in (edited, another):
                answer = self.receive(client)['result']
                self.assertTrue(answer['snapshot_id'].startswith('edit-v1:'))
                self.assertIn('return 73;', answer['source_context'])
                self.assertNotIn('return 7;', answer['source_context'])
            state = self.raw('service-status')['result']
            self.assertEqual(state['waiting_requests'], 0)
            self.assertEqual(state['query_workers'], 0)
            ids = [hashlib.sha256(rid.encode()).hexdigest() for rid in ('stable', 'edit-a', 'edit-b')]
            recent = state['telemetry']['request_metrics']['recent']
            self.assertEqual([r['request_id'] for r in recent if r['request_id'] in ids], ids)
            basic = self.raw('query', query='vintageOak')['result']
            self.assertEqual(basic['snapshot_id'], head)
            self.assertIn('return 98761;', basic['source_context'])
            self.assertEqual(self.raw('query', query='vintageOak', defer_edit=True)['error']['code'],
                             'service-request-invalid')
            self.assertEqual(self.raw('query', query='vintageOak', check_edit_waiters=True)['error']['code'],
                             'service-request-invalid')

    def test_edited_definition_is_partial_and_cannot_survive_a_policy_change(self):
        self.start()
        question = 'Where is readLimit defined?'
        head = self.raw('query', query=question)['result']['snapshot_id']
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 584; }\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=15)
            answer = self.raw('query', query=question)
            self.assertTrue(answer['ok'], answer.get('error'))
            result = answer['result']
            self.assertEqual(result['query_scope'], 'verified-edited-source')
            self.assertIn('return 584;', result['source_context'])
            self.assertNotEqual(result['snapshot_id'], head)
            self.assertNotIn('selection_edits', json.dumps(self.raw('service-status')))
            self.assertFalse(result['local_ready'])
            self.assertEqual(result['work_performed']['full_generations'], 0)
            read = dict(path='limits.js', snapshot=result['snapshot_id'])
            before = self.raw('read', **read)
            self.assertTrue(before['ok'], before)
            self.assertIn('return 584;', before['result']['source_context'])
            (self.root / '.shinignore').write_text('limits.js\n')
            denied = self.raw('read', **read)
            self.assertFalse(denied['ok'], denied)
            self.assertEqual(denied['error']['code'], 'source-snapshot-mismatch', denied)
            self.assertNotIn('source_context', json.dumps(denied))
            self.assertNotIn('584;', json.dumps(denied))

    def test_scoped_definition_does_not_spend_its_budget_on_a_sibling(self):
        other = self.root / 'neighbor.js'
        other.write_text('export const old = 1;\n')
        self.init()
        self.start()
        question = 'Where is readLimit defined in limits.js?'
        self.assertTrue(self.raw('query', query=question)['ok'])
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                other.write_text('// another edit\n' * 17000)
                (self.root / 'limits.js').write_text('export function readLimit() { return 481; }\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=15)
            answer = self.raw('query', query=question)
            self.assertTrue(answer['ok'], answer.get('error'))
            result = answer['result']
            self.assertEqual(result['query_scope'], 'verified-edited-source')
            self.assertIn('return 481;', result['source_context'])
            self.assertNotIn('another edit', result['source_context'])
            read = self.raw('read', path='limits.js', snapshot=result['snapshot_id'])
            self.assertTrue(read['ok'], read.get('error'))
            self.assertIn('return 481;', read['result']['source_context'])

    def test_scoped_definition_survives_large_edits_and_membership_changes(self):
        for i in range(36):
            (self.root / f'peer{i}.ts').write_text(f'export const limit{i} = 1;\n')
        self.init()
        self.start()
        question = 'Where is readLimit defined in limits.js?'
        head = self.raw('query', query=question)['result']['snapshot_id']
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                for i in range(35):
                    (self.root / f'peer{i}.ts').write_text(f'export const limit{i} = 2;\n')
                (self.root / 'peer35.ts').unlink()
                (self.root / 'added.js').write_text('export function readLimit() { return 803; }\n')
                (self.root / 'limits.js').write_text('export function readLimit() { return 716; }\n')
            answer = self.raw('query', query=question, readiness_wait_ms=20000)
            self.assertTrue(answer['ok'], answer.get('error'))
            result = answer['result']
            self.assertEqual(result['query_scope'], 'verified-edited-source')
            self.assertFalse(result['local_ready'])
            self.assertFalse(result['answer_complete'])
            self.assertIn('return 716;', result['source_context'])
            self.assertNotIn('return 803;', result['source_context'])
            self.assertNotIn('return 7;', result['source_context'])
            token = result['snapshot_id']
            self.assertTrue(token.startswith('edit-v1:'))
            self.assertNotEqual(head, token)
            self.assertNotIn('selection_edits', json.dumps(self.raw('service-status')))
            again = self.raw('read', path='limits.js', snapshot=token)
            self.assertTrue(again['ok'], again.get('error'))
            self.assertIn('return 716;', again['result']['source_context'])
            denied = self.raw('read', path='added.js', snapshot=token)
            self.assertFalse(denied['ok'])
            self.assertNotIn('source_context', json.dumps(denied))
            (self.root / '.shinignore').write_text('/limits.js\n')
            denied = self.raw('read', path='limits.js', snapshot=token)
            self.assertFalse(denied['ok'])
            self.assertNotIn('716;', json.dumps(denied))

    def test_verified_reads_progress_while_earlier_requests_need_the_new_generation(self):
        (self.root / 'stable.js').write_text('export function vintageOak() { return 98761; }\n')
        self.init()
        self.start()
        head = self.raw('query', query='vintageOak')['result']['snapshot_id']
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock, \
                self.connect() as changed, self.connect() as status:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            changed.sendall((json.dumps(self.frame('query', query='readLimit',
                request_id='changed-first', readiness_wait_ms=20000)) + '\n').encode())
            self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
            status.sendall((json.dumps(self.frame('status', request_id='await-qualified')) + '\n').encode())
            self.wait_service_state(lambda s: s['waiting_requests'] == 2 and s['query_workers'] == 0)

            # Ineligible reads retain their reservations. A fifth request
            # cannot use the optional selection to evade the waiting bound.
            with self.connect() as pinned, self.connect() as extra:
                for i, client in enumerate((pinned, extra)):
                    client.sendall((json.dumps(self.frame('read', request_id=f'other-head-{i}',
                        path='stable.js', snapshot='fnv1a64:0000000000000000')) + '\n').encode())
                self.wait_service_state(lambda s: s['waiting_requests'] == 4 and s['query_workers'] == 0)
                busy = self.raw('query', query='vintageOak', request_id='over-capacity')
                self.assertEqual(busy['error']['code'], 'service-busy')
                self.assertEqual(busy['error']['diagnostic']['reason'], 'waiting-capacity')
                self.assertFalse(select.select([pinned, extra], [], [], 0)[0])
                extra.close()
                self.wait_service_state(lambda s: s['waiting_requests'] == 3)
                allowed = self.raw('read', request_id='same-head', path='stable.js', snapshot=head)
                self.assertTrue(allowed['ok'], allowed.get('error'))
                self.assertIn('return 98761;', allowed['result']['source_context'])
                self.assertFalse(select.select([pinned], [], [], 0)[0])
            self.wait_service_state(lambda s: s['waiting_requests'] == 2)

            for command, fields in [('query', {'query': 'vintageOak'}),
                                    ('read', {'path': 'stable.js', 'snapshot': head})]:
                reply = self.raw(command, request_id='stable-' + command, **fields)
                self.assertTrue(reply['ok'], reply.get('error'))
                result = reply['result']
                self.assertEqual(result['snapshot_id'], head)
                self.assertEqual(result['state'], 'refreshing')
                self.assertTrue(result['retrieval_ready'])
                self.assertFalse(result['local_ready'])
                self.assertIn('return 98761;', result['source_context'])
                self.assertNotIn('return 7;', json.dumps(result))
            self.assertFalse(select.select([changed, status], [], [], 0)[0])
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 2)
            fcntl.flock(lock, fcntl.LOCK_UN)
            fresh, qualified = self.receive(changed), self.receive(status)
        self.assertTrue(fresh['ok'], fresh.get('error'))
        self.assertTrue(qualified['ok'], qualified.get('error'))
        self.assertNotEqual(fresh['result']['snapshot_id'], head)
        self.assertEqual(fresh['result']['snapshot_id'], qualified['result']['snapshot_id'])
        self.assertIn('return 73;', fresh['result']['source_context'])
        self.assertNotIn('return 7;', json.dumps(fresh))
        self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

    def test_status_poll_alone_does_not_preload_a_replacement(self):
        self.start()
        previous = self.raw('query', query='readLimit')['result']['snapshot_id']
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            probe = self.raw('status', wait_for_ready=False)
            self.assertEqual(probe['error']['code'], 'project-updating')
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

        state = self.wait_service_state(lambda s: any(r['ready'] and
            r['preparation']['snapshot_id'] != previous for r in s['resident_projects']), timeout=15)
        ready = state['resident_projects'][0]['preparation']
        self.assertFalse(ready.get('publication_preloaded'))
        self.assertNotIn('preload-snapshot', ready['reader_preparation']['phase_ms'])
        self.assertEqual(ready['snapshot_id'], state['qualified_projects'][0]['snapshot_id'])
        self.assertIn('return 73;', self.raw('query', query='readLimit')['result']['source_context'])

    def test_superseded_refresh_parks_reader_until_a_new_stale_observation(self):
        (self.root / 'fixed.js').write_text('export const stableCode = 1837;\n')
        self.init()
        self.start()
        snapshot = self.raw('query', query='stableCode')['result']['snapshot_id']
        initial = self.raw('service-status')['result']['resident_projects'][0]['pid']

        def project(status):
            return status['telemetry']['project_states'][0]

        def publishing(status):
            return project(status).get('active_refresh_stage') == 'publication'

        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            path = self.root / 'limits.js'
            path.write_text('export function readLimit() { return 228; }\n')
            first = project(self.wait_service_state(publishing, timeout=10))
            # Force a second source change after validation, before the
            # writer can replace the head. The candidate must be rejected.
            path.write_text('export function readLimit() { return 337; }\n')
            fcntl.flock(lock, fcntl.LOCK_UN)
            retry = self.wait_service_state(lambda s:
                project(s)['superseded_refreshes'] > first['superseded_refreshes'], timeout=10)
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.assertFalse(retry['qualified_projects'])
            self.assertFalse(project(retry)['query_ready'])
            # A status poll can also see the following completed observation.
            if project(retry)['ticks'] == first['ticks'] + 1:
                self.assertFalse(project(retry).get('verified_source_selection'))
            second = self.wait_service_state(publishing, timeout=10)
            self.assertTrue(project(second).get('verified_source_selection'))
            self.assertEqual(second['resident_projects'][0]['pid'], initial)
            self.assertFalse(second['resident_projects'][0]['ready'])
            reply = self.raw('read', path='fixed.js', snapshot=snapshot)
            self.assertEqual(reply['result']['state'], 'refreshing')
            self.assertIn('1837', reply['result']['source_context'])
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

        # No other request is queued. Even with room for a preload, only
        # the final published head can become the ready reader.
        state = self.wait_service_state(lambda s: any(r['ready'] and
            r['preparation']['snapshot_id'] != snapshot for r in s['resident_projects']), timeout=15)
        ready = state['resident_projects'][0]['preparation']
        self.assertEqual(ready['snapshot_id'], state['qualified_projects'][0]['snapshot_id'])
        if ready.get('publication_preloaded'):
            self.assertTrue(ready['live_checks_reused'])
            self.assertIn('final-verification', ready['reader_preparation']['phase_ms'])
        current = self.raw('query', query='readLimit')['result']['source_context']
        self.assertIn('return 337;', current)
        self.assertNotIn('return 228;', current)
        self.assertEqual(self.raw('read', path='fixed.js', snapshot=snapshot)['error']['code'],
                         'source-snapshot-mismatch')

    def test_superseded_refresh_drains_a_dispatched_query_before_reselecting(self):
        self.superseded_with_dispatched_query(stalled=False)

    def test_superseded_refresh_drains_paired_requests_without_rebinding_the_read(self):
        self.superseded_with_dispatched_query(stalled=False, paired=True)

    def test_superseded_refresh_cannot_pin_a_stalled_reader(self):
        self.superseded_with_dispatched_query(stalled=True)

    def superseded_with_dispatched_query(self, *, stalled, paired=False):
        if paired:
            (self.root / 'stable.js').write_text('export function stableLimit() { return 113; }\n')
            self.init()
        service = self.start()
        initial = self.raw('query', query='readLimit')['result']['snapshot_id']
        target = self.root / 'limits.js'

        def project(status):
            return status['telemetry']['project_states'][0]

        def publishing(status):
            return project(status).get('active_refresh_stage') == 'publication'

        # Finish the initial reconciliation before forcing the race at
        # publication. Otherwise the first save can supersede startup.
        self.wait_service_state(lambda s: project(s)['ticks'] and project(s)['phase'] == 'current')
        pid = self.hold_reader()
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            request_id = 'superseded-during-query'
            request = self.frame('query', request_id=request_id, query='Where is readLimit defined?',
                                 readiness_wait_ms=20000)
            if paired:
                client, peer = self.simultaneous(service, request, self.frame('read', request_id='stable-peer',
                    path='stable.js', snapshot=initial))
            else:
                client = self.connect()
                client.sendall((json.dumps(request) + '\n').encode())
            count = 2 if paired else 1
            self.wait_service_state(lambda s: s['query_workers'] == count)
            target.write_text('export function readLimit() { return 228; }\n')
            first = project(self.wait_service_state(publishing, timeout=10))
            target.write_text('export function readLimit() { return 337; }\n')
            fcntl.flock(lock, fcntl.LOCK_UN)
            retry = self.wait_service_state(lambda s:
                project(s)['superseded_refreshes'] > first['superseded_refreshes'], timeout=10)
            self.assertFalse(retry['qualified_projects'])
            self.assertEqual([r['pid'] for r in retry['resident_projects']], [pid])
            self.assertFalse(retry['resident_projects'][0]['ready'])
            self.assertEqual(retry['query_workers'], count)
            self.assertEqual(retry['waiting_requests'], count)
            self.assertFalse(select.select([client], [], [], 0)[0])
            fcntl.flock(lock, fcntl.LOCK_EX)
            if stalled:
                # The worker owns the slot only while its reply can drain.
                empty = self.wait_service_state(lambda s: not s['resident_projects'], timeout=3)
                self.assertEqual(empty['query_workers'], 0)
                self.assertEqual(empty['waiting_requests'], 1)
                self.assertFalse(select.select([client], [], [], 0)[0])
                fcntl.flock(lock, fcntl.LOCK_UN)
            else:
                os.kill(pid, signal.SIGCONT)
            reply = self.receive(client)
            self.assertTrue(reply['ok'], reply.get('error'))
            self.assertEqual(reply['request_id'], request_id)
            answer = reply['result']
            self.assertEqual(answer['local_ready'], stalled)
            self.assertEqual(answer['snapshot_id'].startswith('edit-v1:'), not stalled)
            self.assertIn('return 337;', answer['source_context'])
            self.assertNotIn('return 228;', answer['source_context'])
            self.assertNotIn('return 7;', answer['source_context'])
            if paired:
                other = self.receive(peer)
                self.assertEqual(other['request_id'], 'stable-peer')
                self.assertEqual(other['result']['snapshot_id'], initial)
                self.assertIn('return 113;', other['result']['source_context'])
            status = self.raw('service-status')['result']
            self.assertEqual(status['query_workers'], 0)
            self.assertEqual(status['waiting_requests'], 0)
            if not stalled:
                self.assertEqual(status['resident_projects'][0]['pid'], pid)
                self.assertTrue(project(status)['verified_source_selection'])
            metrics = status['telemetry']['request_metrics']['recent']
            token = hashlib.sha256(request_id.encode()).hexdigest()
            self.assertEqual(sum(r['request_id'] == token for r in metrics), 1)
        self.wait_service_state(lambda s: any(p['snapshot_id'] != initial for p in s['qualified_projects']), timeout=15)
        self.assertIn('return 337;', self.raw('query', query='readLimit')['result']['source_context'])

    def test_refresh_selection_rechecks_policy_and_bytes_before_every_read(self):
        path = self.root / 'fixed.js'
        # Equal-length markers cannot occur by chance inside a hex binding.
        published = 'frostPublic1837'
        edited = 'frostEdited9482'
        self.assertEqual(len(published), len(edited))
        path.write_text(f'export const frostSignal = "{published}";\n')
        self.init()
        self.start()
        snapshot = self.raw('query', query='frostSignal')['result']['snapshot_id']
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export const anotherValue = 228;\n')
            # Wait until the validated candidate is blocked on our writer
            # lock. Earlier policy edits could legitimately supersede it.
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                and p.get('active_refresh_stage') == 'publication'
                for p in s['telemetry']['project_states']), timeout=10)
            self.assertIn(published, self.raw('read', path='fixed.js', snapshot=snapshot)['result']['source_context'])

            def pending_read():
                with self.connect() as client:
                    frame = self.frame('read', path='fixed.js', snapshot=snapshot)
                    client.sendall((json.dumps(frame)+'\n').encode())
                    self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
                    self.assertFalse(select.select([client], [], [], .1)[0])
                self.wait_service_state(lambda s: s['waiting_requests'] == 0)

            # Never pin the only reader behind an in-progress head swap.
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as head:
                fcntl.flock(head, fcntl.LOCK_EX)
                pending_read()
            # Cancelling a deferred read must leave this exact reader usable.
            resumed = self.raw('read', path='fixed.js', snapshot=snapshot)
            self.assertTrue(resumed['ok'], resumed)
            self.assertIn(published, resumed['result']['source_context'])
            self.assertEqual(resumed['result']['state'], 'refreshing')
            metadata = path.stat()
            path.write_text(f'export const frostSignal = "{edited}";\n')
            os.utime(path, ns=(metadata.st_atime_ns, metadata.st_mtime_ns))
            pending_read()
            path.write_text(f'export const frostSignal = "{published}";\n')
            for name in ('.gitignore', '.shinignore'):
                policy = self.root / name
                policy.write_text('fixed.js\n')
                pending_read()
                policy.unlink()
        # Removing an exclusion is itself a source event. The changed
        # policy may supersede the candidate. Require a verified replacement.
        ready = self.wait_service_state(lambda s: any(p['snapshot_id'] != snapshot
            for p in s['qualified_projects']), timeout=15)
        current = ready['qualified_projects'][0]['snapshot_id']
        result = self.raw('read', path='fixed.js', snapshot=current)
        self.assertTrue(result['ok'], result)
        self.assertIn(published, result['result']['source_context'])
        self.assertNotIn(edited, json.dumps(result))
        self.assertEqual(self.raw('read', path='fixed.js', snapshot=snapshot)['error']['code'],
                         'source-snapshot-mismatch')

    def test_updating_wait_recovers_and_preserves_original_snapshot(self):
        self.start()
        snapshot = self.raw('query', query='readLimit')['result']['snapshot_id']
        for value, method in [(71, 'query'), (72, 'read')]:
            (self.root / 'limits.js').write_text(f'export function readLimit() {{ return {value}; }}\n')
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                status = self.raw('service-status')['result']
                if not status['qualified_projects']:
                    break
                time.sleep(.01)
            else:
                self.fail('fixture did not enter background requalification')
            result = self.raw(method, query='readLimit' if method == 'query' else '',
                              path='limits.js' if method == 'read' else '', snapshot=snapshot if method == 'read' else '')
            if method == 'query':
                self.assertTrue(result['ok'], result)
                self.assertIn('return 71', result['result']['source_context'])
            else:
                self.assertEqual(result['error']['code'], 'source-snapshot-mismatch')
            status = self.raw('service-status')['result']
            self.assertNotIn('live_qualification', json.dumps(status))
            ready = status['resident_projects'][0]['preparation']
            self.assertEqual(ready['snapshot_id'], status['qualified_projects'][0]['snapshot_id'])
            self.assertNotEqual(ready['snapshot_id'], snapshot)
            self.assertTrue(ready['live_checks_reused'], ready)
            self.assertNotIn('qualification-doctor', ready['reader_preparation']['phase_ms'])
            if ready.get('publication_preloaded'):
                stages = ready['reader_preparation']['phase_ms']
                for name in ('preload-snapshot', 'preload-sources', 'preload-generation', 'preload-graph',
                             'publication-wait', 'final-verification'):
                    self.assertIn(name, stages)
                if ready.get('source_cache_preloaded'):
                    self.assertIn('preload-cache', stages)
                self.assertNotIn('source_image_seal', ready)
            metric = status['telemetry']['request_metrics']['recent'][-1]
            self.assertGreater(metric['wait_ms'], 0)
            self.assertGreater(metric['admission_retries'], 0)
            self.assertEqual(metric['stage'], 'execution')
        # A swap invalidates the idle checkpoint. The first reconciliation
        # must read the new generation even when it can share the verdict.
        def reconciled(state):
            rows = state['telemetry']['refresh_diagnostics']
            published = max(i for i, row in enumerate(rows) if 'candidate-build' in row['phases'])
            return next((row for row in rows[published + 1:] if row['phase'] == 'current'
                         and 'qualification-generation' in row['phases']), None)
        follow_up = reconciled(self.wait_service_state(reconciled))
        self.assertTrue(follow_up['work']['live_checks_reused'], follow_up)
        self.assertFalse(follow_up['work']['idle_checkpoint_hit'])
        self.assertIn('final-verification', follow_up['phases'])
        self.assertNotIn('qualification-doctor', follow_up['phases'])
        self.assertEqual(self.raw('service-status')['result']['telemetry']['request_metrics']['rpc_admission_rejections'], 0)

    def test_early_admission_refusals_survive_restart_without_claiming_unknown_roots(self):
        child = self.start()
        self.assertEqual(self.raw('query', root=self.base)['error']['code'], 'service-project-denied')
        self.assertEqual(self.raw('query', unexpected='PRIVATE-CONTENT')['error']['code'], 'service-request-invalid')
        history = self.history(lambda h: h.get('admission_rejections') == 2)
        self.assertEqual(sum(row[3] for row in history['admission_cohorts']), 2)
        self.assertTrue(all(row[0] == '' for row in history['admission_cohorts']))
        metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
        self.assertEqual(metrics['rpc_admission_rejections'], 2)
        self.assertEqual(metrics['unobserved'], 0)
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        path = self.endpoint.parent / 'history/telemetry.sqlite'
        self.assertNotIn(b'PRIVATE-CONTENT', path.read_bytes())
        self.assertNotIn(str(self.base).encode(), path.read_bytes())
        self.start()
        self.assertEqual(self.history()['admission_rejections'], 2)

    def test_correlation_is_explicit_and_does_not_cross_sessions_or_projects(self):
        child = self.start()
        session = 'a' * 64
        query_id = 'query-one'
        query = self.raw('query', query='readLimit', request_id=query_id, session_id=session, model_id='fixture/model-a')
        parent = hashlib.sha256(query_id.encode()).hexdigest()
        for current_session, expected in [(session, 'observed'), ('b' * 64, 'unverified')]:
            read = self.raw('read', path='limits.js', snapshot=query['result']['snapshot_id'],
                            session_id=current_session, parent_request_id=parent)
            self.assertTrue(read['ok'], read)
            row = self.raw('service-status')['result']['telemetry']['request_metrics']['recent'][-1]
            self.assertEqual(row['follow_up'], expected)
        # The observed follow-up is the second request; persistence of the third
        # request may still be queued. Wait for the complete expected cohort.
        self.assertEqual(self.history(lambda h: h.get('observed_follow_ups') == 1 and
                                      h.get('correlated_requests') == 3)['correlated_requests'], 3)
        history = self.history(lambda h: any(r['model_id'] == 'fixture/model-a' for r in h.get('model_cohorts', [])))
        cohort = next(r for r in history['model_cohorts'] if r['model_id'] == 'fixture/model-a')
        self.assertEqual(cohort, {'model_id': 'fixture/model-a', 'requests': 1, 'reported_sessions': 1})
        for metadata in ({'model_id': 'fixture/model-a'}, {'session_id': session, 'model_id': 'bad model'}):
            self.assertEqual(self.raw('query', **metadata)['error']['code'], 'service-request-invalid')
        cli = self.run_ce('query', 'readLimit', '--service', '--session-id', 'CLI-PRIVATE-SESSION', '--model-id', 'fixture/model-b')
        self.assertTrue(cli['request_trace']['session_correlated'])
        self.assertEqual(cli['request_trace']['model_id'], 'fixture/model-b')
        self.assertNotIn('CLI-PRIVATE-SESSION', json.dumps(self.raw('service-status')))
        self.history(lambda h: any(r['model_id'] == 'fixture/model-b' for r in h.get('model_cohorts', [])))
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        self.start()
        persisted = self.history(lambda h: bool(h.get('model_cohorts')))
        self.assertTrue(any(r['model_id'] == 'fixture/model-b' and r['requests'] == 1 for r in persisted['model_cohorts']))

        refused = self.raw('query', session_id='PRIVATE-SESSION')
        self.assertEqual(refused['error']['code'], 'service-request-invalid')
        self.assertNotIn('PRIVATE-SESSION', json.dumps(self.raw('service-status')['result']['telemetry']['request_metrics']))

    def test_diagnostic_history_and_v1_upgrade(self):
        child = self.start()
        self.run_ce('query', 'readLimit', '--service', '--diagnostic')
        history = self.history(lambda h: bool(h.get('request_cohorts')))
        cohort = history['request_cohorts'][0]
        self.assertEqual(len(cohort), 22)
        self.assertEqual(cohort[1:4], ['query', 'diagnostic', 'warm'])
        self.assertEqual(cohort[4:7], [1, 0, 1])
        self.assertGreaterEqual(cohort[7], cohort[9])
        self.assertEqual(cohort[16:], [1, 1, 1, 1, 1, 1])
        self.assertFalse(self.raw('query', diagnostic='invalid')['ok'])
        self.assertFalse(self.raw('service-status', diagnostic=True)['ok'])
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        path = self.endpoint.parent / 'history/telemetry.sqlite'
        identity = path.stat().st_ino
        with closing(sqlite3.connect(path)) as db, db:
            if hasattr(time, 'CLOCK_THREAD_CPUTIME_ID'):
                payload, = db.execute("SELECT thread_cpu_ms FROM events WHERE kind='request' AND method='query'").fetchone()
                cpu = json.loads(payload)
                self.assertEqual(set(cpu), {'source', 'documents'})
                self.assertTrue(all(0 <= v <= 60000 for v in cpu.values()))
            for column in ('thread_cpu_ms', 'service_duration', 'reader_state', 'purpose', 'error_code', 'admission',
                           'documents', 'source', 'source_collection', 'final_verification'):
                db.execute(f'ALTER TABLE events DROP COLUMN {column}')
            db.execute('PRAGMA user_version=1')
        self.start()
        upgraded = self.history(lambda h: bool(h.get('request_cohorts')))
        self.assertEqual(path.stat().st_ino, identity)
        with closing(sqlite3.connect(path)) as db:
            self.assertIsNone(db.execute("SELECT thread_cpu_ms FROM events WHERE kind='request'").fetchone()[0])
        cohort = upgraded['request_cohorts'][0]
        self.assertEqual(cohort[2:4], ['unclassified', 'unknown'])
        self.assertEqual(cohort[4:7], [1, 0, 0])
        self.assertIsNone(cohort[7])
        self.assertEqual(cohort[16:], [1, 0, 0, 0, 0, 0])

    def check_notification_timings(self, result):
        waits = result['notification_wait_ms']
        fallback = result.get('notification_fallback', {})
        self.assertEqual(set(fallback), {k for k, v in waits.items() if 'bounded_wait' in v})
        self.assertEqual(set(waits), {'admission', 'final'})
        for phase, limit in [('admission', result['phase_ms']['admission']),
                             ('final', result['verification_phases_ms']['notifications'])]:
            elapsed = waits[phase]
            expected = {'total'}
            if os.uname().sysname == 'Darwin':
                expected.update({'serialization', 'native', 'callbacks'})
                if 'bounded_wait' in elapsed:
                    self.assertIn(fallback[phase], ('already-pending', 'wait-expired'))
                    expected.update({'bounded_wait', 'inventory'})
                    self.assertGreater(elapsed['inventory'], 0)
                    self.assertEqual(elapsed['native'], 0)
            self.assertEqual(set(elapsed), expected)
            self.assertTrue(all(isinstance(v, (float, int)) and v >= 0 for v in elapsed.values()))
            self.assertLessEqual(sum(v for k, v in elapsed.items() if k != 'total'), elapsed['total'] + .001)
            self.assertLessEqual(elapsed['total'], limit + .001)

    def test_final_check_timings_are_diagnostic_only(self):
        self.start()
        probe = self.raw('query', query='readLimit', diagnostic=True)['result']
        self.check_notification_timings(probe)
        stages = probe['verification_phases_ms']
        self.assertEqual(set(stages), {'source_bytes', 'projection', 'authority', 'exclusions',
                                       'notifications', 'artifacts', 'links', 'source_stability', 'accounting'})
        self.assertTrue(all(isinstance(v, (float, int)) and v >= 0 for v in stages.values()))
        self.assertLessEqual(sum(stages.values()), probe['phase_ms']['final_verification'] + 0.001)
        if os.uname().sysname in ('Darwin', 'Linux'):
            cpu = probe['verification_thread_cpu_ms']
            self.assertEqual(set(cpu), set(stages))
            self.assertTrue(all(isinstance(v, (float, int)) and v >= 0 for v in cpu.values()))
        plain = self.raw('query', query='readLimit')['result']
        self.assertNotIn('verification_phases_ms', plain)
        self.assertNotIn('verification_thread_cpu_ms', plain)
        self.assertNotIn('notification_wait_ms', plain)
        self.assertNotIn('notification_fallback', plain)
        self.assertEqual(probe['source_context'], plain['source_context'])
        self.assertEqual(probe['snapshot_id'], plain['snapshot_id'])
        self.assertNotIn('verification_phases_ms', json.dumps(self.raw('service-status')['result']))
        self.assertNotIn('verification_thread_cpu_ms', json.dumps(self.raw('service-status')['result']))
        self.assertNotIn('notification_wait_ms', json.dumps(self.raw('service-status')['result']))
        self.assertNotIn('notification_fallback', json.dumps(self.raw('service-status')['result']))

    def test_waiting_projects_do_not_block_a_ready_project(self):
        self.check_waiting_isolation(2)

    def test_waiting_limit_preserves_execution_and_control_capacity(self):
        self.check_waiting_isolation(4)

    def check_waiting_isolation(self, waiters):
        project_count = 5 + waiters + (1 if waiters == 4 else 0)
        for i in range(project_count - 1):
            root = self.base / f'other-{i}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {80 + i}; }}\n')
            (root / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        deadline = time.monotonic() + 15
        while True:
            status = self.raw('service-status')['result']
            if len(status['qualified_projects']) == project_count and all(r['ready'] for r in status['resident_projects']):
                break
            self.assertLess(time.monotonic(), deadline, status)
            time.sleep(.03)
        resident = {r['root'] for r in status['resident_projects']}
        cold = [root for root in self.roots if str(root) not in resident]
        self.assertEqual(len(cold), project_count - 5)
        with ExitStack() as stack:
            clients = []
            locks = []
            for i, root in enumerate(cold[:waiters]):
                workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
                lock = stack.enter_context((workspace / 'index/docs/kb/.shin-context.lock').open('rb'))
                fcntl.flock(lock, fcntl.LOCK_EX)
                locks.append(lock)
                client = stack.enter_context(self.connect())
                client.sendall((json.dumps(self.frame('query', root=root, query='readLimit', request_id=f'cold-{i}')) + '\n').encode())
                clients.append(client)
            deadline = time.monotonic() + 5
            while True:
                status = self.raw('service-status')['result']
                # Old binary counts both waiting requests as query workers.
                if status.get('waiting_requests', status['query_workers']) == waiters:
                    break
                self.assertLess(time.monotonic(), deadline, status)
                time.sleep(.02)
            if waiters == 4:
                refused = self.raw('query', root=cold[-1], query='readLimit')
                self.assertEqual(refused['error']['code'], 'service-busy')
                self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 4)
            ready = next(Path(r['root']) for r in status['resident_projects'] if r['ready'])
            started = time.monotonic()
            response = self.raw('query', root=ready, query='readLimit')
            self.assertTrue(response['ok'], response)
            self.assertEqual(response['result']['root'], str(ready))
            self.assertIn((ready / 'limits.js').read_text().strip(), response['result']['source_context'])
            self.assertLess(time.monotonic() - started, 2)
            self.assertEqual(status['query_workers'], 0)
            self.assertEqual(status['max_waiting_requests'], 4)
            # Cross-project followups remain fenced even while others wait.
            denied = self.raw('read', root=ready, path='limits.js', snapshot='fnv1a64:0000000000000000')
            self.assertEqual(denied['error']['code'], 'source-snapshot-mismatch')
            for lock in locks:
                fcntl.flock(lock, fcntl.LOCK_UN)
            for root, client in zip(cold, clients):
                response = self.receive(client)
                self.assertTrue(response['ok'], response)
                self.assertEqual(response['result']['root'], str(root))
                self.assertIn((root / 'limits.js').read_text().strip(), response['result']['source_context'])

    def test_reader_capacity_timeout_precedes_warmup_and_recovers(self):
        # Five resident slots, five cold replacements, one waiting project.
        for i in range(10):
            root = self.base / f'spare-{i}'
            root.mkdir()
            (root / 'limits.js').write_text('export function readLimit() { return 1; }\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        state = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots) and
            len(s['resident_projects']) == s['max_resident_projects'] and
            all(row['ready'] for row in s['resident_projects']), timeout=25)
        hot = {Path(row['root']) for row in state['resident_projects']}
        cold = [root for root in self.roots if root not in hot]
        target = cold.pop()
        self.assertEqual(len(cold), len(hot))
        def resume(pid):
            try:
                os.kill(pid, signal.SIGCONT)
            except ProcessLookupError:
                pass
        with ExitStack() as stack:
            for root in cold:
                workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
                lock = stack.enter_context((workspace / 'index/docs/kb/.shin-context.lock').open('rb'))
                fcntl.flock(lock, fcntl.LOCK_EX)
                self.raw('status', root=root, wait_for_ready=False)
                readers = self.raw('service-status')['result']['resident_projects']
                row = next(r for r in readers if r['root'] == str(root))
                self.assertFalse(row['ready'])
                self.assertGreater(row['pid'], 1)
                os.kill(row['pid'], signal.SIGSTOP)
                stack.callback(resume, row['pid'])
            refusal = self.raw('query', root=target, query='readLimit', readiness_wait_ms=5000, diagnostic=True)
            self.assertEqual(refusal['error']['code'], 'project-updating')
            detail = refusal['error']['diagnostic']
            self.assertEqual(detail['reason'], 'reader-capacity')
            self.assertTrue(detail['context_qualified'])
            self.assertFalse(detail['execution_started'])
            self.assertGreater(detail['admission_wait_ms']['capacity'], 0)
            self.assertNotIn('reader', detail['admission_wait_ms'])
            state = self.raw('service-status')['result']
            self.assertFalse(any(r['root'] == str(target) for r in state['resident_projects']))
        self.wait_service_state(lambda s: all(r['ready'] for r in s['resident_projects']), timeout=10)
        self.assertTrue(self.raw('query', root=target, query='readLimit')['ok'])

    def test_mixed_reader_publication_and_cancelled_waits(self):
        # Two standby readers, a held publication and a ready project. Choose
        # by actual residency rather than relying on the order of startup.
        for index in range(1, 7):
            root = self.base / f'other-{index}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {7 + index}; }}\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        state = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots) and
            len(s['resident_projects']) == s['max_resident_projects'] and
            all(row['ready'] for row in s['resident_projects']), timeout=15)
        hot = [Path(row['root']) for row in state['resident_projects']]
        cold, cancelled = [root for root in self.roots if root not in hot][:2]
        active, editing = hot[-2:]

        def index_dir(root):
            return self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest() / 'index/docs/kb'

        def ask(root, name):
            client = self.connect()
            frame = self.frame('query', root=root, query='readLimit in limits.js', request_id=name, diagnostic=True)
            client.sendall((json.dumps(frame) + '\n').encode())
            return client

        def finish(client, root):
            reply = self.receive(client)
            self.assertTrue(reply['ok'], reply.get('error'))
            result = reply['result']
            expected = 971 if root == editing else 7 + self.roots.index(root)
            self.assertIn(f'return {expected};', result['source_context'])
            return result['work_performed'].get('admission_wait_ms', {})

        with (index_dir(editing) / '.shin-context-writer.lock').open('a+b') as publication, \
             (index_dir(cancelled) / '.shin-context.lock').open('rb') as cancel_lock, \
             (index_dir(cold) / '.shin-context.lock').open('rb') as cold_lock:
            fcntl.flock(publication, fcntl.LOCK_EX)
            (editing / 'limits.js').write_text('export function readLimit() { return 971; }\n')
            self.wait_service_state(lambda s: all(r['root'] != str(editing) for r in s['qualified_projects']))
            # Protect the ready reader from LRU eviction before admitting the two cold requests.
            self.assertTrue(self.raw('query', root=active, query='readLimit')['ok'])
            fcntl.flock(cancel_lock, fcntl.LOCK_EX)
            fcntl.flock(cold_lock, fcntl.LOCK_EX)
            pending = ask(editing, 'publish')
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            warming = ask(cold, 'cold')
            drop = ask(cancelled, 'cancel')
            live = ask(active, 'active')
            waits = {'active': finish(live, active)}
            self.wait_service_state(lambda s: s['waiting_requests'] == 3)
            drop.close()
            self.wait_service_state(lambda s: s['waiting_requests'] == 2)
            fcntl.flock(cancel_lock, fcntl.LOCK_UN)
            fcntl.flock(cold_lock, fcntl.LOCK_UN)
            waits['cold'] = finish(warming, cold)
            fcntl.flock(publication, fcntl.LOCK_UN)
            waits['publish'] = finish(pending, editing)

        self.assertNotIn('reader', waits['active'])
        self.assertGreater(waits['cold']['reader'], 0)
        self.assertGreater(waits['publish']['publication'], 0)
        recent = self.raw('service-status')['result']['telemetry']['request_metrics']['recent']
        queue = {'reader', 'publication', 'qualification', 'project', 'capacity'}
        for name in ('active', 'publish', 'cancel', 'cold'):
            rows = [r for r in recent if r['request_id'] == hashlib.sha256(name.encode()).hexdigest()]
            self.assertEqual(len(rows), 1)
            row = rows[0]
            if name == 'cancel':
                self.assertEqual(row['stage'], 'admission')
                self.assertEqual(row['error_code'], 'client-disconnected')
                continue
            self.assertEqual(row['stage'], 'execution')
            self.assertIsNotNone(row['phase_ms']['final_verification'])
            self.assertEqual(waits[name], {k: v for k, v in row['wait_events_ms'].items() if k in queue})

    def test_cold_reader_time_is_separate_from_worker_execution(self):
        for i in range(5):
            root = self.base / f'other-{i}'
            root.mkdir()
            (root / 'limits.js').write_text('export function readLimit() { return 7; }\n')
            (root / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        deadline = time.monotonic() + 10
        cold = None
        while time.monotonic() < deadline:
            status = self.raw('service-status')['result']
            if len(status['qualified_projects']) == 6 and all(r['ready'] for r in status['resident_projects']):
                resident = {r['root'] for r in status['resident_projects']}
                cold = next(root for root in self.roots if str(root) not in resident)
                break
            time.sleep(.03)
        self.assertIsNotNone(cold)
        over_budget = ' '.join(f'термин{i}' for i in range(65))
        refused = self.raw('query', root=cold, query=over_budget, diagnostic=True)
        self.assertEqual(refused['error']['code'], 'source-discovery-token-limit', refused)
        self.assertIn('64 distinct', refused['error']['message'])
        after = self.raw('service-status')['result']
        self.assertEqual(after['resident_evictions'], status['resident_evictions'])
        self.assertEqual({r['root']: r['pid'] for r in after['resident_projects']},
                         {r['root']: r['pid'] for r in status['resident_projects']})
        self.assertEqual(after['telemetry']['request_metrics']['recent'][-1]['stage'], 'admission')
        response = self.raw('query', root=cold, query='readLimit', diagnostic=True)
        self.assertTrue(response['ok'], response)
        state = self.raw('service-status')['result']
        metric = state['telemetry']['request_metrics']['recent'][-1]
        self.assertEqual(metric['reader_state'], 'cold')
        self.assertEqual(metric['purpose'], 'diagnostic')
        self.assertGreater(metric['service_duration_ms'], metric['duration_ms'])
        reader = next(r for r in state['resident_projects'] if r['root'] == str(cold))
        preparation = reader['preparation']['reader_preparation']
        self.assertFalse(preparation['parallel_audit'])  # Small snapshot
        self.assertTrue(0 < preparation['source_audit_ms'] <= preparation['total_ms'])
        # This has over 64 words but only two distinct unicode61 terms.
        repeated = self.raw('query', root=cold, query='readLimit ' + 'CAFÉ cafe ' * 70, diagnostic=True)
        self.assertTrue(repeated['ok'], repeated)
        self.assertEqual(repeated['result']['snapshot_id'], response['result']['snapshot_id'])
        metric = self.raw('service-status')['result']['telemetry']['request_metrics']['recent'][-1]
        self.assertEqual(metric['reader_state'], 'warm')

    def test_status_sweep_keeps_recent_context_and_allows_real_demand(self):
        for i in range(7):
            root = self.base / f'sweep-{i}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {i}; }}\n')
            (root / 'README.md').write_text('# Limits\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        initial = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots) and
            len(s['resident_projects']) == 5 and all(x['ready'] for x in s['resident_projects']), timeout=15)
        hot = {r['root']: r['pid'] for r in initial['resident_projects'][:4]}
        for root in hot:
            self.assertTrue(self.raw('query', root=root, query='readLimit')['ok'])
        # Observe the remaining ready reader last, then rotate all other
        # projects through it. Even successful probes must not promote it.
        standby = [r for r in self.roots if str(r) not in hot]
        for root in standby:
            response = self.raw('status', root=root)
            self.assertTrue(response['ok'], response)
        after = self.raw('service-status')['result']
        self.assertEqual(len(after['resident_projects']), 5)
        self.assertEqual({r['root']: r['pid'] for r in after['resident_projects'] if r['root'] in hot}, hot)
        rotated = next(r for r in after['resident_projects'] if r['root'] == str(standby[-1]))
        preparation = rotated['preparation']['reader_preparation']
        restore = preparation['cache_restore_ms']
        self.assertEqual(set(restore), {'image', 'integrity', 'records', 'freshness', 'terms'})
        self.assertTrue(all(0 <= ms <= preparation['total_ms'] for ms in restore.values()))
        for root in hot:
            answer = self.raw('query', root=root, query='readLimit')
            self.assertTrue(answer['result']['work_performed']['resident_cache_hit'])
        # The recent-use preference cannot deny a sixth project its turn.
        for root in standby[:2]:
            self.assertTrue(self.raw('query', root=root, query='readLimit')['ok'])
        final = self.raw('service-status')['result']
        self.assertEqual(len(final['resident_projects']), 5)
        self.assertLess(len(hot.keys() & {r['root'] for r in final['resident_projects']}), 4)

    def test_invalid_query_keeps_the_qualified_resident(self):
        self.start()
        initial = self.raw('query', query='readLimit')
        self.assertTrue(initial['ok'], initial)
        snapshot = initial['result']['snapshot_id']
        before = self.raw('service-status')['result']
        reader = next(r for r in before['resident_projects'] if r['root'] == str(self.root))
        for query in ('', ' \t\n'):
            with self.subTest(query=repr(query)):
                refused = self.raw('query', query=query)
                self.assertFalse(refused['ok'], refused)
                self.assertIn(refused['error']['code'], ('invalid-source-query', 'missing-query'))
                self.assertNotIn('source_context', refused)
                status = self.raw('service-status')['result']
                retained = [r for r in status['resident_projects'] if r['root'] == str(self.root)]
                self.assertEqual(len(retained), 1, {
                    'resident_errors': status['resident_errors'],
                    'qualified_projects': status['qualified_projects'],
                })
                self.assertEqual(retained[0]['pid'], reader['pid'])
                self.assertTrue(retained[0]['ready'])
                self.assertEqual(status['qualified_projects'], before['qualified_projects'])
                valid = self.raw('query', query='readLimit', diagnostic=True)
                self.assertTrue(valid['ok'], valid)
                self.assertEqual(valid['result']['snapshot_id'], snapshot)
                self.assertIn('return 7;', valid['result']['source_context'])
                metric = self.raw('service-status')['result']['telemetry']['request_metrics']['recent'][-1]
                self.assertEqual(metric['reader_state'], 'warm')



    def wait_service_state(self, predicate, timeout=5):
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            state=self.raw('service-status')['result']
            if predicate(state):return state
            time.sleep(.02)
        self.fail('service state did not converge: '+json.dumps(state))

    def hold_reader(self, root=None):
        root=root or self.root
        readers=self.raw('service-status')['result']['resident_projects']
        pid=next(row['pid'] for row in readers if row['root']==str(root) and row['ready'])
        os.kill(pid,signal.SIGSTOP)
        def release():
            try:os.kill(pid,signal.SIGCONT)
            except ProcessLookupError:pass
        self.addCleanup(release)
        return pid

    def test_first_query_during_explicit_service_start_has_a_bound_reader(self):
        # Hold qualification until the first client is waiting, so constructor
        # admission cannot race ahead of the test's startup query.
        with (self.workspace()/'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.start(ready=False)
            pending = self.connect()
            pending.sendall((json.dumps(self.frame('query', query='readLimit', request_id='first-startup-query'))+'\n').encode())
            self.wait_service_state(lambda state: state['waiting_requests'] == 1)
            fcntl.flock(lock, fcntl.LOCK_UN)
        result = self.receive(pending)
        self.assertTrue(result['ok'], result)
        self.assertIn('return 7;', result['result']['source_context'])
        status = self.raw('service-status')['result']
        self.assertEqual(status['resident_errors'], {})
        self.assertTrue(self.raw('query', query='readLimit')['ok'])

    def test_startup_reader_can_qualify_while_another_publication_is_locked(self):
        other = self.base / 'independent'
        other.mkdir()
        (other / 'limits.js').write_text('export function readLimit() { return 91; }\n')
        self.init(root=other)
        self.roots.append(other)
        with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.start(ready=False)
            response = self.raw('query', root=other, query='readLimit')
            self.assertTrue(response['ok'], response)
            self.assertIn('return 91;', response['result']['source_context'])
            state = self.raw('service-status')['result']
            self.assertEqual([r['root'] for r in state['qualified_projects']], [str(other)])
            self.assertFalse(next(r for r in state['resident_projects'] if r['root'] == str(self.root))['ready'])
            rows = {row['root']: row for row in state['telemetry']['project_states']}
            self.assertFalse(rows[str(self.root)]['query_ready'])
            self.assertTrue(rows[str(other)]['query_ready'])
            self.assertEqual(rows[str(other)]['last_completed_phase'], 'current')
            self.assertNotIn('startup_proof', json.dumps(state))
            self.assertEqual(self.raw('query', root=other, query='readLimit',
                                      startup={'revision': 0})['error']['code'], 'service-request-invalid')
        self.wait_service_state(lambda state: len(state['qualified_projects']) == 2)

    def test_stale_startup_falls_back_before_serving_and_keeps_new_content(self):
        source = self.root / 'limits.js'
        original = source.stat()
        source.write_text('export function readLimit() { return 8; }\n')
        os.utime(source, ns=(original.st_atime_ns, original.st_mtime_ns))
        self.start(ready=False)
        result = self.raw('query', query='readLimit', readiness_wait_ms=20000)
        self.assertTrue(result['ok'], result)
        self.assertIn('return 8;', result['result']['source_context'])
        self.assertNotIn('return 7;', result['result']['source_context'])
        status = self.raw('service-status')['result']
        self.assertFalse(status['resident_projects'][0]['preparation'].get('startup_qualification', False))
        self.assertFalse(status['resident_errors'])

    def test_ready_status_queues_behind_other_projects_without_extra_workers(self):
        for i in range(3):
            root = self.base / f'peer-{i}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export const limit = {i};\n')
            self.init(root=root)
            self.roots.append(root)
        service = self.start()
        # Submit all five frames in one poll. The service collects worker
        # replies before admitting the batch, so the final frame observes
        # two occupied slots and two waiters. Let the readers run normally:
        # decoding the witness in Python must not hold up their replies.
        os.kill(service.pid, signal.SIGSTOP)
        try:
            self.assertTrue(os.WIFSTOPPED(os.waitpid(service.pid, os.WUNTRACED)[1]))
            clients = [self.connect() for _ in self.roots]
            probe = self.connect()
            for i, (root, client) in enumerate(zip(self.roots, clients)):
                request = self.frame('status', root=root, wait_for_ready=False, request_id=f'probe-{i}')
                client.sendall((json.dumps(request) + '\n').encode())
            probe.sendall((json.dumps(self.frame('service-status')) + '\n').encode())
        finally:
            os.kill(service.pid, signal.SIGCONT)
        state = self.receive(probe)['result']
        self.assertEqual((state['query_workers'], state['waiting_requests']), (2, 2))
        for i, client in enumerate(clients):
            response = self.receive(client)
            self.assertTrue(response['ok'], response)
            self.assertEqual(response['result']['root'], str(self.roots[i]))
        self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

        # Sustained contention still refuses before execution. A status
        # cannot turn its brief queue slot into a preparation wait.
        pids = [self.hold_reader(root) for root in self.roots[:2]]
        occupied = [self.connect(), self.connect()]
        try:
            for i, client in enumerate(occupied):
                request = self.frame('status', root=self.roots[i], request_id=f'held-{i}')
                client.sendall((json.dumps(request) + '\n').encode())
            self.wait_service_state(lambda state: state['query_workers'] == 2)
            error = self.raw('status', root=self.roots[2], wait_for_ready=False)['error']
            self.assertEqual(error['code'], 'service-busy')
            self.assertEqual(error['diagnostic']['reason'], 'execution-capacity')
            self.assertFalse(error['diagnostic']['execution_started'])
            self.assertEqual(error['diagnostic']['execution_wait_limit_ms'], 500)
        finally:
            for pid in pids:
                os.kill(pid, signal.SIGCONT)
        for client in occupied:
            self.assertTrue(self.receive(client)['ok'])
        self.assertTrue(self.raw('status', root=self.roots[2], wait_for_ready=False)['ok'])

    def simultaneous(self, service, first, second):
        # Queue both frames before the next turn, without sleeping through
        # the contention deadline. No worker synchronization in production.
        os.kill(service.pid, signal.SIGSTOP)
        try:
            self.assertTrue(os.WIFSTOPPED(os.waitpid(service.pid, os.WUNTRACED)[1]))
            a, b = self.connect(), self.connect()
            a.sendall((json.dumps(first) + '\n').encode())
            b.sendall((json.dumps(second) + '\n').encode())
            return a, b
        finally:
            os.kill(service.pid, signal.SIGCONT)

    def test_shared_generation_preserves_requests_and_releases_both_slots(self):
        (self.root / 'second.js').write_text('export function separateAmount() { return 98761; }\n')
        self.init()
        service = self.start()
        head = self.raw('query', query='readLimit')['result']['snapshot_id']
        for cancel in (False, True):
            pid = self.hold_reader()
            first, second = self.simultaneous(service,
                self.frame('query', request_id='one', query='readLimit'),
                self.frame('read', request_id='two', snapshot=head, path='second.js'))
            try:
                state = self.wait_service_state(lambda s: s['query_workers'] == 2)
                self.assertEqual(state['waiting_requests'], 0)
                self.assertEqual(len(state['resident_projects']), 1)
                self.assertEqual(state['resident_projects'][0]['pid'], pid)
                if cancel:
                    first.close()
                    self.wait_service_state(lambda s: any(
                        r.get('error_code') == 'client-disconnected'
                        for r in s['telemetry']['request_metrics']['recent']))
            finally:
                os.kill(pid, signal.SIGCONT)
            if not cancel:
                a = self.receive(first)
                self.assertEqual(a['request_id'], 'one')
                self.assertEqual(a['result']['snapshot_id'], head)
                self.assertIn('return 7;', a['result']['source_context'])
            b = self.receive(second)
            self.assertEqual(b['request_id'], 'two')
            self.assertEqual(b['result']['snapshot_id'], head)
            self.assertIn('return 98761;', b['result']['source_context'])
            self.assertNotIn('return 7;', b['result']['source_context'])
            self.assertEqual(b['result']['work_performed']['full_generations'], 0)
            state = self.raw('service-status')['result']
            self.assertEqual(state['query_workers'], 0)
            self.assertEqual(state['shared_read_pairs'], 1 + int(cancel))

    def test_shared_generation_does_not_rebind_a_retired_snapshot(self):
        service = self.start()
        head = self.raw('query', query='readLimit')['result']['snapshot_id']
        self.hold_reader()
        first, second = self.simultaneous(service,
            self.frame('query', request_id='fresh', query='readLimit', readiness_wait_ms=20000),
            self.frame('read', request_id='pinned', path='limits.js', snapshot=head))
        with first, second:
            self.wait_service_state(lambda s: s['query_workers'] == 2)
            (self.root / 'limits.js').write_text('export function readLimit() { return 8; }\n')
            first.settimeout(25)
            current = self.receive(first)
            expired = self.receive(second)
        self.assertTrue(current['ok'], current.get('error'))
        self.assertNotEqual(current['result']['snapshot_id'], head)
        self.assertIn('return 8;', current['result']['source_context'])
        self.assertNotIn('result', expired)
        self.assertEqual(expired['error']['code'], 'source-snapshot-mismatch')
        state = self.raw('service-status')['result']
        self.assertEqual(state['query_workers'], 0)
        for name in ('fresh', 'pinned'):
            trace = hashlib.sha256(name.encode()).hexdigest()
            self.assertEqual(sum(r['request_id'] == trace for r in state['telemetry']['request_metrics']['recent']), 1)

    def test_shared_generation_has_independent_query_cursors(self):
        (self.root / 'second.js').write_text('export function separateAmount() { return 98761; }\n')
        self.init()
        service = self.start()
        left = self.frame('query', request_id='left', query='Where is readLimit defined in limits.js?')
        right = self.frame('query', request_id='right', query='Where is separateAmount defined in second.js?')
        expected = [self.raw('query', query=q['query'])['result'] for q in (left, right)]
        self.assertIn('return 7;', expected[0]['source_context'])
        self.assertIn('return 98761;', expected[1]['source_context'])
        for duplicate in (False, True):
            right['request_id'] = 'left' if duplicate else 'right'
            a, b = self.simultaneous(service, left, right)
            with a, b:
                for index, channel in enumerate((a, b)):
                    response = self.receive(channel)
                    self.assertTrue(response['ok'], response.get('error'))
                    self.assertEqual(response['request_id'], (left, right)[index]['request_id'])
                    for key in ('snapshot_id', 'source_context'):
                        self.assertEqual(response['result'][key], expected[index][key])
            # Duplicate identities use the serial queue. Even on the same
            # generation they must never compete for reply correlation.
            self.assertEqual(self.raw('service-status')['result']['shared_read_pairs'], 1)

    def test_short_same_project_collision_waits_and_preserves_execution_capacity(self):
        other=self.base/'independent';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other);self.roots.append(other);service=self.start()
        pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='first'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        # Queue one status witness in the same controlled admission batch. A
        # polling round trip must not spend the real 500 ms execution wait.
        os.kill(service.pid,signal.SIGSTOP)
        try:
            # kill queues the signal; wait for the actual stop before opening
            # either socket, so admission cannot start between their sends.
            stopped,status=os.waitpid(service.pid,os.WUNTRACED)
            self.assertEqual(stopped,service.pid)
            self.assertTrue(os.WIFSTOPPED(status),status)
            self.assertEqual(os.WSTOPSIG(status),signal.SIGSTOP)
            second=self.connect();second.sendall((json.dumps(self.frame('query',query='readLimit',request_id='second'))+'\n').encode())
            probe=self.connect();probe.sendall((json.dumps(self.frame('service-status'))+'\n').encode())
        finally:
            os.kill(service.pid,signal.SIGCONT)
        try:
            waiting=self.receive(probe)['result']
        finally:
            probe.close();os.kill(pid,signal.SIGCONT)
        # A queued request has not consumed the second execution slot.
        self.assertEqual(waiting['query_workers'],1)
        self.assertEqual(waiting['waiting_requests'],1)
        # Read results only after releasing the reader; the witness above
        # covers both queue presence and the unused second execution slot.
        original=self.receive(first);self.assertTrue(original['ok'],original)
        response=self.receive(second);self.assertTrue(response['ok'],response)
        self.assertEqual(original['result']['snapshot_id'],response['result']['snapshot_id'])
        metrics=self.raw('service-status')['result']['telemetry']['request_metrics']['recent']
        queued=next(row for row in metrics if row['request_id']==hashlib.sha256(b'second').hexdigest())
        self.assertGreater(queued['wait_ms'],0)
        self.assertGreater(queued['wait_events_ms']['project'], 0)
        self.assertIn('index_lock', queued['wait_events_ms'])
        self.assertIn('source_check', queued['wait_events_ms'])
        self.assertEqual(queued['reader_state'],'warm')
        self.assertEqual(queued['stage'],'execution')

    def test_busy_project_waiter_does_not_block_an_independent_project(self):
        other=self.base/'independent';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other);self.roots.append(other);self.start()
        pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='holding'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        second=self.connect();second.sendall((json.dumps(self.frame('query',query='readLimit',request_id='busy-waiter'))+'\n').encode())
        self.wait_service_state(lambda state:state['waiting_requests']==1)
        # The first reader remains stopped throughout the independent query.
        # Its waiter must expire without execution, even on a slow CI worker.
        began=time.monotonic();independent=self.raw('query',root=other,query='readLimit')
        self.assertTrue(independent['ok'],independent);self.assertLess(time.monotonic()-began,2)
        self.assertIn('return 99;',independent['result']['source_context'])
        response=self.receive(second)
        self.assertEqual(response['error']['code'],'service-busy',response)
        self.assertEqual(response['error']['diagnostic']['execution_started'],False)
        self.assertEqual(response['error']['diagnostic']['reason'],'project-executing')
        self.assertEqual(self.raw('service-status')['result']['query_workers'],1)
        os.kill(pid,signal.SIGCONT);self.assertTrue(self.receive(first)['ok'])
        self.assertTrue(self.raw('query',query='readLimit')['ok'])

    def test_queued_busy_request_expires_once_without_execution(self):
        self.start();pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='holding'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        second=self.connect();started=time.monotonic()
        second.sendall((json.dumps(self.frame('query',query='readLimit',request_id='busy-timeout'))+'\n').encode())
        response=self.receive(second);elapsed=time.monotonic()-started
        self.assertEqual(response['error']['code'],'service-busy',response)
        self.assertGreaterEqual(elapsed,.45);self.assertLess(elapsed,2)
        self.assertEqual(response['error']['diagnostic']['execution_started'],False)
        self.assertEqual(response['error']['diagnostic']['reason'],'project-executing')
        state=self.raw('service-status')['result']
        self.assertEqual(state['waiting_requests'],0);self.assertEqual(state['query_workers'],1)
        metric=next(row for row in state['telemetry']['request_metrics']['recent'] if row['request_id']==hashlib.sha256(b'busy-timeout').hexdigest())
        self.assertEqual(metric['stage'],'admission')
        os.kill(pid,signal.SIGCONT);self.assertTrue(self.receive(first)['ok'])
        self.assertTrue(self.raw('query',query='readLimit')['ok'])

    def test_search_admitted_while_same_project_session_is_running(self):
        self.start()
        before = self.raw('query', query='readLimit')['result']
        session = self.frame('resume', request_id='checking-note', session_id='a' * 64,
                             session={'task_id': 'b' * 64, 'task': 'Review the limit'})
        query = self.frame('query', query='readLimit', request_id='independent-reader')
        with self.connect() as notes, self.connect() as reader:
            # Pin both workers at their shared publication lock. Observe actual
            # admission before releasing either, independent of machine speed.
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                notes.sendall((json.dumps(session) + '\n').encode())
                self.wait_service_state(lambda state: state['query_workers'] == 1)
                reader.sendall((json.dumps(query) + '\n').encode())
                state = self.wait_service_state(lambda state: state['query_workers'] == 2)
                self.assertEqual(state['waiting_requests'], 0)
                self.assertTrue(state['resident_projects'][0]['busy'])
            reply = self.receive(reader)
            self.assertTrue(reply['ok'], reply)
            for key in ['source_context', 'snapshot_id']:
                self.assertEqual(reply['result'][key], before[key])
            self.assertEqual(self.receive(notes)['error']['code'], 'session-checkpoint-not-found')
        self.wait_service_state(lambda state: state['query_workers'] == state['waiting_requests'] == 0)

        # Losing a reader must not cancel an independent note assessment.
        with self.connect() as notes:
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                with self.connect() as reader:
                    reader.sendall((json.dumps(query) + '\n').encode())
                    self.wait_service_state(lambda state: state['query_workers'] == 1)
                    notes.sendall((json.dumps(session) + '\n').encode())
                    self.wait_service_state(lambda state: state['query_workers'] == 2)
                self.wait_service_state(lambda state: state['query_workers'] == 1)
            self.assertEqual(self.receive(notes)['error']['code'], 'session-checkpoint-not-found')
        self.wait_service_state(lambda state: state['query_workers'] == state['waiting_requests'] == 0)

    def test_session_refresh_preserves_active_search(self):
        self.start()
        snapshot = self.raw('query', query='readLimit')['result']['snapshot_id']
        pid = self.hold_reader()
        kb = self.workspace() / 'index/docs/kb'
        with self.connect() as search, self.connect() as notes, (kb / '.shin-context-writer.lock').open('a+b') as writer:
            # Hold publication until the search has independently checked the
            # unchanged file. Make the session observe the edit before the reader.
            fcntl.flock(writer, fcntl.LOCK_EX)
            with (kb / '.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                query = self.frame('query', query='readLimit', request_id='active-search', readiness_wait_ms=20000)
                search.sendall((json.dumps(query) + '\n').encode())
                self.wait_service_state(lambda s: s['query_workers'] == 1)
                resume = self.frame('resume', request_id='overlapping-resume', session_id='a' * 64,
                                    session={'task_id': 'b' * 64, 'task': 'Review the limit'})
                notes.sendall((json.dumps(resume) + '\n').encode())
                self.wait_service_state(lambda s: s['query_workers'] == 2)
                (self.root / 'added.py').write_text('def added(): return 42\n')
            self.assertEqual(self.receive(notes)['error']['code'], 'project-updating')
            state = self.raw('service-status')['result']
            self.assertFalse(state['qualified_projects'])
            self.assertEqual(state['query_workers'], 1)
            self.assertFalse(state['resident_projects'][0]['ready'])
            self.assertEqual(state['resident_projects'][0]['pid'], pid)
            self.assertEqual(self.raw('status', wait_for_ready=False)['error']['code'], 'project-updating')
            os.kill(pid, signal.SIGCONT)
            reply = self.receive(search)
            self.assertTrue(reply['ok'], reply)
            self.assertEqual(reply['result']['state'], 'refreshing')
            self.assertEqual(reply['result']['snapshot_id'], snapshot)
            self.assertIn('return 7;', reply['result']['source_context'])
        self.wait_service_state(lambda s: s['qualified_projects'] and s['query_workers'] == s['waiting_requests'] == 0,
                                timeout=10)
        later = self.raw('query', query='added')
        self.assertTrue(later['ok'], later)
        self.assertNotEqual(later['result']['snapshot_id'], snapshot)
        self.assertIn('return 42', later['result']['source_context'])

    @contextmanager
    def held_publication(self):
        (self.root / 'stable.js').write_text('export function vintageOak() { return 98761; }\n')
        self.init()
        self.start()
        head = self.raw('query', query='vintageOak')['result']['snapshot_id']
        kb = self.workspace() / 'index/docs/kb'
        with (kb / '.shin-context-writer.lock').open('a+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            state = self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                and p.get('active_refresh_stage') == 'publication'
                for p in s['telemetry']['project_states']), timeout=10)
            yield head, state['resident_projects'][0]['pid']

    def test_disconnected_selection_drains_without_replacing_the_reader(self):
        with self.held_publication() as (head, pid):
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                os.kill(pid, signal.SIGSTOP)
                try:
                    with self.connect() as peer:
                        read = self.frame('read', request_id='cancelled', path='stable.js', snapshot=head)
                        peer.sendall((json.dumps(read) + '\n').encode())
                        self.wait_service_state(lambda s: s['query_workers'] == s['waiting_requests'] == 1)
                    state = self.wait_service_state(lambda s: s['waiting_requests'] == 0)
                    self.assertEqual(state['query_workers'], 1)
                    self.assertEqual(state['resident_projects'][0]['pid'], pid)
                    # The stopped reader cannot complete selection. The
                    # disconnected client was still waiting for admission.
                    cancelled = state['telemetry']['request_metrics']['recent'][-1]
                    self.assertEqual(cancelled['stage'], 'admission')
                    self.assertEqual(cancelled['error_code'], 'client-disconnected')
                    self.assertGreater(cancelled['wait_ms'], 0)
                    self.assertLessEqual(cancelled['wait_ms'], cancelled['service_duration_ms'])
                finally:
                    try:
                        os.kill(pid, signal.SIGCONT)
                    except ProcessLookupError:
                        pass
                self.wait_service_state(lambda s: s['query_workers'] == 0)
            resumed = self.raw('read', path='stable.js', snapshot=head)
            self.assertTrue(resumed['ok'], resumed)
            self.assertIn('return 98761;', resumed['result']['source_context'])
            self.assertEqual(resumed['result']['state'], 'refreshing')
            self.assertEqual(self.raw('service-status')['result']['resident_projects'][0]['pid'], pid)

    def test_disconnected_selection_cannot_pin_an_unresponsive_reader(self):
        with self.held_publication() as (head, pid):
            os.kill(pid, signal.SIGSTOP)
            try:
                with self.connect() as peer:
                    read = self.frame('read', path='stable.js', snapshot=head)
                    peer.sendall((json.dumps(read) + '\n').encode())
                    self.wait_service_state(lambda s: s['query_workers'] == s['waiting_requests'] == 1)
                # The original request has a five-second readiness allowance.
                # A cancelled selection must release its slot much sooner.
                state = self.wait_service_state(lambda s: s['waiting_requests'] == s['query_workers'] == 0,
                                                timeout=3)
                self.assertNotIn(pid, [r['pid'] for r in state['resident_projects']])
            finally:
                try:
                    os.kill(pid, signal.SIGCONT)
                except ProcessLookupError:
                    pass
        updated = self.raw('query', query='readLimit', readiness_wait_ms=20000)
        self.assertTrue(updated['ok'], updated)
        self.assertNotEqual(updated['result']['snapshot_id'], head)
        self.assertIn('return 73;', updated['result']['source_context'])

    def test_queued_selection_keeps_original_preparation_wait(self):
        with self.held_publication() as (head, pid), self.connect() as first:
            second = self.connect()
            # Force a short execution collision, then let the second search
            # discover that its own file needs the replacement generation.
            os.kill(pid, signal.SIGSTOP)
            try:
                stable = self.frame('query', query='vintageOak', request_id='first-match')
                first.sendall((json.dumps(stable) + '\n').encode())
                self.wait_service_state(lambda s: s['query_workers'] == 1)
                changed = self.frame('query', query='readLimit', request_id='second-match', readiness_wait_ms=20000)
                second.sendall((json.dumps(changed) + '\n').encode())
                self.wait_service_state(lambda s: s['waiting_requests'] == 2)
            finally:
                os.kill(pid, signal.SIGCONT)
            self.assertIn('return 98761;', self.receive(first)['result']['source_context'])
            self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
            self.assertFalse(select.select([second], [], [], .65)[0])
        updated = self.receive(second)
        self.assertTrue(updated['ok'], updated)
        self.assertNotEqual(updated['result']['snapshot_id'], head)
        self.assertIn('return 73;', updated['result']['source_context'])
        self.assertNotIn('return 7;', updated['result']['source_context'])
        self.assertEqual(self.raw('read', path='limits.js', snapshot=head)['error']['code'], 'source-snapshot-mismatch')

    def test_publication_wait_is_not_execution_contention(self):
        with self.held_publication() as (head, _), self.connect() as first, self.connect() as second:
            with (self.workspace() / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                for i, client in enumerate((first, second)):
                    query = self.frame('query', query='vintageOak', request_id=f'pending-lock-{i}', readiness_wait_ms=20000)
                    client.sendall((json.dumps(query) + '\n').encode())
                    self.wait_service_state(lambda s: s['waiting_requests'] == i + 1 and s['query_workers'] == 0)
                self.assertFalse(select.select([first, second], [], [], .65)[0])
            for client in (first, second):
                reply = self.receive(client)
                self.assertTrue(reply['ok'], reply)
                self.assertEqual(reply['result']['snapshot_id'], head)
                self.assertIn('return 98761;', reply['result']['source_context'])
            state = self.raw('service-status')['result']
            self.assertEqual(state['waiting_requests'], 0)
            self.assertEqual(state['query_workers'], 0)
            calls = state['telemetry']['request_metrics']['recent']
            ids = [hashlib.sha256(f'pending-lock-{i}'.encode()).hexdigest() for i in range(2)]
            self.assertEqual([r['request_id'] for r in calls if r['request_id'] in ids], ids)

    def test_project_queue_is_fifo_bounded_and_resolves_each_frame_once(self):
        service=self.start();pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='serial-0'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        # Queue an ordered batch before admission starts. Serial status round
        # trips used to spend the real 500 ms deadline on test coordination.
        # The reader stays stopped; all queue/capacity observations are genuine.
        os.kill(service.pid,signal.SIGSTOP)
        try:
            queued=[]
            for i in range(1,5):
                client=self.connect();queued.append(client)
                client.sendall((json.dumps(self.frame('query',query='readLimit',request_id=f'serial-{i}'))+'\n').encode())
            overflow=self.connect();overflow.sendall((json.dumps(self.frame('query',query='readLimit',request_id='over-capacity'))+'\n').encode())
            status_client=self.connect();status_client.sendall((json.dumps(self.frame('status',wait_for_ready=False))+'\n').encode())
            probe=self.connect();probe.sendall((json.dumps(self.frame('service-status'))+'\n').encode())
        finally:
            began=time.monotonic();os.kill(service.pid,signal.SIGCONT)
        refused=self.receive(overflow);overflow.close()
        status=self.receive(status_client);status_client.close()
        state=self.receive(probe)['result'];probe.close()
        os.kill(pid,signal.SIGCONT)
        self.assertLess(time.monotonic()-began,.5)
        self.assertEqual(refused['error']['code'],'service-busy')
        self.assertEqual(refused['error']['diagnostic']['reason'],'waiting-capacity')
        self.assertEqual(state['max_waiting_requests'],4);self.assertEqual(state['max_query_workers'],2)
        self.assertEqual(state['waiting_requests'],4);self.assertEqual(state['query_workers'],1)
        self.assertEqual(status['error']['code'],'service-busy')
        results=[self.receive(first),*(self.receive(client) for client in queued)]
        final_state=self.raw('service-status')['result']
        self.assertEqual(final_state['waiting_requests'],0)
        self.assertEqual(final_state['query_workers'],0)
        rows=final_state['telemetry']['request_metrics']['recent']
        expected=[hashlib.sha256(f'serial-{i}'.encode()).hexdigest() for i in range(5)]
        decisions=[row for row in rows if row['request_id'] in expected]
        print('fifo_decisions='+json.dumps([{key:row.get(key) for key in (
            'request_id','stage','error_code','wait_ms','duration_ms','service_duration_ms')}
            for row in decisions]),flush=True)
        self.assertTrue(results[0]['ok'],results[0])
        self.assertCountEqual([row['request_id'] for row in decisions],expected)
        completed=[]
        for i,result in enumerate(results):
            self.assertEqual(result['request_id'],f'serial-{i}')
            row=next(row for row in decisions if row['request_id']==expected[i])
            if result['ok']:
                self.assertEqual(row['stage'],'execution')
                self.assertIn('return 7;',result['result']['source_context'])
                completed.append(expected[i])
            else:
                # Admission to the bounded queue is not an execution promise.
                # Slower hosts can exhaust 500 ms while earlier frames execute.
                # Such frames must be refused exactly once, without execution.
                self.assertEqual(result['error']['code'],'service-busy',result)
                diagnostic=result['error']['diagnostic']
                self.assertEqual(diagnostic['reason'],'project-executing')
                self.assertFalse(diagnostic['execution_started'])
                self.assertEqual(diagnostic['execution_wait_limit_ms'],500)
                self.assertEqual(row['stage'],'admission')
                self.assertEqual(row['error_code'],'service-busy')
                self.assertGreaterEqual(row['wait_ms'],500)
        executed=[row['request_id'] for row in decisions if row['stage']=='execution']
        self.assertEqual(executed,completed)

    def test_cancelled_waiter_releases_only_its_queue_slot(self):
        self.start();pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='active-peer'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        cancelled=self.connect();cancelled.sendall((json.dumps(self.frame('query',query='readLimit',request_id='cancelled-peer'))+'\n').encode())
        self.wait_service_state(lambda state:state['waiting_requests']==1)
        cancelled.close();self.wait_service_state(lambda state:state['waiting_requests']==0)
        self.assertEqual(self.raw('service-status')['result']['query_workers'],1)
        replacement=self.connect();replacement.sendall((json.dumps(self.frame('query',query='readLimit',request_id='replacement-peer'))+'\n').encode())
        self.wait_service_state(lambda state:state['waiting_requests']==1)
        os.kill(pid,signal.SIGCONT)
        active_result=self.receive(first);replacement_result=self.receive(replacement)
        self.assertTrue(active_result['ok'],active_result)
        self.assertTrue(replacement_result['ok'],replacement_result)
        rows=self.raw('service-status')['result']['telemetry']['request_metrics']['recent']
        cancelled=next(row for row in rows if row['request_id']==hashlib.sha256(b'cancelled-peer').hexdigest())
        self.assertEqual(cancelled['stage'],'admission');self.assertEqual(cancelled['error_code'],'client-disconnected')

    def test_active_peer_disconnect_does_not_cancel_waiting_request(self):
        self.start();self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='disconnecting'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        queued=self.connect();queued.sendall((json.dumps(self.frame('query',query='readLimit',request_id='surviving'))+'\n').encode())
        self.wait_service_state(lambda state:state['waiting_requests']==1)
        first.close();response=self.receive(queued)
        # A stopped worker may need forced termination; the original bounded
        # wait may then expire, but another caller's cancellation is not ours.
        if not response['ok']:self.assertEqual(response['error']['code'],'project-updating',response)
        self.wait_service_state(lambda state:state['waiting_requests']==0 and state['query_workers']==0)
        self.assertTrue(self.raw('query',query='readLimit')['ok'])

    def test_inflight_query_retains_deadline_when_publication_retires_its_reader(self):
        self.start()
        head = self.raw('query', query='readLimit')['result']['snapshot_id']
        self.hold_reader()
        with self.connect() as client:
            request = 'lost-reader-on-publish'
            client.sendall((json.dumps(self.frame('query', query='Where is parcelCount defined in parcels.ts?',
                request_id=request, readiness_wait_ms=20000)) + '\n').encode())
            self.wait_service_state(lambda state: state['query_workers'] == 1)
            (self.root / 'parcels.ts').write_text('export function parcelCount() { return 42; }\n')
            client.settimeout(25)
            reply = self.receive(client)
        self.assertTrue(reply['ok'], reply.get('error'))
        self.assertNotEqual(reply['result']['snapshot_id'], head)
        self.assertIn('return 42;', reply['result']['source_context'])
        recent = self.raw('service-status')['result']['telemetry']['request_metrics']['recent']
        metrics = [row for row in recent if row['request_id'] == hashlib.sha256(request.encode()).hexdigest()]
        self.assertEqual(len(metrics), 1)
        self.assertEqual(metrics[0]['error_code'], '')

    def test_queued_read_never_bypasses_snapshot_freshness(self):
        self.start();snapshot=self.raw('query',query='readLimit')['result']['snapshot_id']
        pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='before-edit'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        queued=self.connect();queued.sendall((json.dumps(self.frame('read',path='limits.js',snapshot=snapshot,request_id='after-edit'))+'\n').encode())
        self.wait_service_state(lambda state:state['waiting_requests']==1)
        (self.root/'limits.js').write_text('export function readLimit() { return 8; }\n')
        try:os.kill(pid,signal.SIGCONT)
        except ProcessLookupError:pass
        response=self.receive(queued)
        self.assertFalse(response['ok'],response)
        self.assertNotIn('return 7;',json.dumps(response))
        self.assertNotIn('result', response)
        self.assertEqual(response['error']['code'], 'source-snapshot-mismatch')
        current = self.raw('query', query='readLimit')
        self.assertTrue(current['ok'], current)
        self.assertNotEqual(current['result']['snapshot_id'], snapshot)
        self.assertIn('return 8;', current['result']['source_context'])

    def test_slow_input_and_saturation_are_bounded(self):
        child = self.start()
        slow = self.connect()
        slow.sendall(b'{')
        self.assertTrue(self.raw('service-status')['ok'])
        time.sleep(2.2)
        self.assertEqual(slow.recv(1), b'')
        # Queue a complete batch while the supervisor is paused, so worker
        # admission is deterministic rather than relying on corpus duration.
        child.send_signal(signal.SIGSTOP)
        clients = [self.connect() for _ in range(6)]
        for client in clients:
            client.sendall((json.dumps(self.frame('query', query='readLimit')) + '\n').encode())
        child.send_signal(signal.SIGCONT)
        with ThreadPoolExecutor(max_workers=6) as pool:
            results = list(pool.map(self.receive, clients))
        self.assertTrue(all(r.get('ok') or r.get('error',{}).get('code')=='service-busy' for r in results),results)
        self.assertGreaterEqual(sum(r.get('ok',False) for r in results),1)
        deadline = time.monotonic() + 5
        while self.raw('service-status')['result']['query_workers'] and time.monotonic() < deadline:
            time.sleep(0.03)
        self.assertEqual(self.raw('service-status')['result']['query_workers'], 0)
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])

    def history(self, predicate=lambda h: h.get('status') == 'ready'):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            result = self.raw('service-status')['result']['telemetry']['history']
            if predicate(result):
                return result
            time.sleep(0.05)
        self.fail('history condition not reached: ' + json.dumps(result))

    def test_history_restart_privacy_retention_and_schema_refusal(self):
        child = self.start()
        self.run_ce('query', 'readLimit PRIVATE-QUERY-MARKER', '--service')
        first = self.history(lambda h: h.get('status') == 'ready' and h.get('projects'))
        self.assertEqual(first['projects'][0]['requests'], 1)
        self.assertTrue(first['minute_timeline'])
        self.assertLessEqual(len(first['minute_timeline']), 61)
        self.assertTrue(all(len(row) == 11 for row in first['minute_timeline']))
        self.assertEqual(sum(row[1] for row in first['minute_timeline']), 1)
        self.assertEqual(first['dropped_current_run'], 0)
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        path = self.endpoint.parent / 'history/telemetry.sqlite'
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        self.assertLess(path.stat().st_size, 32 * 1024 * 1024)
        self.assertNotIn(b'PRIVATE-QUERY-MARKER', path.read_bytes())
        self.assertNotIn(str(self.root).encode(), path.read_bytes())
        with closing(sqlite3.connect(path)) as db, db:
            db.execute("INSERT INTO events(run,at_ms,kind) VALUES('old',1,'sample')")
            db.executemany("INSERT INTO events(run,at_ms,kind) VALUES('cap',?,'sample')",
                           [(int(time.time() * 1000),)] * 20001)
        child = self.start()
        retained = self.history()
        self.assertLessEqual(retained['rows'], 20000)
        self.assertGreater(retained['pruned_current_run'], 0)
        self.assertEqual(retained['projects'][0]['requests'], 1)
        self.assertEqual(retained['row_limits']['sample'], 3000)
        self.assertEqual(retained['row_limits']['refresh_success'], 1000)
        self.assertEqual(retained['row_limits']['refresh_error'], 1000)
        self.assertLessEqual(len(retained['timeline']), 169)
        self.run_ce('query', 'readLimit', '--service')
        self.history(lambda h: h.get('status') == 'ready' and h.get('projects'))
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        child = self.start()
        restored = self.history()
        self.assertEqual(restored['projects'][0]['requests'], 2)
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        with closing(sqlite3.connect(path)) as db, db:
            db.execute('PRAGMA user_version=999')
        original = path.read_bytes()
        self.start()
        rejected = self.history(lambda h: h.get('status') == 'unavailable')
        self.assertEqual(rejected['error_code'], 'history-schema-unsupported')
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])
        self.assertEqual(path.read_bytes(), original)

    def test_project_charts_keep_sparse_searches_across_restarts(self):
        child = self.start()
        self.history()
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        now = int(time.time() * 1000)
        project = hashlib.sha256(str(self.root).encode()).hexdigest()
        other = hashlib.sha256(b'busy').hexdigest()
        with closing(sqlite3.connect(self.endpoint.parent / 'history/telemetry.sqlite')) as db, db:
            db.executemany("INSERT INTO events(run,at_ms,kind,project,method,purpose,service_duration,outcome) "
                           "VALUES('previous',?,'request',?,?,?,?,?)", [
                (now - 8 * 86400000, project, 'query', 'unclassified', 888, 'response-ready'),
                (now - 6 * 86400000, project, 'query', 'unclassified', 20, 'response-ready'),
                (now - 3 * 86400000, project, 'query', 'unclassified', None, 'unobserved'),
                (now - 3600000, project, 'query', 'unclassified', 80, 'response-error'),
                (now - 60000, project, 'query', 'diagnostic', 1900, 'response-ready'),
                (now - 30000, project, 'read', 'unclassified', 777, 'response-ready'),
                (now + 86400000, project, 'query', 'unclassified', 999, 'response-ready'),
                *((now - 1000, other, 'query', 'unclassified', i, 'response-ready') for i in range(100))])
            db.executemany("INSERT INTO events(run,at_ms,kind,project,method,service_duration,outcome) "
                           "VALUES('previous',?,'request',?,'query',?,'response-ready')",
                           [(now - i * 60000, hashlib.sha256(str(n).encode()).hexdigest(), 23.123456789 + i)
                            for n in range(14) for i in range(24)])
        self.start()
        history = self.history()
        self.assertNotIn('project_searches', history)
        overview = self.raw('service-status', status_projection='retained-charts')
        self.assertNotIn('project_searches', overview['result']['telemetry']['history'])

        def chart_rows():
            detail = self.raw('service-status', status_projection='project-charts')['result']
            self.assertLessEqual(len(json.dumps(detail, separators=(',', ':')).encode()), 60 * 1024)
            self.assertNotIn(str(self.root), json.dumps(detail))
            history = detail['telemetry']['history']
            self.assertFalse(history['project_searches_truncated'])
            return {row['id']: row for row in history['project_searches']}

        projects = chart_rows()
        self.assertEqual(len(projects), 16)
        self.assertEqual(projects[project], {'id': project, 'searches': 3, 'errors': 1, 'diagnostic': 1,
            'mean_ms': 50, 'recent': [[now - 6 * 86400000, 20, False], [now - 3 * 86400000, None, False],
                                      [now - 3600000, 80, True]]})
        self.assertEqual(projects[other]['searches'], 100)
        self.assertEqual([point[1] for point in projects[other]['recent']], list(range(76, 100)))
        self.assertEqual(self.raw('status', status_projection='project-charts')['error']['code'], 'service-request-invalid')
        self.run_ce('query', 'readLimit', '--service')
        self.history(lambda h: any(row['id'] == project and row['requests'] == 6 for row in h.get('projects', [])))
        self.assertEqual(chart_rows()[project]['searches'], 4)

    def test_large_history_status_is_drained_and_stop_ack_stays_small(self):
        for i in range(3):
            root = self.base / (f'other-{i}-' + 'long-name-' * 20)
            root.mkdir()
            (root / 'limits.js').write_text('export function readLimit() { return 7; }\n')
            (root / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
            self.init(root=root)
            self.roots.append(root)
        child = self.start()
        self.history()
        self.run_ce('service-stop')
        child.communicate(timeout=15)
        now = int(time.time() * 1000)
        with closing(sqlite3.connect(self.endpoint.parent / 'history/telemetry.sqlite')) as db, db:
            db.executemany("INSERT INTO events(run,at_ms,kind,rss,workers) VALUES(?,?,'sample',123456789,2)",
                           [('r' * 64, now - i * 3600000) for i in range(168)] +
                           [('r' * 64, now - i * 60000) for i in range(60)])
            db.executemany("INSERT INTO events(run,at_ms,kind,project,method,purpose,reader_state,outcome,duration,service_duration,"
                           "admission,documents,source,source_collection,final_verification) "
                           "VALUES('cohort',?,'request',?,'query',?,?,'response-ready',10.123456789012345,20.123456789012345,"
                           "1.123456789012345,2.123456789012345,3.123456789012345,4.123456789012345,5.123456789012345)",
                           [(now, hashlib.sha256(str(i).encode()).hexdigest(), purpose, reader)
                            for i in range(16) for purpose in ('diagnostic', 'unclassified') for reader in ('cold', 'warm')])
        child = self.start()
        self.history(lambda h: len(h.get('timeline', [])) >= 167 and len(h.get('minute_timeline', [])) >= 59)
        self.assertTrue(self.run_ce('service-status')['ok'])
        bounded = self.history(lambda h: h.get('request_cohorts_truncated') is True)
        self.assertEqual(len(bounded['request_cohorts']), 48)
        for _ in range(64):
            self.run_ce('query', 'readLimit', '--service')
        status = self.run_ce('service-status')
        self.assertLessEqual(len(json.dumps(status, separators=(',', ':')).encode()) + 1, 65536)
        telemetry = status['telemetry']
        self.assertTrue(telemetry['projection']['truncated'])
        self.assertGreater(telemetry['projection']['omitted_rows']['/request_metrics/recent'], 0)
        self.assertEqual(telemetry['request_metrics']['responses_ready'], 64)
        self.assertEqual(len(telemetry['project_states']), 4)
        self.assertGreaterEqual(len(telemetry['history']['timeline']), 167)
        omitted = telemetry['projection']['omitted_rows'].get('/history/request_cohorts', 0)
        self.assertEqual(len(telemetry['history']['request_cohorts']) + omitted, 48)
        if omitted:
            self.assertTrue(telemetry['history']['request_cohorts_truncated'])
        self.assertGreater(len(telemetry['samples']), 0)
        self.assertGreaterEqual(len(telemetry['request_metrics']['recent']), 16)
        charts_reply = self.raw('service-status', status_projection='retained-charts')
        self.assertTrue(charts_reply['ok'], charts_reply)
        charts = charts_reply['result']
        self.assertEqual(charts['instance_id'], status['instance_id'])
        self.assertLessEqual(len(json.dumps(charts, separators=(',', ':')).encode()), 60 * 1024)
        self.assertNotIn('projects', charts)
        self.assertFalse(charts['telemetry']['projection']['truncated'])
        retained = charts['telemetry']['history']
        self.assertGreaterEqual(len(retained['timeline']), 167)
        self.assertGreaterEqual(len(retained['minute_timeline']), 59)
        refused = self.raw('status', status_projection='retained-charts')
        self.assertEqual(refused['error']['code'], 'service-request-invalid')
        with self.connect() as client:
            client.sendall((json.dumps(self.frame('service-status')) + '\n').encode())
            # Expose partial writes instead of continuously emptying the receive queue.
            time.sleep(.15)
            response = self.receive(client)
        self.assertGreater(len(json.dumps(response)), 16000)
        response = self.raw('service-stop')
        self.assertTrue(response['result']['stop_requested'])
        self.assertNotIn('telemetry', response['result'])
        self.assertLess(len(json.dumps(response)), 8192)
        output, _ = child.communicate(timeout=15)
        self.assertEqual(json.loads(output)['undelivered_stop_replies'], 0)
        self.assertEqual(child.returncode, 0)
        with closing(sqlite3.connect(self.endpoint.parent / 'history/telemetry.sqlite')) as db, db:
            self.assertEqual(db.execute("SELECT count(*) FROM events WHERE run='cohort'").fetchone()[0], 64)
            self.assertEqual(db.execute("SELECT count(*) FROM events WHERE kind='request' AND run!='cohort'").fetchone()[0], 64)
        child = self.start()
        self.history(lambda h: len(h.get('timeline', [])) >= 167)
        with self.connect() as client:
            client.sendall((json.dumps(self.frame('service-stop')) + '\n').encode())
            output, _ = child.communicate(timeout=5)
        self.assertEqual(child.returncode, 0, 'non-reading caller held shutdown open')
        self.assertEqual(json.loads(output)['undelivered_stop_replies'], 0)

    def test_history_symlink_does_not_block_queries(self):
        self.endpoint.parent.mkdir(mode=0o700, exist_ok=True)
        target = self.base / 'foreign'
        target.mkdir(mode=0o700)
        (self.endpoint.parent / 'history').symlink_to(target)
        self.start()
        self.history(lambda h: h.get('status') == 'unavailable')
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])
        self.assertEqual(list(target.iterdir()), [])

    def test_duplicate_restart_and_no_silent_fallback(self):
        child = self.start()
        duplicate = subprocess.run([str(fixtures.TOOL), 'serve', '--root', str(self.root), '--home', str(self.home)],
                                   capture_output=True, text=True, timeout=10)
        self.assertEqual(duplicate.returncode, 2)
        self.assertEqual(json.loads(duplicate.stderr)['error']['code'], 'writer-busy')
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])
        child.kill()
        child.communicate(timeout=10)
        self.assertTrue(self.endpoint.exists())
        self.run_ce('query', 'readLimit', '--service', expected=2)
        # Killing the coordinator does not synchronously release the child
        # publisher's lease. Prove the direct route respects the same fence,
        # then require its very first call after release to succeed.
        with (self.workspace() / 'observer.lock').open('rb') as lease:
            deadline = time.monotonic() + 10
            while True:
                try:
                    fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    self.assertLess(time.monotonic(), deadline, 'orphaned publisher kept the project lease')
                    time.sleep(.02)
            busy = self.run_ce('query', 'readLimit', expected=2)
            self.assertEqual(busy['error']['code'], 'project-busy')
        self.assertTrue(self.run_ce('query', 'readLimit')['ok'])
        self.start()
        self.assertTrue(self.run_ce('query', 'readLimit', '--service')['ok'])

    def test_foreign_endpoint_not_removed(self):
        directory = self.endpoint.parent
        directory.mkdir(mode=0o700)
        self.endpoint.write_text('preserve')
        self.endpoint.chmod(0o600)
        run = subprocess.run([str(fixtures.TOOL), 'serve', '--root', str(self.root), '--home', str(self.home)],
                             capture_output=True, text=True, timeout=10)
        self.assertEqual(run.returncode, 2)
        self.assertEqual(json.loads(run.stderr)['error']['code'], 'service-socket-unsafe')
        self.assertEqual(self.endpoint.read_text(), 'preserve')

    def test_endpoint_replacement_stops_without_deleting_replacement(self):
        child = self.start()
        self.endpoint.unlink()
        self.endpoint.write_text('not-our-endpoint')
        self.endpoint.chmod(0o600)
        stdout, stderr = child.communicate(timeout=10)
        self.assertEqual(child.returncode, 2, stdout + stderr)
        self.assertEqual(self.endpoint.read_text(), 'not-our-endpoint')

    def test_executable_replacement_requires_restart(self):
        tool = self.base / 'shin-ce'
        shutil.copy2(fixtures.TOOL, tool)
        # Packaged macOS builds resolve bundled crypto next to the executable.
        for library in fixtures.TOOL.parent.glob('*.dylib'):
            shutil.copy2(library, self.base/library.name)
        self.start(tool)
        replacement = self.base / 'replacement'
        shutil.copy2(fixtures.TOOL, replacement)
        replacement.replace(tool)
        result = self.raw('query', query='readLimit')
        self.assertEqual(result['error']['code'], 'service-executable-changed')
        self.assertTrue(self.raw('service-status')['ok'])


if __name__ == '__main__':
    class TimedResult(unittest.TextTestResult):
        def startTest(self,test):
            self.started=time.monotonic();super().startTest(test)
        def stopTest(self,test):
            self.stream.writeln(f'  case_seconds={time.monotonic()-self.started:.3f} {test.id()}')
            super().stopTest(test)
    runner=unittest.TextTestRunner(verbosity=2,resultclass=TimedResult)
    import sys
    if '--group' in sys.argv:
        at=sys.argv.index('--group');group=sys.argv[at+1];del sys.argv[at:at+2]
        dedicated={'refresh-deadline':{'test_updating_wait_is_bounded_and_disconnect_releases_capacity'},
                   'fifo':{'test_search_admitted_while_same_project_session_is_running',
                           'test_session_refresh_preserves_active_search',
                           'test_queued_selection_keeps_original_preparation_wait',
                           'test_publication_wait_is_not_execution_contention',
                           'test_project_queue_is_fifo_bounded_and_resolves_each_frame_once',
                           'test_short_same_project_collision_waits_and_preserves_execution_capacity',
                           'test_ready_status_queues_behind_other_projects_without_extra_workers',
                           'test_cancelled_waiter_releases_only_its_queue_slot'}}
        names=set(unittest.defaultTestLoader.getTestCaseNames(LocalServiceTests))
        assert set.union(*dedicated.values()) <= names
        groups={**dedicated,'ordinary':names-set.union(*dedicated.values())}
        assert set.union(*groups.values())==names and sum(map(len,groups.values()))==len(names)
        assert group in groups and len(sys.argv)==1
        result=runner.run(unittest.TestSuite(LocalServiceTests(name) for name in sorted(groups[group])))
        sys.exit(not result.wasSuccessful())
    unittest.main(testRunner=runner)
