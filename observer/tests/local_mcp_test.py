#!/usr/bin/env python3
"""Protocol-to-service native tests, with no model inference or Python SDK."""
import json
import argparse
import fcntl
import hashlib
import os
from pathlib import Path
import select
import signal
import socket
import sqlite3
import subprocess
import sys
import time
import threading
import shutil
import unittest
from contextlib import closing

MCP = Path(sys.argv.pop(1)).resolve()
import local_service_test as service
from integration_test import Fixture


class McpTests(unittest.TestCase):
    setUp = service.LocalServiceTests.setUp
    init = service.LocalServiceTests.init
    run_ce = service.LocalServiceTests.run_ce
    start = service.LocalServiceTests.start
    raw = service.LocalServiceTests.raw
    frame = service.LocalServiceTests.frame
    connect = service.LocalServiceTests.connect
    receive = service.LocalServiceTests.receive
    hold_reader = service.LocalServiceTests.hold_reader
    wait_service_state = service.LocalServiceTests.wait_service_state
    workspace = service.LocalServiceTests.workspace

    def activity_rows(self):
        path = self.home / 'mcp-history/telemetry.sqlite'
        with closing(sqlite3.connect(f'file:{path}?mode=ro', uri=True, timeout=1)) as db:
            db.execute('PRAGMA query_only=ON')
            db.row_factory = sqlite3.Row
            return [dict(row) for row in db.execute('SELECT * FROM calls ORDER BY at_ms,call_id')]

    def finish_adapter(self, child):
        child.stdin.close()
        child.stdin = None
        child.communicate(timeout=5)
        self.assertEqual(child.returncode, 0)

    def test_activity_survives_offline_calls_restart_and_service_start(self):
        self.endpoint.parent.mkdir(mode=0o700)
        second = self.base / 'other'
        second.mkdir()
        (second / 'limits.js').write_text('export function readLimit() { return 8; }\n')
        self.init(root=second)
        child = self.adapter(roots=[self.root, second])
        catalog = self.tool(child, 'shin_projects', {})
        project = next(p['project'] for p in catalog['projects'] if p['root'] == str(self.root))
        self.assertTrue(self.tool(child, 'shin_help', {})['ok'])
        self.assertIn('error', self.rpc(child, 'tools/call', {'name': 'private-unknown-tool-name', 'arguments': {}}))
        invalid = self.tool(child, 'shin_query', {'project': project, 'query': 'private-query-marker', 'root': '/private-marker'})
        self.assertEqual(invalid['error']['code'], 'invalid-arguments')
        offline = self.tool(child, 'shin_query', {'project': project, 'query': 'private-query-marker', 'session_id': 'private-session-marker'})
        self.assertEqual(offline['error']['code'], 'service-unavailable')
        self.finish_adapter(child)
        rows = self.activity_rows()
        self.assertEqual(len(rows), 5)
        self.assertEqual(sorted(r['outcome'] for r in rows), ['rpc-error', 'success', 'success', 'tool-error', 'tool-error'])
        self.assertTrue(all(r['write_state'] == 'written' for r in rows))
        self.assertEqual(next(r for r in rows if r['method'] == 'projects')['project_id'], '')
        before_ids = {r['call_id'] for r in rows}
        path = self.home / 'mcp-history/telemetry.sqlite'
        raw = path.read_bytes()
        for private in ['private-query-marker', 'private-session-marker', 'private-unknown-tool-name', '/private-marker', str(self.root)]:
            self.assertNotIn(private.encode(), raw)
        child = self.adapter()
        self.assertTrue(self.tool(child, 'shin_help', {})['ok'])
        self.start()
        query = self.tool(child, 'shin_query', {'query': 'readLimit', 'session_id': 'actual-test-chat', 'model_id': 'fixture-model', 'diagnostic': True})
        self.assertTrue(query['ok'])
        self.finish_adapter(child)
        rows = self.activity_rows()
        self.assertEqual(len(rows), 7)
        self.assertTrue(before_ids < {r['call_id'] for r in rows})
        linked = next(r for r in rows if r['service_request_id'] == query['request_trace']['request_id'])
        self.assertEqual(linked['model_id'], 'fixture-model')
        self.assertEqual(linked['purpose'], 'diagnostic')
        self.assertEqual(linked['project_id'], hashlib.sha256(str(self.root).encode()).hexdigest())
        deadline = time.monotonic() + 6
        while True:
            telemetry = self.raw('service-status')['result']['telemetry']
            activity = telemetry.get('mcp_activity', {})
            if activity.get('attempts') == 7:
                break
            self.assertLess(time.monotonic(), deadline, activity)
            time.sleep(.05)
        self.assertEqual(activity['calls'], {'help': 2, 'projects': 1, 'query': 3, 'unknown': 1})
        self.assertEqual(activity['client_receipt'], 'not-observed')
        self.assertEqual(activity['outcomes'], {'rpc-error': 1, 'success': 4, 'tool-error': 2})
        self.assertEqual(telemetry['request_metrics']['responses_ready'], 1)  # executions are never summed with adapter attempts
        executed = next(row for row in telemetry['request_metrics']['recent'] if row['method'] == 'query')
        self.assertEqual(executed['request_id'], linked['service_request_id'])

    def test_file_read_versions_survive_generations_without_counting_probes_or_refusals(self):
        self.start()
        child = self.adapter()
        identity = {'session_id': 'read-version-test-chat'}
        query = self.tool(child, 'shin_query', {'query': 'readLimit', **identity})
        def read(snapshot, **extra):
            return self.tool(child, 'shin_read', {'path': 'limits.js', 'snapshot': snapshot, **identity, **extra})
        first = read(query['snapshot_id'])
        self.assertTrue(first['ok'], first)
        version = first['work_performed']['read_identity']
        self.assertEqual(read(query['snapshot_id'])['work_performed']['read_identity'], version)
        self.assertTrue(read(query['snapshot_id'], diagnostic=True)['ok'])
        self.assertFalse(read('fnv1a64:0000000000000000')['ok'])
        (self.root/'README.md').write_text('# Updated documentation\nreadLimit remains unchanged.\n')
        self.wait_service_state(lambda s: any(p['snapshot_id'] != query['snapshot_id'] for p in s['qualified_projects']))
        changed = self.tool(child, 'shin_query', {'query': 'readLimit', **identity})
        self.assertNotEqual(changed['snapshot_id'], query['snapshot_id'])
        self.assertEqual(read(changed['snapshot_id'])['work_performed']['read_identity'], version)
        (self.root/'limits.js').write_text('export function readLimit() { return 8; }\n')
        self.wait_service_state(lambda s: any(p['snapshot_id'] != changed['snapshot_id'] for p in s['qualified_projects']))
        latest = self.tool(child, 'shin_query', {'query': 'readLimit', **identity})
        newer = read(latest['snapshot_id'])['work_performed']['read_identity']
        self.assertEqual(newer['file_id'], version['file_id'])
        self.assertNotEqual(newer['version_id'], version['version_id'])
        self.finish_adapter(child)
        rows = self.activity_rows()
        self.assertEqual(sum(bool(r['read_file_id']) for r in rows), 5)  # Includes one explicitly labelled probe.
        for row in rows:
            if row['method'] != 'read' or row['outcome'] != 'success':
                self.assertEqual(row['read_file_id'], '')
        state = self.wait_service_state(lambda s: any(r.get('analysis',{}).get('reads',{}).get('reads') == 4
            for r in s['telemetry'].get('mcp_activity',{}).get('session_rows',[])))
        analysis = state['telemetry']['mcp_activity']['session_rows'][0]['analysis']
        self.assertEqual(analysis['reads']['same_version_repeats'], 2)
        self.assertEqual(analysis['reads']['additional_versions'], 1)
        self.assertEqual(analysis['reads']['unknown_reads'], 0)
        self.assertEqual(analysis['episodes'], [])  # No host task/compaction markers in this fixture.
        raw = (self.home/'mcp-history/telemetry.sqlite').read_bytes()
        for private in (str(self.root), 'limits.js', 'return 7', 'read-version-test-chat'):
            self.assertNotIn(private.encode(), raw)

    def test_activity_journal_serializes_multiple_adapter_writers(self):
        left, right = self.adapter(), self.adapter()
        failures = []
        def work(child):
            try:
                for _ in range(8):
                    self.assertTrue(self.tool(child, 'shin_help', {})['ok'])
                self.finish_adapter(child)
            except Exception as exc:
                failures.append(exc)
        threads = [threading.Thread(target=work, args=(child,)) for child in (left, right)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=8)
            self.assertFalse(thread.is_alive())
        self.assertFalse(failures, failures)
        rows = self.activity_rows()
        self.assertEqual(len(rows), 16)
        self.assertEqual(len({r['call_id'] for r in rows}), 16)
        self.assertTrue(all(r['outcome'] == 'success' and r['write_state'] == 'written' for r in rows))

    def test_unsafe_activity_history_does_not_block_project_access(self):
        directory = self.home / 'mcp-history'
        directory.mkdir(mode=0o700)
        preserved = self.base / 'preserved-data'
        preserved.write_bytes(b'protected-fixture')
        (directory / 'telemetry.sqlite').symlink_to(preserved)
        self.start()
        child = self.adapter()
        self.assertTrue(self.tool(child, 'shin_help', {})['ok'])
        query = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(query['ok'])
        self.assertIn('return 7', query['source_context'])
        self.finish_adapter(child)
        state = self.raw('service-status')['result']['telemetry']
        self.assertEqual(state['mcp_activity']['status'], 'unavailable')
        self.assertEqual(state['mcp_activity']['error_code'], 'mcp-history-unsafe')
        self.assertEqual(preserved.read_bytes(), b'protected-fixture')
        self.assertTrue((directory / 'telemetry.sqlite').is_symlink())

    def test_version_refusal_survives_cross_version_error_envelope(self):
        listener = self.delayed_service()
        child = self.adapter()
        cases = [({}, 'service-version-mismatch'), ({'request_id': 'foreign'}, 'service-response-invalid'),
                 ({'ok': True, 'result': {'ok': True}}, 'service-response-invalid'),
                 ({'error': {'code': 'service-version-mismatch', 'message': 5}}, 'service-response-invalid'),
                 ({'error': {'code': 'service-unavailable', 'message': 'test'}}, 'service-response-invalid')]
        for change, expected in cases:
            request_id, connection = self.pending_query(child, listener)
            with connection:
                response = {'schema_version': 'shin.local-rpc.v1', 'request_id': child.last_service_request['request_id'],
                    'observer_version': '2.0.5-dev.999', 'core_version': self.identity['core_version'],
                    'ok': False, 'error': {'code': 'service-version-mismatch', 'message': 'test'}}
                response.update(change)
                connection.sendall((json.dumps(response) + '\n').encode())
            result = json.loads(self.response(child, request_id)['result']['content'][0]['text'])
            self.assertEqual(result['error']['code'], expected)
            if expected == 'service-version-mismatch':
                self.assertIn('2.0.5-dev.999', result['error']['message'])
                self.assertIn(self.identity['version'], result['error']['message'])
                self.assertEqual(result['recovery']['next_action'], 'reconnect-client-with-current-kit')

    def test_timeout_query_offer_requires_a_service_waiting_slot(self):
        listener = self.delayed_service()
        child = self.adapter()
        for code in ('refresh-timeout', 'source-discovery-timeout', 'resident-preparation-timeout', 'source-cache-busy'):
            with self.subTest(code=code):
                self.check_timeout_query_offer(listener, child, code)

    def check_timeout_query_offer(self, listener, child, code):
        admission = dict(schema_version='shin.local-service-admission.v1', reason='waiting-for-qualification',
                         context_qualified=False, execution_started=False, query_workers=0, max_query_workers=2,
                         waiting_requests=0, max_waiting_requests=4, wait_limit_ms=5000, execution_wait_limit_ms=500)
        for method, detail, offered in [('status', admission, True), ('status', None, False),
                                        ('status', dict(admission, waiting_requests=4), False),
                                        ('query', admission, False)]:
            request_id, connection = self.pending_query(child, listener, method)
            with connection:
                error = dict(code=code, message='Verification timed out.')
                if detail is not None:
                    error['diagnostic'] = detail
                response = dict(schema_version='shin.local-rpc.v1', request_id=child.last_service_request['request_id'],
                                observer_version=self.identity['version'], core_version=self.identity['core_version'],
                                ok=False, error=error)
                connection.sendall((json.dumps(response) + '\n').encode())
            reply = self.response(child, request_id)['result']
            result = json.loads(reply['content'][0]['text'])
            self.assertEqual(result['ok'], offered, result)
            self.assertEqual(result.get('query_available', False), offered)
            for key in ('snapshot_id', 'source_context', 'mcp_snapshot'):
                self.assertNotIn(key, result)
            if offered:
                self.assertEqual(result['reason_code'], code)
                self.assertEqual('timed out' in result['message'], code != 'source-cache-busy')
                self.assertEqual(result['state'], 'preparing')
                self.assertFalse(result['retrieval_ready'] or result['local_ready'])
                self.assertEqual(result['next_action'], 'shin_query')
                self.assertEqual(result['recovery']['retry_after_ms'], 0)
            else:
                self.assertEqual(result['error']['code'], code)
                self.assertGreater(result['recovery']['retry_after_ms'], 0)

    def test_status_probe_does_not_wait_for_cold_reader(self):
        import fcntl
        self.start()
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            deadline = time.monotonic() + 5
            while self.raw('service-status')['result']['qualified_projects']:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            child = self.adapter()
            started = time.monotonic()
            status = self.tool(child, 'shin_status', {}, timeout=2)
            elapsed = time.monotonic() - started
            self.assertTrue(status['ok'], status)
            self.assertEqual(status['state'], 'preparing')
            self.assertFalse(status['local_ready'])
            self.assertFalse(status['retrieval_ready'])
            self.assertTrue(status['query_available'])
            self.assertEqual(status['project_state'], 'refreshing')
            self.assertEqual(status['reader_state'], 'waiting-for-qualification')
            self.assertEqual(status['recovery']['diagnostic']['reason'], 'waiting-for-qualification')
            self.assertEqual(status['next_action'], 'shin_query')
            for field in ['error', 'snapshot_id', 'mcp_snapshot', 'source_context']:
                self.assertNotIn(field, status)
            self.assertEqual(status['recovery']['kind'], 'transient')
            self.assertEqual(status['recovery']['next_action'], 'query-once-with-bounded-readiness-wait')
            self.assertEqual(status['recovery']['retry_after_ms'], 0)
            self.assertLess(elapsed, 1)
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)
            metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
            self.assertEqual(metrics['readiness_pending'], 1)
            self.assertEqual(metrics['rpc_admission_rejections'], 0)
            self.assertEqual(metrics['response_errors'], 0)
            history = service.LocalServiceTests.history(self, lambda h: h.get('readiness_pending') == 1)
            self.assertEqual(history['admission_rejections'], 0)
            invalid = self.raw('query', query='readLimit', wait_for_ready=False)
            self.assertEqual(invalid['error']['code'], 'service-request-invalid')
        query = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(query['ok'])
        self.assertIn('return 73', query['source_context'])
        self.finish_adapter(child)
        rows = self.activity_rows()
        self.assertEqual(len(rows), 2)
        self.assertEqual(next(r for r in rows if r['method'] == 'status')['error_code'], '')

    def test_qualified_project_status_distinguishes_reader_warmup(self):
        # Evict a qualified reader through the real bounded resident cache.
        secret = 'sk-' + 'Q7x9' * 16
        excluded = self.root / 'unsafe.js'
        excluded.write_text('export const token = "' + secret + '";\n')
        others = []
        for i in range(5):
            root = self.base / f'other-warmup-{i}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {20+i}; }}\n')
            self.init(root=root); self.roots.append(root); others.append(root)
        self.start(ready=False)
        self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots), timeout=10)
        initial = self.raw('query', query='readLimit')['result']
        self.assertNotIn('source_coverage', initial)
        for root in others:
            self.assertTrue(self.raw('query', query='readLimit', root=root)['ok'])
        state = self.raw('service-status')['result']
        self.assertIn(str(self.root), [p['root'] for p in state['qualified_projects']])
        self.assertNotIn(str(self.root), [p['root'] for p in state['resident_projects']])
        def project_row(state):
            return next((p for p in state['telemetry']['project_states'] if p['root'] == str(self.root)), {})

        # A new generation must keep source text out of status without a resident reader.
        excluded.write_text(excluded.read_text() + '// New generation\n')
        state = self.wait_service_state(lambda s: any(
            p['root'] == str(self.root) and p['snapshot_id'] != initial['snapshot_id']
            for p in s['qualified_projects']) and project_row(s).get('query_phase') == 'standby', timeout=12)
        coverage = project_row(state).get('source_coverage')
        self.assertIsNone(coverage)
        self.assertNotIn(secret, json.dumps(state))
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        child = self.adapter()
        # Hold all five useful slots. A status probe must leave their PIDs
        # intact. A subsequent useful query is allowed to reuse a slot.
        for root in others:
            self.assertTrue(self.raw('query', query='readLimit', root=root)['ok'])
        before = self.raw('service-status')['result']
        standby = self.tool(child, 'shin_status', {}, timeout=2)
        self.assertTrue(standby['ok'] and standby['query_available'], standby)
        self.assertFalse(standby['local_ready'] or standby['retrieval_ready'])
        self.assertEqual(standby['reader_state'], 'standby')
        self.assertEqual(standby['project_state'], 'qualified')
        self.assertEqual(standby['recovery']['diagnostic']['reason'], 'reader-standby')
        self.assertNotIn('snapshot_id', standby)
        self.assertNotIn('source_context', standby)
        self.assertEqual(standby['next_action'], 'shin_query')
        after = self.raw('service-status')['result']
        self.assertEqual({r['pid'] for r in before['resident_projects']}, {r['pid'] for r in after['resident_projects']})
        self.assertEqual(before['resident_evictions'], after['resident_evictions'])
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            request_id = self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': {'query': 'readLimit'}})
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            status = self.tool(child, 'shin_status', {}, timeout=2)
            self.assertTrue(status['ok'], status)
            self.assertEqual(status['state'], 'preparing')
            self.assertEqual(status['project_state'], 'qualified')
            self.assertEqual(status['reader_state'], 'warming')
            self.assertEqual(status['recovery']['diagnostic']['reason'], 'reader-preparing')
            self.assertTrue(status['query_available'])
            self.assertFalse(status['retrieval_ready'])
            self.assertEqual(status['next_action'], 'shin_query')
            self.assertNotIn('error', status)
            self.assertNotIn('snapshot_id', status)
        response = self.response(child, request_id, timeout=20)['result']
        self.assertFalse(response['isError'], response)
        result = json.loads(response['content'][0]['text'])
        self.assertTrue(result['ok'], result)
        self.assertTrue(result['local_ready'])
        self.assertIn('return 7;', json.dumps(result))
        self.assertNotIn('source_coverage', result)

        excluded.write_text('export const exampleCount = 3;\n')
        state = self.wait_service_state(lambda s: any(
            p['root'] == str(self.root) and p['snapshot_id'] != result['snapshot_id']
            for p in s['qualified_projects']), timeout=12)
        self.assertNotIn('source_coverage', project_row(state))

    def test_query_waits_in_one_call_with_progress_and_fresh_context(self):
        import fcntl
        self.start()
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        child = self.adapter()
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            self.wait_service_state(lambda s: not s['qualified_projects'])
            request_id = self.send(child, 'tools/call', {'name':'shin_query','arguments':{'query':'readLimit'},
                '_meta':{'progressToken':'readiness-progress'}})
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            # Keep publication blocked beyond the old five-second admission limit.
            time.sleep(5.5)
            status = self.tool(child, 'shin_status', {}, timeout=2)
            self.assertEqual(status['state'], 'preparing')
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 1)
            progress = [n['params'] for n in child.notifications if n.get('method') == 'notifications/progress']
            self.assertGreaterEqual(len(progress), 2)
            self.assertTrue(all(p['progressToken'] == 'readiness-progress' and 'total' not in p for p in progress))
            self.assertEqual([p['progress'] for p in progress], sorted({p['progress'] for p in progress}))
            self.assertNotIn(request_id, child.responses)
        response = self.response(child, request_id, timeout=20)['result']
        self.assertFalse(response['isError'])
        result = json.loads(response['content'][0]['text'])
        self.assertTrue(result['ok'])
        self.assertIn('return 73', result['source_context'])
        self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

    def test_query_readiness_deadline_and_cancel_release_waiter(self):
        import fcntl
        self.start()
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        child = self.adapter()
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            self.wait_service_state(lambda s: not s['qualified_projects'])
            started = time.monotonic()
            result = self.tool(child, 'shin_query', {'query':'readLimit'}, timeout=25)
            self.assertGreaterEqual(time.monotonic() - started, 19.5)
            self.assertLess(time.monotonic() - started, 24)
            self.assertEqual(result['error']['code'], 'project-updating')
            self.assertEqual(result['error']['diagnostic']['wait_limit_ms'], 20000)
            self.assertFalse(result['error']['diagnostic']['execution_started'])
            waits = result['error']['diagnostic']['admission_wait_ms']
            self.assertEqual(result['recovery']['diagnostic']['admission_wait_ms'], waits)
            self.assertGreater(sum(waits.values()), 0)
            self.assertNotIn('source_check', waits)
            self.assertNotIn('snapshot_id', result)
            self.assertNotIn('source_context', result)
            request_id = self.send(child, 'tools/call', {'name':'shin_query','arguments':{'query':'readLimit'}})
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            self.notify_cancel(child, request_id)
            cancelled = json.loads(self.response(child, request_id, timeout=2)['result']['content'][0]['text'])
            self.assertEqual(cancelled['error']['code'], 'service-request-cancelled')
            self.wait_service_state(lambda s: s['waiting_requests'] == 0)

    def adapter(self, root=None, roots=None, executable=MCP, config=None, client='command-code',
                protocol_version='2025-11-25', probe_discovery=False, close_stderr=False):
        argv = [str(executable), '--home', str(self.home)]
        if config:
            argv += ['--client-config',str(config),'--client-format',client]
        for selected in roots or [root or self.root]:
            argv += ['--root', str(selected)]
        if close_stderr:
            argv = ['/bin/sh', '-c', 'exec 2>&-; exec "$@"', 'launcher', *argv]
        child = subprocess.Popen(argv,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            env={**os.environ, 'PATH': '', 'LC_ALL': 'C'})
        child.sequence = 0
        child.pending = b''
        child.responses = {}
        child.notifications = []
        def cleanup():
            if child.poll() is None:
                child.terminate()
            try:
                child.communicate(timeout=40)
            except subprocess.TimeoutExpired:
                child.kill()
                child.communicate()
                self.fail('MCP adapter did not stop')
        self.addCleanup(cleanup)
        if probe_discovery:
            discovery = self.rpc(child, 'server/discover', {})
            self.assertEqual(discovery['error']['code'], -32601, discovery)
        response = self.rpc(child, 'initialize', {'protocolVersion': protocol_version, 'capabilities': {},
            'clientInfo': {'name': 'shin-native-test', 'version': '1'}})
        self.assertEqual(response['result']['protocolVersion'], protocol_version)
        self.assertEqual(response['result']['serverInfo']['name'], 'shin')
        child.initialization = response['result']
        child.stdin.write(b'{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
        child.stdin.flush()
        return child

    def test_closed_stderr_keeps_stdio_notifications_private(self):
        child = self.adapter(close_stderr=True)
        self.assertIn('result', self.rpc(child, 'ping', {}))
        self.finish_adapter(child)

    def test_discovery_probe_falls_back_to_version_negotiated_initialize(self):
        for version in ('2024-11-05', '2025-11-25'):
            with self.subTest(version=version):
                child = self.adapter(protocol_version=version, probe_discovery=True)
                self.assertTrue(self.tool(child, 'shin_help', {})['ok'])
                self.finish_adapter(child)

    def runtime_kit(self, prefix, version=None, marker='original', version_newline='\n'):
        """A disposable code cohort, never an installed consumer kit."""
        (prefix/'bin').mkdir(parents=True)
        shutil.copytree(service.fixtures.REGISTRY, prefix/'share/shin-context/profiles')
        shutil.copy2(MCP, prefix/'bin/shin-mcp')
        shutil.copy2(service.fixtures.TOOL, prefix/'bin/shin-ce')
        for name in ('shin-mcp', 'shin-ce'):
            (prefix/'bin'/name).chmod(0o700)
        for library in MCP.parent.glob('*.dylib'):
            shutil.copy2(library, prefix/'bin'/library.name)
            (prefix/'bin'/library.name).chmod(0o600)
        for name in ('shin-observer', 'shin-context'):
            (prefix/'bin'/name).write_text(marker)
            (prefix/'bin'/name).chmod(0o600)
        for component, value in [('shin-context',self.identity['core_version']),
                                 ('shin-observer',version or self.identity['version'])]:
            folder=prefix/'share'/component
            folder.mkdir(parents=True, exist_ok=True)
            (folder/'VERSION').write_bytes((value + version_newline).encode('ascii'))
            (folder/'VERSION').chmod(0o600)
        return self.runtime_manifest(prefix,version)

    def runtime_manifest(self, prefix, version=None, protocol='shin.mcp-service.v1'):
        paths=sorted((prefix/'bin').rglob('*'))+[prefix/'share/shin-context/VERSION',prefix/'share/shin-observer/VERSION']
        value={'schema_version':protocol,'adapter_contract_sha256':self.identity['mcp_adapter_contract'],'observer_version':version or self.identity['version'],
               'core_version':self.identity['core_version'],'files':[
                   {'path':p.relative_to(prefix).as_posix(),'size':p.stat().st_size,
                    'sha256':hashlib.sha256(p.read_bytes()).hexdigest()} for p in paths if p.is_file()]}
        path=prefix/'share/shin-context/mcp-runtime.json'
        path.write_text(json.dumps(value)+'\n')
        path.chmod(0o600)
        return {'protocol':protocol,'runtime_sha256':hashlib.sha256(path.read_bytes()).hexdigest()}

    def bridge_reply(self, child, listener, expected, response_version=None, before_reply=None):
        request_id, connection=self.pending_query(child,listener)
        request=child.last_service_request
        self.assertEqual(request['mcp_runtime'],expected)
        if before_reply:before_reply()
        with connection:
            response={'schema_version':'shin.local-rpc.v1','request_id':request['request_id'],
                      'observer_version':response_version or request['observer_version'],
                      'core_version':request['core_version'],'ok':True,
                      'result':{'ok':True,'root':str(self.root),'version':request['observer_version']}}
            connection.sendall((json.dumps(response)+'\n').encode())
        return json.loads(self.response(child,request_id)['result']['content'][0]['text'])

    def test_bridge_changes_versions_without_reinitializing_stdio_and_refuses_mixed_runtime(self):
        listener=self.delayed_service()
        prefix=self.base/'kit'
        first=self.runtime_kit(prefix)
        child=self.adapter(executable=prefix/'bin/shin-mcp')
        pid=child.pid
        self.assertTrue(self.bridge_reply(child,listener,first)['ok'])
        stage=self.base/'stage'
        newer='2.0.5-dev.999'
        second=self.runtime_kit(stage,newer,'replacement')
        prefix.rename(self.base/'previous')
        stage.rename(prefix)
        self.assertEqual(self.bridge_reply(child,listener,second)['version'],newer)
        self.assertEqual(child.pid,pid)
        mixed=self.bridge_reply(child,listener,second,self.identity['version'])
        self.assertEqual(mixed['error']['code'],'service-response-invalid')
        file=prefix/'bin/shin-context'
        saved=file.read_bytes(); metadata=file.stat()
        file.write_bytes(b'x'*len(saved))
        os.utime(file,ns=(metadata.st_atime_ns,metadata.st_mtime_ns))
        denied=self.tool(child,'shin_query',{'query':'readLimit'})
        self.assertEqual(denied['error']['code'],'mcp-runtime-invalid')
        file.write_bytes(saved)
        self.assertTrue(self.bridge_reply(child,listener,second)['ok'])
        # Live manifest bytes are also fenced when the validated inventory
        # and its file identities would otherwise be unchanged.
        manifest_path=prefix/'share/shin-context/mcp-runtime.json'
        manifest_bytes=manifest_path.read_bytes()
        def reformat():
            manifest_path.write_bytes(manifest_bytes+b'\n')
        reformatted=self.bridge_reply(child,listener,second,before_reply=reformat)
        self.assertEqual(reformatted['error']['code'],'mcp-runtime-changed')
        changed_manifest={**second,'runtime_sha256':hashlib.sha256(manifest_path.read_bytes()).hexdigest()}
        self.assertTrue(self.bridge_reply(child,listener,changed_manifest)['ok'])
        # A response from the old generation must not escape an in-flight swap.
        def change():
            file.write_text('next generation')
            self.runtime_manifest(prefix,newer)
        raced=self.bridge_reply(child,listener,changed_manifest,before_reply=change)
        self.assertEqual(raced['error']['code'],'mcp-runtime-changed')
        contract_path=prefix/'share/shin-context/mcp-runtime.json'
        manifest=json.loads(contract_path.read_text());manifest['adapter_contract_sha256']='0'*64
        contract_path.write_text(json.dumps(manifest)+'\n')
        incompatible=self.tool(child,'shin_query',{'query':'readLimit'})
        self.assertEqual(incompatible['error']['code'],'mcp-protocol-changed')
        self.runtime_manifest(prefix,newer,protocol='shin.mcp-service.v2')
        incompatible=self.tool(child,'shin_query',{'query':'readLimit'})
        self.assertEqual(incompatible['error']['code'],'mcp-protocol-changed')

    def test_bridge_survives_real_service_and_payload_replacement(self):
        prefix=self.base/'kit'
        first=self.runtime_kit(prefix, version_newline='\r\n')
        serving=self.start(tool=prefix/'bin/shin-ce')
        child=self.adapter(executable=prefix/'bin/shin-mcp')
        initial=self.tool(child,'shin_query',{'query':'readLimit','diagnostic':True})
        self.assertTrue(initial['ok'],initial)
        wrong=self.raw('query',query='readLimit',mcp_runtime={**first,'runtime_sha256':'0'*64})
        self.assertEqual(wrong['error']['code'],'mcp-service-runtime-mismatch')
        serving.terminate();serving.communicate(timeout=10)
        self.endpoint.unlink(missing_ok=True)
        stage=self.base/'stage'
        second=self.runtime_kit(stage,marker='replacement generation')
        self.assertNotEqual(first,second)
        prefix.rename(self.base/'previous');stage.rename(prefix)
        self.start(tool=prefix/'bin/shin-ce')
        latest=self.tool(child,'shin_query',{'query':'readLimit','diagnostic':True})
        self.assertTrue(latest['ok'],latest)
        read=self.tool(child,'shin_read',{'path':'limits.js','snapshot':latest['snapshot_id']})
        self.assertTrue(read['ok'],read)
        self.assertIsNone(child.poll())

    def rpc(self, child, method, params, timeout=15):
        request_id = self.send(child, method, params)
        return self.response(child, request_id, timeout=timeout)

    def send(self, child, method, params):
        child.sequence += 1
        request = {'jsonrpc': '2.0', 'id': child.sequence, 'method': method, 'params': params}
        child.stdin.write((json.dumps(request) + '\n').encode())
        child.stdin.flush()
        return child.sequence

    def response(self, child, request_id, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if request_id in child.responses:
                return child.responses.pop(request_id)
            while b'\n' in child.pending:
                line, child.pending = child.pending.split(b'\n', 1)
                value = json.loads(line)
                if value.get('id') == request_id:
                    return value
                if 'id' in value:
                    child.responses[value['id']] = value
                elif 'method' in value:
                    child.notifications.append(value)
            readable, _, _ = select.select([child.stdout], [], [], max(0, deadline - time.monotonic()))
            if readable:
                part = os.read(child.stdout.fileno(), 8192)
                self.assertTrue(part, 'MCP stdout ended without a response')
                child.pending += part
        self.fail('MCP response timeout')

    def notify_cancel(self, child, request_id):
        child.stdin.write((json.dumps({'jsonrpc': '2.0', 'method': 'notifications/cancelled',
            'params': {'requestId': request_id}}) + '\n').encode())
        child.stdin.flush()

    def delayed_service(self):
        self.endpoint.parent.mkdir(mode=0o700)
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(listener.close)
        listener.bind(str(self.endpoint))
        self.endpoint.chmod(0o600)
        listener.listen(4)
        listener.settimeout(3)
        return listener

    def pending_query(self, child, listener, method='query', project=None):
        arguments={'query':'readLimit'} if method=='query' else {}
        if project is not None:arguments['project']=project
        request_id = self.send(child, 'tools/call', {'name': 'shin_'+method, 'arguments': arguments})
        connection, request = self.accept_service_request(listener)
        self.assertEqual(request['command'], method)
        if method=='status':self.assertFalse(request['wait_for_ready'])
        child.last_service_request = request
        return request_id, connection

    def accept_service_request(self, listener):
        connection, _ = listener.accept()
        self.addCleanup(connection.close)
        connection.settimeout(2)
        data = b''
        while not data.endswith(b'\n'):
            part = connection.recv(8192)
            self.assertTrue(part, 'Service request ended before a complete frame')
            data += part
        return connection, json.loads(data)

    def tool(self, child, name, arguments, timeout=15):
        result = self.rpc(child, 'tools/call', {'name': name, 'arguments': arguments}, timeout=timeout)['result']
        native = json.loads(result['content'][0]['text'])
        self.assertEqual(result.get('isError', False), not native['ok'])
        return native

    def test_document_reads_explain_scope_and_keep_source_reads_available(self):
        (self.root / "settings.csproj").write_text("<Project>ManagedScopeSetting</Project>\n")
        (self.root / "local-notes").write_text("Local notes excluded from project evidence.\n")
        (self.root / ".shinignore").write_text("/local-notes\n")
        declared = self.permanent_route()
        self.start()
        child = self.adapter()
        self.tool(child, 'shin_status', {})
        query = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertEqual(query['project_files']['selection'], 'automatic-project-text')
        self.assertGreaterEqual(query['project_files']['excluded_entries'], 1)
        self.assertEqual(query['project_files']['oversized_files'], 0)
        self.assertEqual(query['project_files']['overlong_paths'], 0)
        self.assertEqual(query['project_files']['max_path_bytes'], 4096)
        self.assertEqual(query['project_files']['binary_files'], 0)
        activity = self.raw('service-status')['result']['telemetry']['activity']
        self.assertGreaterEqual(activity['calls']['status'], 1)
        self.assertEqual(activity['calls']['query'], 1)
        self.assertFalse(activity['catalog_calls_recorded'])
        def denied(adapter, path, snapshot):
            response = self.rpc(adapter, 'tools/call', {'name': 'shin_read',
                'arguments': {'path': path, 'snapshot': snapshot}})['result']
            self.assertTrue(response['isError'])
            return json.loads(response['content'][0]['text'])
        for path in ('README.md', 'settings.csproj', 'limits.js'):
            self.assertTrue(self.tool(child, 'shin_read', {'path': path, 'snapshot': query['snapshot_id']})['ok'])
        unknown = denied(child, 'local-notes', query['snapshot_id'])
        self.assertEqual(unknown['error']['code'], 'source-read-unknown-file')
        self.assertEqual(unknown['recovery']['kind'], 'request-correction')
        self.assertFalse(unknown['recovery']['file_existence_assessed'])
        stale = denied(child, 'README.md', 'fnv1a64:0000000000000000')
        self.assertEqual(stale['recovery']['next_action'], 'query-same-project-for-fresh-snapshot')
        declared_client = self.adapter(declared.root)
        scoped = self.tool(declared_client, 'shin_query', {'query': 'retry ceiling'})
        document = denied(declared_client, 'README.md', scoped['snapshot_id'])
        self.assertEqual(document['error']['code'], 'source-read-document-only')
        self.assertEqual(document['recovery']['next_action'], 'read-authorized-document-directly')

    def test_query_pairs_local_function_and_calls_in_compact_text(self):
        from source_query_test import decode_source_view

        code = ('function selectFare(routes: Routes, zone: string, period: string) {\n'
                '  const prices = routes[zone];\n'
                '  if (period === "morning") return prices?.weekday;\n'
                '  return prices?.weekend;\n'
                '}\n' + '// Unrelated layout options.\n' * 45 +
                'export function TicketCard({ routes, zone }: Props) {\n'
                '  const options = {\n'
                '    firstLabel: selectFare(routes, zone, "morning"),\n'
                '    lastLabel: selectFare(routes, zone, "evening"),\n'
                '  };\n'
                '  return <Card {...options} />;\n'
                '}\n').encode()
        (self.root / 'tickets.tsx').write_bytes(code)
        for i in range(9):
            (self.root / f'notes{i}.md').write_text(
                '# Fare schedule\n\nTicket cards display prices for every zone.\n' +
                'See the schedule for firstLabel and lastLabel.\n' * 15)
        self.init()
        self.start()
        child = self.adapter()
        for question in (
            'How are weekday and weekend prices selected by zone for ticket cards?',
            'How does selectFare in tickets.tsx calculate firstLabel and lastLabel used by the ticket card?',
            'How does selectFare in tickets.tsx calculate firstLabel and lastLabel needed by the ticket card?',
        ):
            with self.subTest(question=question):
                answer = self.tool(child, 'shin_query', {'query': question})
                header, sources, bodies, receipt = decode_source_view(answer['source_context'].encode())
                self.assertEqual(header['max_bytes'], 8192)
                self.assertLessEqual(len(sources), 12)
                seen = [n for n in receipt['shown'] if sources[n]['path'] == 'tickets.tsx']
                self.assertEqual(len(seen), 2, sources)
                for n in seen:
                    self.assertLessEqual(len(bodies[n]), 1024)
                    self.assertEqual(bodies[n], code[sources[n]['byte_start']:sources[n]['byte_end']])
                first, second = sorted(seen, key=lambda n: sources[n]['byte_start'])
                self.assertLessEqual(sources[first]['byte_end'], sources[second]['byte_start'])
                for term in (b'function selectFare(', b'period === "morning"', b'prices?.weekday', b'prices?.weekend'):
                    self.assertIn(term, bodies[first])
                for term in (b'firstLabel: selectFare(', b'lastLabel: selectFare('):
                    self.assertIn(term, bodies[second])

    def test_query_shows_implementation_and_rereads_the_verified_continuation(self):
        from source_query_test import decode_source_view

        code = ('// ' + 'ordinary padding ' * 40 + '\n'
                'bool match_parcel_ids(int a, int b) {\n' +
                '    if (a < 0) return false;\n' * 42 +
                '    return a == b;\n}\nint anotherOwner() { return 2; }\n').encode()
        (self.root / 'packing.cpp').write_bytes(code)
        for i in range(10):
            (self.root / f'note{i}.cpp').write_text('// Where are parcel IDs matched during checkout?\n' * 15)
        self.init()
        self.start()
        child = self.adapter()
        answer = self.tool(child, 'shin_query', {'query': 'Where are parcel IDs matched during checkout?'})
        self.assertTrue(answer['ok'], answer)
        header, sources, bodies, receipt = decode_source_view(answer['source_context'].encode())
        self.assertEqual(header['max_bytes'], 8192)
        self.assertEqual(sources[1]['range_origin'], 'implementation-window')
        self.assertTrue(bodies[1].startswith(b'bool match_parcel_ids('))
        continuation, = [i for i in receipt['shown'] if sources[i]['range_origin'] == 'implementation-continuation']
        self.assertEqual(sources[1]['byte_end'], sources[continuation]['byte_start'])
        self.assertIn(b'return a == b;', bodies[continuation])
        self.assertNotIn(b'anotherOwner', bodies[continuation])
        for i in (1, continuation):
            locator = sources[i]
            self.assertEqual(locator['path'], 'packing.cpp')
            selection = {key: locator[key] for key in ('byte_start', 'byte_end')}
            expected = code[selection['byte_start']:selection['byte_end']]
            self.assertEqual(bodies[i], expected)
            read = self.tool(child, 'shin_read', {'path': locator['path'], 'snapshot': answer['snapshot_id'],
                                                  'range': selection})
            self.assertTrue(read['ok'], read)
            self.assertEqual(decode_source_view(read['source_context'].encode())[2], {1: expected})

    def test_query_distinguishes_jsx_usage_totals_from_displayed_examples(self):
        from source_query_test import decode_source_view

        # More dependencies than the inspection limit must not hide the sites.
        for n in range(20):
            (self.root / f'theme{n}.ts').write_text(f'export const token{n} = {n};\n')
        imports = ''.join(f"import './theme{n}';\n" for n in range(20))
        (self.root / 'grid.tsx').write_text(imports + 'export function ItemGrid() { return <table />; }\n')
        for n in range(5):
            (self.root / f'page{n}.tsx').write_text(
                "import { ItemGrid as Rows } from './grid';\nexport const View = () => <Rows />;\n")
        (self.root / 'grid.test.tsx').write_text(
            "import { ItemGrid } from './grid';\nconst sample = <ItemGrid />;\n")
        self.init()
        self.start()
        child = self.adapter()
        for question in ('Where is ItemGrid used?', 'Which components render ItemGrid?'):
            with self.subTest(question=question):
                answer = self.tool(child, 'shin_query', {'query': question})
                self.assertTrue(answer['ok'], answer)
                header, sources, bodies, receipt = decode_source_view(answer['source_context'].encode())
                self.assertEqual(header['max_bytes'], 8192)
                sites = [n for n in receipt['shown'] if sources[n].get('relation_kind') == 'source-jsx'
                         and sources[n]['range_origin'] == 'declared-reference-site']
                self.assertEqual(len(sites), 2)
                self.assertTrue(all(b'<Rows />' in bodies[n] for n in sites))
                self.assertEqual(answer['context_result']['jsx_usage'], [{
                    'symbol': 'ItemGrid', 'declaration_source': 1, 'consumer_files': 5,
                    'sites_found': 5, 'sites_shown': 2, 'sites_omitted': 3,
                }])
                self.assertEqual(sources[1]['path'], 'grid.tsx')
                self.assertFalse(answer['answer_complete'])
                inspection = self.tool(child, 'shin_inspect', {
                    'path': sources[1]['path'], 'snapshot': answer['snapshot_id']})
                self.assertTrue(inspection['ok'], inspection)
                inventory = inspection['source_inventory']
                self.assertEqual(inventory['native_relation_coverage']['total'], 32)
                self.assertFalse(inventory['native_relation_coverage']['complete'])
                self.assertLessEqual(len(inventory['relations']), 16)
                locations = {(edge['source_path'], edge['source_line']) for edge in inventory['relations']
                             if edge['direction'] == 'incoming' and edge.get('target_symbol') == 'ItemGrid'
                             and edge['kind'] == 'source-jsx'}
                self.assertEqual(locations, {(f'page{n}.tsx', 2) for n in range(5)})
                self.assertTrue(any(edge['direction'] == 'outgoing' for edge in inventory['relations']))

    def test_method_calls_follow_the_receiver_and_declaration_path(self):
        (self.root / 'service.ts').write_text(
            'export class Store {\n  save() { return 1 }\n  flush() { return this.save() }\n}\n')
        (self.root / 'public.ts').write_text("export {Store as Buffer} from './service'\n")
        (self.root / 'use.test.ts').write_text(
            "import {Buffer} from './public';\nlet record: Buffer;\n"
            "beforeEach(() => { record = new Buffer() });\n"
            "test('persist', () => record.save());\n"
            "function unrelated(record: unknown) { record.save() }\n")
        (self.root / 'other.ts').write_text(
            "export class Store { save() { return false } }\nnew Store().save();\n")
        self.init()
        self.start()
        child = self.adapter()
        for question in ('Who calls Store.save?', 'Who calls Other.save in service.ts?'):
            answer = self.tool(child, 'shin_query', {'query': question})
            self.assertTrue(answer['ok'], answer)
            self.assertFalse(answer['context_result'].get('call_usage'))
        answer = self.tool(child, 'shin_query', {'query': 'Who calls Store.save in service.ts?'})
        self.assertEqual(answer['context_result']['call_usage'][0]['sites_found'], 2)
        args = {'snapshot': answer['snapshot_id'], 'path': 'service.ts'}
        for options in ({'view': 'context', 'symbol': 'save'}, {'view': 'context', 'symbol': 'Store.save'},
                        {'view': 'impact', 'changes': [{'start_line': 2, 'end_line': 2}]}):
            result = self.tool(child, 'shin_inspect', {**args, **options})
            self.assertTrue(result['ok'], result)
            report = result['source_inventory']['analysis']
            self.assertEqual(report['direct_sites'], 2)
            self.assertEqual(report['test_or_example_sites'], 1)
            self.assertIn('member-dispatch-not-exhaustive', report['gaps'])
            self.assertEqual({(r['source_path'], r['source_line'], r['target_class'], r['target_start_line'])
                              for r in report['items'] if 'source_line' in r},
                             {('service.ts', 3, 'Store', 2), ('use.test.ts', 4, 'Store', 2)})

    def test_dispatch_provenance_survives_query_context_and_impact(self):
        (self.root / 'base.ts').write_text(
            'export class Base {\n  send() { return 1 }\n}\n')
        (self.root / 'consumer.ts').write_text(
            "import { Base } from './base'\n"
            "class Child extends Base { forward() { return super.send() } }\n"
            "function make() { return new Child() }\n"
            "new Child().send()\n"
            "make().send()\n"
            "function substitute() { return 2 }\n"
            "const c = new Child()\nc.send = substitute\nc.send()\n"
            "const d = new Child()\nif (flag) d.send = substitute\nd.send()\n")
        self.init()
        self.start()
        child = self.adapter()
        answer = self.tool(child, 'shin_query', {'query': 'Who calls Base.send in base.ts?'})
        self.assertTrue(answer['ok'], answer)
        self.assertEqual(answer['context_result']['call_usage'][0]['sites_found'], 3)
        snapshot = answer['snapshot_id']
        for options in ({'view': 'context', 'symbol': 'Base.send'},
                        {'view': 'impact', 'changes': [{'start_line': 2, 'end_line': 2}]}):
            result = self.tool(child, 'shin_inspect', {'snapshot': snapshot, 'path': 'base.ts', **options})
            self.assertTrue(result['ok'], result)
            analysis = result['source_inventory']['analysis']
            self.assertIn('member-dispatch-not-exhaustive', analysis['gaps'])
            self.assertEqual({(r['source_line'], r['target_class'], r['call_resolution'])
                              for r in analysis['items'] if 'source_line' in r},
                             {(2, 'Base', 'super'), (4, 'Base', 'inherited'), (5, 'Base', 'factory-inherited')})
        result = self.tool(child, 'shin_inspect', {'snapshot': snapshot, 'path': 'consumer.ts',
                                                  'view': 'context', 'symbol': 'substitute'})
        self.assertTrue(result['ok'], result)
        self.assertEqual([(r['source_line'], r['call_resolution'])
                          for r in result['source_inventory']['analysis']['items'] if 'source_line' in r],
                         [(9, 'assigned-function')])

    def test_inspect_surface_context_and_changed_lines(self):
        (self.root / 'ops.ts').write_text(
            'export type Count = number;\n'
            'export function next(n: Count) {\n  return n + 1\n}\n'
            'export function apply(n: Count) { return next(n) }\n')
        (self.root / 'index.ts').write_text(
            "export { next as increment, type Count } from './ops.js';\n")
        (self.root / 'ops.spec.ts').write_text(
            "import { next } from './ops';\nexport function verify() { next(1) }\n")
        (self.root / 'consumer.ts').write_text(
            "import { apply } from './ops';\nexport function run() { apply(1) }\n")
        self.init()
        self.start()
        child = self.adapter()
        query = self.tool(child, 'shin_query', {'query': 'Where is next defined in ops.ts?'})
        args = {'snapshot': query['snapshot_id'], 'path': 'ops.ts'}

        def inspect(view, **options):
            result = self.tool(child, 'shin_inspect', {**args, 'view': view, **options})
            self.assertTrue(result['ok'], result)
            self.assertEqual(result['snapshot_id'], args['snapshot'])
            inventory = result['source_inventory']
            self.assertTrue(inventory['live_source_verified'])
            self.assertFalse(inventory['answer_complete'])
            self.assertLessEqual(len(json.dumps(inventory, separators=(',', ':'), ensure_ascii=False).encode()), 8192)
            return inventory['analysis']

        surface = inspect('surface', path='index.ts')
        entries = {i['name']: i for i in surface['items']}
        self.assertEqual(entries['Count']['export_kind'], 'type')
        self.assertEqual(entries['increment']['declared_name'], 'next')
        self.assertEqual(entries['increment']['path'], 'ops.ts')
        ctx = inspect('context', symbol='next')
        self.assertEqual(ctx['items'][0]['role'], 'target')
        self.assertIn('return n + 1', ctx['items'][0]['text'])
        self.assertEqual(ctx['test_or_example_sites'], 1)
        self.assertEqual(ctx['direct_sites'], 2)
        self.assertEqual(inspect('context', symbol='apply')['outgoing_sites'], 1)
        impact = inspect('impact', changes=[{'start_line': 3, 'end_line': 3}, {'deleted': True}])
        self.assertIn('deleted-source', impact['gaps'])
        self.assertEqual(impact['items'][0]['name'], 'next')
        self.assertEqual(impact['direct_sites'], 2)
        self.assertFalse(impact['runtime_coverage_proven'])
        self.assertEqual(next(i for i in impact['items'] if i['role'] == 'indirect')
                         ['chains']['examples'][0][1]['path'], 'consumer.ts')
        for invalid in ({'view': 'context'}, {'view': 'surface', 'symbol': 'next'},
                        {'view': 'impact', 'changes': []}, {'view': 'other'},
                        {'line': 1}, {'view': 'impact', 'changes': [{'start_line': 1, 'end_line': 0}]}):
            rejected = self.tool(child, 'shin_inspect', {**args, **invalid})
            self.assertFalse(rejected['ok'], rejected)
        old = self.tool(child, 'shin_inspect', {**args, 'view': 'surface', 'snapshot': 'fnv1a64:' + '0' * 16})
        self.assertFalse(old['ok'])
        self.assertIn('relation_page', self.tool(child, 'shin_inspect', args)['source_inventory'])

    def test_inspect_pages_follow_symbol_and_delivered_rows(self):
        # Wide module, many declarations, one very frequent component, one
        # rare component and two uses of the same alias on each source line.
        for n in range(20):
            (self.root / f'base{n}.ts').write_text(f'export const token{n} = {n};\n')
        imports = ''.join(f"import './base{n}';\n" for n in range(20))
        siblings = ''.join(f'export const sibling{n} = {n};\n' for n in range(55))
        (self.root / 'controls.tsx').write_text(imports + siblings +
            'export function EarlyField() { return <input />; }\n'
            'export function LateToggle() { return <button />; }\n')
        (self.root / 'form.tsx').write_text(
            "import { EarlyField as Field, LateToggle } from './controls';\n"
            "export const view = <>\n" + "<Field /><Field />\n" * 33 + "<LateToggle /></>;\n")
        (self.root / 'demo.spec.jsx').write_text(
            "import { EarlyField } from './controls';\nconst demo = <EarlyField />;\n")
        self.init()
        self.start()
        child = self.adapter()
        tools = self.rpc(child, 'tools/list', {})['result']['tools']
        for tool in tools:
            for field in ('symbol', 'cursor'):
                self.assertEqual(field in tool['inputSchema']['properties'], tool['name'] == 'shin_inspect')
        query = self.tool(child, 'shin_query', {'query': 'Where is EarlyField used?'})
        args = {'path': 'controls.tsx', 'snapshot': query['snapshot_id']}

        def inspect(**options):
            answer = self.tool(child, 'shin_inspect', {**args, **options})
            self.assertTrue(answer['ok'], answer)
            self.assertFalse(answer['answer_complete'])
            return answer['source_inventory']

        overview = inspect()
        self.assertGreater(overview['view']['omitted_records'], 0)
        self.assertGreater(overview['view']['omitted_relations'], 0)
        self.assertTrue(overview['records'])
        self.assertEqual([e['target_symbol'] for e in overview['relations'][:2]], ['EarlyField', 'LateToggle'])
        self.assertEqual(overview['relation_page']['returned'], len(overview['relations']))
        rest = inspect(cursor=overview['relation_page']['next_cursor'])
        self.assertEqual(rest['relation_page']['offset'], len(overview['relations']))
        self.assertFalse(rest['records'])
        links = list(overview['relations'])
        while True:
            self.assertEqual(rest['relation_page']['offset'], len(links))
            self.assertTrue(rest['relations'])
            links.extend(rest['relations'])
            if rest['relation_page']['next_cursor'] is None:
                break
            rest = inspect(cursor=rest['relation_page']['next_cursor'])
        self.assertEqual(len(links), overview['relation_page']['total'])
        self.assertEqual(len(links), len({json.dumps(e, sort_keys=True) for e in links}))
        self.assertEqual({e['source_line'] for e in links if e['direction'] == 'outgoing'}, set(range(1, 21)))

        scope = {'symbol': 'EarlyField'}
        first = inspect(**scope)
        cursor = first['relation_page']['next_cursor']
        self.assertTrue(cursor)
        self.assertTrue(all(row['name'] == 'EarlyField' for row in first['records']))
        for changes, code in (({'symbol': 'LateToggle'}, 'invalid-inspect-cursor'),
                              ({'path': 'form.tsx'}, 'invalid-inspect-cursor'),
                              ({'cursor': cursor + 'x'}, 'invalid-inspect-cursor'),
                              ({'symbol': 'Bad.Name'}, 'invalid-inspect-symbol'),
                              ({'snapshot': 'fnv1a64:0000000000000000'}, 'source-snapshot-mismatch')):
            response = self.tool(child, 'shin_inspect', {**args, **scope, 'cursor': cursor, **changes})
            self.assertEqual(response['error']['code'], code, response)
            self.assertEqual(response['recovery']['kind'], 'request-correction')
        for method, options in [('read', scope), ('query', {'cursor': cursor}), ('inspect', {'cursor': ''})]:
            self.assertEqual(self.raw(method, **args, **options)['error']['code'], 'service-request-invalid')
        self.assertEqual(first, inspect(**scope))
        inventory = first
        lines = []
        while True:
            page = inventory['relation_page']
            self.assertEqual((page['symbol'], page['scope'], page['offset'], page['total']),
                             ('EarlyField', 'incoming-jsx-sites', len(lines), 33))
            self.assertEqual(page['returned'], len(inventory['relations']))
            self.assertGreater(page['returned'], 0)
            for edge in inventory['relations']:
                self.assertEqual((edge['kind'], edge['direction'], edge['target_symbol'], edge['source_path']),
                                 ('source-jsx', 'incoming', 'EarlyField', 'form.tsx'))
                lines.append(edge['source_line'])
            self.assertEqual(page['remaining'], 33 - len(lines))
            if page['next_cursor'] is None:
                break
            inventory = inspect(**scope, cursor=page['next_cursor'])
        self.assertEqual(lines, list(range(3, 36)))
        self.assertEqual(inspect(symbol='LateToggle')['relations'][0]['source_line'], 36)
        self.assertEqual(inspect(symbol='Field')['relation_page']['total'], 0)
        self.assertEqual(inspect(), overview)
        cli = self.run_ce('inspect', 'controls.tsx', '--snapshot', args['snapshot'],
                          '--symbol', 'EarlyField', '--cursor', cursor, '--service')
        self.assertEqual(cli['source_inventory'], inspect(**scope, cursor=cursor))

    def test_numbered_fragments_read_together_with_one_bound_snapshot(self):
        from source_query_test import decode_source_view

        for i in range(10):
            (self.root / f'parcel{i}.ts').write_text(
                f'export const parcelRoute{i} = "bright parcel relay";\n' +
                '// Parcel relay examples for route selection.\n' * 27)
        self.init()
        self.start()
        child = self.adapter()
        identity = {'session_id': 'fragments-session'}
        question = {**identity, 'query': 'bright parcel relay'}
        query = self.tool(child, 'shin_query', question)
        _, sources, _, end = decode_source_view(query['source_context'].encode())
        missing = end['omitted_for_view_budget']
        self.assertGreaterEqual(len(missing), 2)
        self.assertIn('source_numbers', query['context_result']['read_omitted'])
        numbers = list(reversed(missing[:2])) + [end['shown'][0]]
        args = {**identity, 'parent_request_id': query['request_trace']['request_id'], 'source_numbers': numbers}
        for extra in ({}, {'snapshot': query['snapshot_id']}):
            result = self.tool(child, 'shin_read', {**args, **extra})
            self.assertTrue(result['ok'], result)
            self.assertTrue(result['read_complete'])
            self.assertEqual(result['source_numbers'], numbers)
            self.assertEqual(result['snapshot_id'], query['snapshot_id'])
            self.assertEqual(result['work_performed']['full_generations'], 0)
            _, locators, bodies, _ = decode_source_view(result['source_context'].encode())
            self.assertEqual(len(bodies), len(numbers))
            for i, n in enumerate(numbers, 1):
                row = sources[n]
                for key in ('path', 'byte_start', 'byte_end', 'span_hash', 'source_content_hash'):
                    self.assertEqual(locators[i][key], row[key])
                data = (self.root / row['path']).read_bytes()
                self.assertEqual(bodies[i], data[row['byte_start']:row['byte_end']])
        for extra in ({'session_id': 'other-chat'}, {'parent_request_id': 'a' * 64},
                      {'snapshot': 'fnv1a64:0000000000000000'}, {'path': 'limits.js'},
                      {'range': {'start_line': 1, 'end_line': 2}}, {'source_numbers': [1, 1]},
                      {'source_numbers': [1, len(sources) + 1]}, {'source_numbers': [1, 2, 3, 4, 5]}):
            bad = self.tool(child, 'shin_read', {**args, **extra})
            self.assertFalse(bad['ok'], extra)
            self.assertNotIn('source_context', bad)
        self.assertFalse(self.tool(self.adapter(), 'shin_read', args)['ok'])
        self.assertTrue(self.tool(child, 'shin_query', question)['ok'])
        self.assertFalse(self.tool(child, 'shin_read', args)['ok'])

    def test_file_reads_accept_exact_lines_or_bytes_without_silent_omissions(self):
        from source_query_test import decode_source_view

        padding = b'.pad { margin: 0; }\r\n' * 1400
        comment = '/* рамка */ '.encode()
        rule = b'.rangeProbe:focus-visible { outline: 2px solid blue; }'
        line = comment + rule + b'\r\n'
        (self.root / 'theme.css').write_bytes(padding + line)
        self.init()
        self.start()
        child = self.adapter()
        query = self.tool(child, 'shin_query', {'query': 'rangeProbe focus outline'})
        args = {'path': 'theme.css', 'snapshot': query['snapshot_id']}
        by_line = {'start_line': 1401, 'end_line': 1401}
        start = len(padding) + len(comment)
        by_byte = {'byte_start': start, 'byte_end': start + len(rule)}
        for selection, expected, byte_start in ((by_line, line, len(padding)), (by_byte, rule, start)):
            with self.subTest(selection=selection):
                result = self.tool(child, 'shin_read', {**args, 'range': selection})
                self.assertTrue(result['ok'], result)
                self.assertTrue(result['read_complete'])
                _, locators, bodies, _ = decode_source_view(result['source_context'].encode())
                self.assertEqual(bodies, {1: expected})
                self.assertEqual((locators[1]['start_line'], locators[1]['end_line']), (1401, 1401))
                self.assertEqual((locators[1]['byte_start'], locators[1]['byte_end']),
                                 (byte_start, byte_start + len(expected)))

        # The first Cyrillic character occupies two bytes after '/* '.
        for wrong in ({'start_line': 0, 'end_line': 1}, {'start_line': 1402, 'end_line': 1402},
                      {'byte_start': len(padding) + 4, 'byte_end': start},
                      {'start_line': 1, 'byte_end': start}):
            result = self.tool(child, 'shin_read', {**args, 'range': wrong})
            self.assertEqual(result['error']['code'], 'source-read-invalid-range')
        overflow = self.tool(child, 'shin_read', {**args, 'range': {'start_line': 1, 'end_line': 1401}})
        self.assertEqual(overflow['error']['code'], 'source-read-range-budget')
        stale = self.tool(child, 'shin_read', {**args, 'range': by_line, 'snapshot': 'fnv1a64:0000000000000000'})
        self.assertEqual(stale['error']['code'], 'source-snapshot-mismatch')
        self.assertTrue(self.tool(child, 'shin_read', {**args, 'range': by_byte})['read_complete'])

    def test_source_literals_are_exact_across_mcp_views(self):
        literal = 'sk-' + 'Q7x9' * 16
        (self.root / 'sample.js').write_text('export function cedarWitness() { return 31; }\n'
                                             'export const token = "' + literal + '";\n'
                                             'export function orchidWitness() { return 27; }\n')
        self.run_ce('watch', '--samples', '3')
        self.start()
        child = self.adapter()
        query = self.tool(child, 'shin_query', {'query': 'cedarWitness', 'session_id': 'literal-selection'})
        self.assertTrue(query['ok'], query)
        self.assertIn('return 31;', query['source_context'])
        self.assertIn(literal, query['source_context'])
        self.assertNotIn('source_coverage', query)
        read = {'path': 'sample.js', 'snapshot': query['snapshot_id']}
        whole = self.tool(child, 'shin_read', read)
        numbered = self.tool(child, 'shin_read', {'source_numbers': [1], 'session_id': 'literal-selection',
            'parent_request_id': query['request_trace']['request_id']})
        bounded = self.tool(child, 'shin_read', {**read, 'range': {'start_line': 1, 'end_line': 2}})
        for reply in (whole, numbered, bounded):
            self.assertTrue(reply['ok'], reply)
            self.assertTrue(reply['read_complete'])
            self.assertIn(literal, reply['source_context'])
            self.assertNotIn('REDACTED', reply['source_context'])
        self.assertIn('return 27;', whole['source_context'])
        self.assertNotIn('return 27;', bounded['source_context'])
        single = self.tool(child, 'shin_read', {**read, 'range': {'start_line': 3, 'end_line': 3}})
        self.assertTrue(single['read_complete'])
        self.assertNotIn(literal, single['source_context'])
        self.assertIn('return 27;', single['source_context'])
        for status in (self.tool(child, 'shin_status', {}), self.raw('service-status')['result']):
            self.assertNotIn(literal, json.dumps(status))
            self.assertNotIn('redacted_files', json.dumps(status))

    def test_managed_gitignore_and_shinignore_control_live_search_and_snapshot_reads(self):
        root = self.base / 'git-project'
        root.mkdir()
        git = ['git', '-C', str(root)]
        subprocess.run([*git, 'init', '-q'], check=True)
        (root / '.gitignore').write_text('/scripts/\n/hidden.js\n')
        (root / 'README.md').write_text('# Project guide\n')
        (root / 'limits.js').write_text('export function readLimit() { return 7; }\n')
        (root / 'hidden.js').write_text('export function hiddenQuota() { return 955; }\n')
        subprocess.run([*git, 'check-ignore', '-q', '--', 'hidden.js'], check=True)
        # The project's path rules also apply to files someone force-added to Git.
        subprocess.run([*git, 'add', '-f', '--', 'hidden.js'], check=True)
        self.init(root=root)
        self.roots = [root]
        self.start()
        client = self.adapter(root)
        before = self.tool(client, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(before['ok'], before)
        self.assertIn('limits.js', before['source_context'])
        previous = before['snapshot_id']

        def assert_withheld(path, snapshot, marker):
            response = self.tool(client, 'shin_read', {'path': path, 'snapshot': snapshot})
            self.assertFalse(response['ok'], response)
            self.assertNotIn(marker, json.dumps(response))

        assert_withheld('hidden.js', previous, 'return 955')
        (root / '.shinignore').write_text('/limits.js\n!/scripts/rollover\n')
        assert_withheld('limits.js', previous, 'return 7')
        scripts = root / 'scripts'
        scripts.mkdir()
        (scripts / 'rollover').write_text('#!/bin/sh\n# violet transit handover tokenization\n')
        (scripts / 'private').write_text('# jade outside search\n')
        subprocess.run([*git, 'check-ignore', '-q', '--', 'scripts/rollover'], check=True)

        def wait_for(query, path):
            deadline = time.monotonic() + 35
            while time.monotonic() < deadline:
                data = self.tool(client, 'shin_query', {'query': query}, timeout=25)
                if data.get('ok') and path in data['source_context']:
                    return data['snapshot_id']
                time.sleep(.1)
            self.fail(f'{path} was not published')

        current = wait_for('violet transit handover', 'scripts/rollover')
        self.assertNotEqual(previous, current)
        for path, marker in [('hidden.js', 'return 955'), ('limits.js', 'return 7'), ('scripts/private', 'jade outside')]:
            assert_withheld(path, current, marker)
        excluded = self.tool(client, 'shin_query', {'query': 'readLimit hiddenQuota'})
        self.assertTrue(excluded['ok'], excluded)
        for path in ('limits.js', 'hidden.js'):
            self.assertNotIn(path, excluded['source_context'])
            self.assertNotIn(path, json.dumps(excluded['document_context']))
        self.finish_adapter(client)

    def test_managed_new_nested_gitignore_revokes_old_snapshot_and_removal_restores_search(self):
        root = self.base / 'nested-project'
        (root / 'lib').mkdir(parents=True)
        (root / 'README.md').write_text('# Project guide\n')
        (root / 'public.js').write_text('export function stableLedger() { return 36; }\n')
        (root / 'lib' / 'guide.md').write_text('# Indigo ledger settlement\nUnique witness cedar.\n')
        self.init(root=root)
        self.roots = [root]
        self.start()
        client = self.adapter(root)

        def wait_for(query, needle, previous=None):
            deadline = time.monotonic() + 35
            while time.monotonic() < deadline:
                reply = self.tool(client, 'shin_query', {'query': query}, timeout=25)
                if (reply.get('ok') and previous != reply['snapshot_id'] and
                        needle in json.dumps([reply['source_context'], reply['document_context']])):
                    return reply
                time.sleep(.1)
            self.fail(f'No current search result for {needle}')

        before = wait_for('indigo ledger settlement', 'lib/guide.md')
        rules = root / 'lib' / '.gitignore'
        rules.write_text('/guide.md\n')
        refused = self.tool(client, 'shin_read', {'path': 'lib/guide.md', 'snapshot': before['snapshot_id']})
        self.assertFalse(refused['ok'], refused)
        self.assertNotIn('Unique witness cedar', json.dumps(refused))
        current = wait_for('stableLedger', 'public.js', before['snapshot_id'])
        query = self.tool(client, 'shin_query', {'query': 'indigo ledger settlement'})
        self.assertTrue(query['ok'], query)
        self.assertNotIn('lib/guide.md', json.dumps([query['source_context'], query['document_context']]))
        rules.unlink()
        wait_for('indigo ledger settlement', 'lib/guide.md', current['snapshot_id'])
        self.finish_adapter(client)

    def test_explicit_chat_identity_and_query_follow_up_are_private(self):
        (self.root / 'clock.js').write_text('export function clockMinutes() { return 60; }\n')
        self.start()
        child = self.adapter()
        args = {'query': 'readLimit', 'session_id': 'PRIVATE-CHAT-123', 'model_id': 'fixture-model-v1'}
        query = self.tool(child, 'shin_query', args)
        trace = query['request_trace']
        self.assertTrue(trace['session_correlated'])
        self.assertEqual(trace['model_attribution'], 'caller-reported')
        self.assertEqual(trace['model_id'], 'fixture-model-v1')
        self.assertEqual(len(trace['request_id']), 64)
        self.assertNotIn('query_file_ids', query['work_performed'])
        result = self.tool(child, 'shin_read', {'path': 'limits.js', 'snapshot': query['snapshot_id'],
            'session_id': args['session_id'], 'parent_request_id': trace['request_id']})
        self.assertTrue(result['ok'], result)
        metrics = self.raw('service-status')['result']['telemetry']['request_metrics']
        self.assertEqual(metrics['recent'][-1]['follow_up'], 'observed')
        self.assertEqual(metrics['recent'][-1]['session_id'], metrics['recent'][-2]['session_id'])
        self.assertNotIn('PRIVATE-CHAT', json.dumps(metrics))
        self.assertEqual(metrics['task_outcome'], 'not-observed')
        self.run_ce('query', 'readLimit', '--service', '--session-id', args['session_id'], '--model-id', 'fixture-model-v2')
        latest = self.raw('service-status')['result']['telemetry']['request_metrics']['recent'][-1]
        self.assertEqual(latest['session_id'], metrics['recent'][-2]['session_id'])
        self.assertEqual(latest['model_id'], 'fixture-model-v2')

        self.assertEqual(metrics['recent'][-2]['model_id'], 'fixture-model-v1')
        self.assertEqual(metrics['recent'][-1].get('model_id', ''), '')  # Never inherit a previous turn's model.
        for invalid in ({'query': 'readLimit', 'model_id': 'fixture-model'},
                        {'query': 'readLimit', 'session_id': 'real-session', 'model_id': 'bad\nmodel'}):
            self.assertFalse(self.tool(child, 'shin_query', invalid)['ok'])
        bad = self.tool(child, 'shin_read', {'path': 'limits.js', 'snapshot': query['snapshot_id'],
            'session_id': args['session_id'], 'parent_request_id': 'x' * 64})
        self.assertFalse(bad['ok'])
        other = self.tool(child, 'shin_read', {'path': 'clock.js', 'snapshot': query['snapshot_id'],
            'session_id': args['session_id'], 'parent_request_id': trace['request_id']})
        self.assertTrue(other['ok'], other)
        self.finish_adapter(child)
        rows = self.activity_rows()
        parent = next(row for row in rows if row['service_request_id'] == trace['request_id'])
        returned = json.loads(parent['query_file_ids'])
        self.assertIn(result['work_performed']['read_identity']['file_id'], returned)
        self.assertNotIn(other['work_performed']['read_identity']['file_id'], returned)
        expected_origins = {row['call_id']: origin for row in rows
            for reply, origin in ((result, 'search-result'), (other, 'other-file'))
            if row['service_request_id'] == reply['request_trace']['request_id']}
        self.assertEqual(len(expected_origins), 2)

        def origins(state):
            return {event['call_id']: event['read_origin']
                for session in state['telemetry'].get('mcp_activity', {}).get('session_rows', [])
                for event in session['timeline'] if 'read_origin' in event}

        state = self.wait_service_state(lambda state: len(origins(state)) >= 2)
        self.assertEqual(origins(state), expected_origins)
        raw = (self.home / 'mcp-history/telemetry.sqlite').read_bytes()
        for private in (b'limits.js', b'clock.js', b'PRIVATE-CHAT-123'):
            self.assertNotIn(private, raw)

    def test_followup_uses_only_same_session_query_and_preserves_explicit_snapshot(self):
        self.start()
        child = self.adapter()
        identity = {'session_id': 'actual-followup-test-chat'}
        args = {'path': 'limits.js', **identity}
        missing = self.tool(child, 'shin_read', args)
        self.assertEqual(missing['error']['code'], 'mcp-query-binding-required')
        query = self.tool(child, 'shin_query', {'query': 'readLimit', **identity})
        self.assertTrue(query['ok'])
        self.assertTrue(self.tool(child, 'shin_inspect', args)['ok'])
        read = self.tool(child, 'shin_read', args)
        self.assertTrue(read['ok'])
        self.assertEqual(read['snapshot_id'], query['snapshot_id'])
        other = self.tool(child, 'shin_read', {'path': 'limits.js', 'session_id': 'other-actual-chat'})
        self.assertEqual(other['error']['code'], 'mcp-query-binding-required')
        self.assertFalse(self.tool(child, 'shin_read', {'path': 'limits.js'})['ok'])
        # Explicit stale input must never be replaced by a cached successful query.
        stale = self.tool(child, 'shin_read', {**args, 'snapshot': 'fnv1a64:0000000000000000'})
        self.assertFalse(stale['ok'])
        self.assertTrue(self.tool(child, 'shin_read', args)['ok'])
        other_connection = self.adapter()
        self.assertFalse(self.tool(other_connection, 'shin_read', args)['ok'])

    def test_session_operations_do_not_wait_for_or_replace_a_source_reader(self):
        self.start()
        before = self.raw('service-status')['result']
        reader = next(r for r in before['resident_projects'] if r['root'] == str(self.root))
        child = self.adapter()
        args = {'session_id': 'actual-session-isolation-fixture', 'task_key': 'session-isolation',
                'task': 'Review the current readLimit implementation'}
        draft = {**args, 'progress': 'Located the current implementation',
                 'queries': ['readLimit'], 'paths': ['limits.js']}
        # Stop only the source reader. Qualification and the project remain
        # current; explicit notes must not depend on this process responding.
        os.kill(reader['pid'], signal.SIGSTOP)
        try:
            saved = self.tool(child, 'shin_checkpoint', draft, timeout=8)
            self.assertTrue(saved['ok'], saved)
            self.assertTrue(saved['work_performed']['session_worker'])
            self.assertFalse(saved['work_performed']['source_reader_warmed'])
            measured = saved['session_preparation']
            self.assertGreaterEqual(measured['total_ms'], 0)
            self.assertNotIn('reader-source-cache', measured['phase_ms'])
            self.assertNotIn(str(self.base), json.dumps(measured))
            resumed = self.tool(child, 'shin_resume', args, timeout=8)
            self.assertTrue(resumed['ok'], resumed)
            self.assertEqual(resumed['revision'], saved['revision'])
            for result in (saved, resumed):
                self.assertEqual(result['work_performed']['full_generations'], 0)
                self.assertGreaterEqual(result['session_evaluation_ms'], 0)
            self.assertEqual(resumed['session']['index_freshness']['mode'], 'qualified-generation-live-inputs')
            self.assertEqual(resumed['session']['continuation_pack']['freshness_scope'], 'session-qualified-generation')
            self.assertEqual(resumed['session']['snapshot_id'], saved['snapshot_id'])
            after = self.raw('service-status')['result']
            retained = next(r for r in after['resident_projects'] if r['root'] == str(self.root))
            self.assertEqual(retained['pid'], reader['pid'])
            self.assertEqual(after['resident_evictions'], before['resident_evictions'])
            self.assertEqual(after['resident_warm_requests'], before['resident_warm_requests'])
            self.assertEqual(after['query_workers'], 0)
        finally:
            os.kill(reader['pid'], signal.SIGCONT)
        self.assertTrue(self.tool(child, 'shin_query', {'query': 'readLimit'})['ok'])
        self.finish_adapter(child)

    def test_checkpoint_while_source_reader_is_still_warming(self):
        others = []
        for i in range(5):
            root = self.base / f'other-session-warmup-{i}'; root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {20+i}; }}\n')
            self.init(root=root); self.roots.append(root); others.append(root)
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        # Initial qualification visits the other roots first. Hold this root's
        # publication lock so pending qualification and a full reader cache are
        # witnessed directly, without depending on an idle refresh interval.
        self.roots = others + [self.root]
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.start(ready=False)
            before = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(others) and
                len(s['resident_projects']) == len(others) and all(r['ready'] for r in s['resident_projects']), timeout=10)
            self.assertNotIn(str(self.root), [p['root'] for p in before['qualified_projects']])
            child = self.adapter()
            request = self.send(child, 'tools/call', {'name': 'shin_checkpoint', 'arguments': {
                'session_id': 'actual-refresh-session-fixture', 'task_key': 'qualification-only',
                'task': 'Review current limits', 'progress': 'Source update observed', 'queries': ['readLimit']}})
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
        response = self.response(child, request, timeout=8)['result']
        saved = json.loads(response['content'][0]['text'])
        self.assertTrue(saved['ok'], saved)
        after = self.raw('service-status')['result']
        self.assertEqual(after['resident_evictions'], before['resident_evictions'])
        self.assertNotIn(str(self.root), [r['root'] for r in after['resident_projects']])
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            status = self.tool(child, 'shin_status', {}, timeout=2)
            self.assertEqual(status['reader_state'], 'warming')
            warming = next(r for r in self.raw('service-status')['result']['resident_projects'] if r['root'] == str(self.root))
            self.assertFalse(warming['ready'])
            os.kill(warming['pid'], signal.SIGSTOP)
        try:
            result = self.tool(child, 'shin_checkpoint', {
                'session_id': 'actual-cold-session-fixture', 'task_key': 'cold-session',
                'task': 'Review the current limit', 'progress': 'Current source located',
                'queries': ['readLimit'], 'paths': ['limits.js']}, timeout=8)
            self.assertTrue(result['ok'], result)
            self.assertFalse(result['work_performed']['source_reader_warmed'])
            state = self.raw('service-status')['result']
            retained = next(r for r in state['resident_projects'] if r['root'] == str(self.root))
            self.assertEqual(retained['pid'], warming['pid'])
            self.assertFalse(retained['ready'])
        finally:
            os.kill(warming['pid'], signal.SIGCONT)
        self.assertTrue(self.tool(child, 'shin_query', {'query': 'readLimit'})['ok'])
        self.finish_adapter(child)

    def test_session_worker_cancellation_and_project_fifo_preserve_capacity(self):
        other = self.base / 'independent-session-project'; other.mkdir()
        (other / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other); self.roots.append(other); self.start()
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        session = {'session_id': 'a' * 64, 'session': {'task_id': 'b' * 64, 'task': 'Review current limits'}}
        first = self.connect(); second = self.connect()
        self.addCleanup(first.close); self.addCleanup(second.close)
        # Observe admission in the second slot independently of cold query
        # time. The queued session must still fit the real execution deadline.
        other_reader = self.hold_reader(other)
        parallel = self.connect()
        self.addCleanup(parallel.close)
        query = self.frame('query', root=other, query='readLimit', request_id='independent-project')
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            first.sendall((json.dumps(self.frame('resume', request_id='cancelled-session', **session)) + '\n').encode())
            self.wait_service_state(lambda s: s['query_workers'] == 1)
            second.sendall((json.dumps(self.frame('resume', request_id='queued-session', **session)) + '\n').encode())
            state = self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            self.assertEqual(state['query_workers'], 1)
            self.assertEqual(state['max_query_workers'], 2)
            self.assertEqual(state['max_waiting_requests'], 4)
            try:
                parallel.sendall((json.dumps(query) + '\n').encode())
                self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 2)
                first.close()
                self.wait_service_state(lambda s: s['waiting_requests'] == 0 and s['query_workers'] == 2)
            finally:
                os.kill(other_reader, signal.SIGCONT)
            independent = self.receive(parallel)
            self.assertTrue(independent['ok'], independent)
            self.wait_service_state(lambda s: s['waiting_requests'] == 0 and s['query_workers'] == 1)
        result = self.receive(second)
        self.assertEqual(result['error']['code'], 'session-checkpoint-not-found', result)
        self.wait_service_state(lambda s: s['query_workers'] == 0 and s['waiting_requests'] == 0)
        self.assertFalse((self.home / 'sessions').exists())

    def test_session_work_preserves_one_slot_for_queries(self):
        other = self.base / 'another-project'
        other.mkdir()
        (other / 'README.md').write_text('# Second project\n')
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        notes = {'session_id': 'a' * 64, 'session': {'task_id': 'b' * 64, 'task': 'Review current limits'}}
        self.assertEqual(self.raw('resume', live_qualification='a' * 64, **notes)['error']['code'],
                         'service-request-invalid')
        lock_path = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        with self.connect() as first:
            with (lock_path / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                first.sendall((json.dumps(self.frame('resume', **notes)) + '\n').encode())
                self.wait_service_state(lambda state: state['query_workers'] == 1)
                refused = self.raw('resume', root=other, **notes)
                self.assertEqual(refused['error']['code'], 'service-busy', refused)
                self.assertFalse(refused['error']['diagnostic']['execution_started'])
                answer = self.raw('query', root=other, query='readLimit')
                self.assertTrue(answer['ok'], answer)
                self.assertIn('return 99;', answer['result']['source_context'])
            self.assertEqual(self.receive(first)['error']['code'], 'session-checkpoint-not-found')

    def test_concurrent_checkpoint_replacements_keep_exact_revision_and_fifo(self):
        self.start()
        first, second = self.adapter(), self.adapter()
        args = {'session_id': 'actual-concurrent-fixture', 'task_key': 'same-task',
                'task': 'Review current limits', 'progress': 'Initial context', 'queries': ['readLimit']}
        saved = self.tool(first, 'shin_checkpoint', args)
        self.assertTrue(saved['ok'], saved)
        replacement = {**args, 'expected_revision': saved['revision']}
        barrier = threading.Barrier(2)
        results, errors = [], []
        def replace(child, progress):
            try:
                barrier.wait(timeout=5)
                results.append(self.tool(child, 'shin_checkpoint', {**replacement, 'progress': progress}, timeout=8))
            except Exception as error:
                errors.append(error)
        threads = [threading.Thread(target=replace, args=(first, 'First writer')),
                   threading.Thread(target=replace, args=(second, 'Second writer'))]
        for thread in threads: thread.start()
        for thread in threads: thread.join(timeout=12)
        self.assertFalse(errors, errors)
        self.assertTrue(all(not thread.is_alive() for thread in threads))
        self.assertEqual(sum(bool(result['ok']) for result in results), 1, results)
        self.assertEqual(next(result for result in results if not result['ok'])['error']['code'], 'session-checkpoint-conflict')
        resumed = self.tool(first, 'shin_resume', {key: args[key] for key in ('session_id', 'task_key', 'task')})
        self.assertEqual(resumed['revision'], next(result for result in results if result['ok'])['revision'])
        self.assertEqual(self.raw('service-status')['result']['query_workers'], 0)
        self.finish_adapter(first); self.finish_adapter(second)

    def test_explicit_checkpoint_resume_is_bound_private_and_revision_checked(self):
        self.start()
        child = self.adapter()
        args = {'session_id': 'fixture-session-private', 'task_key': 'fixture-task-private',
                'task': 'Review the current readLimit implementation'}
        draft = {**args, 'progress': 'fixture-note-private: located readLimit; verify callers next',
                 'queries': ['readLimit'], 'paths': ['limits.js'], 'next_steps': ['Check readLimit callers']}
        missing_first = self.tool(child, 'shin_resume', args)
        self.assertFalse(missing_first['ok'])
        self.assertEqual(missing_first['error']['code'], 'session-checkpoint-not-found')
        self.assertEqual(missing_first['recovery']['next_action'], 'query-current-code-without-checkpoint')
        saved = self.tool(child, 'shin_checkpoint', draft)
        self.assertTrue(saved['ok'], saved)
        self.assertEqual(len(saved['revision']), 64)
        resumed = self.tool(child, 'shin_resume', args)
        self.assertTrue(resumed['ok'], resumed)
        self.assertEqual(resumed['revision'], saved['revision'])
        self.assertTrue(resumed['session']['continuation_ready'], resumed)
        self.assertTrue(resumed['ready_without_review'])
        self.assertIn('fixture-note-private', json.dumps(resumed['session']))
        self.assertIn('return 7;', json.dumps(resumed['session']))
        for change in ({'session_id': 'another-session'}, {'task_key': 'another-task'}):
            missing = self.tool(child, 'shin_resume', {**args, **change})
            self.assertFalse(missing['ok']); self.assertNotIn('fixture-note-private', json.dumps(missing))
        changed = self.tool(child, 'shin_resume', {**args, 'task': 'A different objective'})
        self.assertTrue(changed['ok'], changed)
        self.assertFalse(changed['session']['continuation_ready'])
        self.assertTrue(changed['session']['task_wording_changed'])
        conflict = self.tool(child, 'shin_checkpoint', draft)
        self.assertFalse(conflict['ok']); self.assertEqual(conflict['error']['code'], 'session-checkpoint-conflict')
        conflict = self.tool(child, 'shin_checkpoint', {**draft, 'expected_revision': '0'*64})
        self.assertFalse(conflict['ok'])
        updated = self.tool(child, 'shin_checkpoint', {**draft, 'progress': 'new private progress', 'expected_revision': saved['revision']})
        self.assertTrue(updated['ok'], updated); self.assertNotEqual(updated['revision'], saved['revision'])
        self.assertIn('new private progress', json.dumps(self.tool(child, 'shin_resume', args)))
        (self.root/'limits.js').write_text('export function readLimit() { return 8; }\n')
        deadline = time.monotonic()+15
        while True:
            current = self.tool(child, 'shin_query', {'query':'readLimit'})
            if current['ok'] and 'return 8;' in current.get('source_context',''): break
            self.assertLess(time.monotonic(),deadline,'fixture source refresh did not converge')
            time.sleep(.1)
        drifted = self.tool(child, 'shin_resume', args)
        self.assertTrue(drifted['ok'],drifted)
        self.assertFalse(drifted['ready_without_review'])
        self.assertTrue(drifted['session']['review_required'])
        self.assertIn('return 8;',json.dumps(drifted['session']))
        literal = 'sk-' + 'Q7x9' * 16
        updated = self.tool(child, 'shin_checkpoint', {**draft, 'progress': literal,
                                                     'expected_revision': updated['revision']})
        self.assertTrue(updated['ok'], updated)
        self.assertIn(literal, json.dumps(self.tool(child, 'shin_resume', args)['session']))
        oversized = self.tool(child, 'shin_checkpoint', {**draft, 'progress': 'x'*1025})
        self.assertFalse(oversized['ok'])
        self.assertEqual(self.tool(child, 'shin_resume', args)['revision'], updated['revision'])
        slots = list((self.home/'sessions').glob('*/state.json'))
        damaged = json.loads(slots[0].read_text()); damaged['revision'] = '0'*64
        slots[0].write_text(json.dumps(damaged))
        invalid = self.tool(child, 'shin_resume', args)
        self.assertFalse(invalid['ok']); self.assertNotIn(literal, json.dumps(invalid))
        self.assertTrue(self.tool(child, 'shin_query', {'query':'readLimit'})['ok'])
        self.finish_adapter(child)
        rows = self.activity_rows()
        self.assertTrue(all('fixture-note-private' not in json.dumps(row) and 'fixture-task-private' not in json.dumps(row) for row in rows))
        self.assertEqual({r['intent'] for r in rows}, {'checkpoint','context-recovery','unclassified'})
        self.assertEqual(len({r['task_id'] for r in rows if r['task_id']}), 3)
        slots = list((self.home/'sessions').glob('*/state.json'))
        self.assertEqual(len(slots), 1)
        self.assertIn(literal, slots[0].read_text())
        self.assertFalse((self.root/'.shin/sessions').exists())

    def test_checkpoint_scope_does_not_cross_projects(self):
        other=self.base/'other-project';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other);self.roots.append(other);self.start()
        child=self.adapter(roots=[self.root,other])
        catalog=self.tool(child,'shin_projects',{})['projects']
        projects={p['root']:p['project'] for p in catalog}
        args={'project':projects[str(self.root)],'session_id':'same-chat','task_key':'same-task',
              'task':'Review readLimit'}
        saved=self.tool(child,'shin_checkpoint',{**args,'progress':'Private first-project note',
                                               'queries':['readLimit'],'paths':['limits.js']})
        self.assertTrue(saved['ok'],saved)
        resumed=self.tool(child,'shin_resume',args)
        self.assertTrue(resumed['ok'],resumed)
        self.assertIn('return 7;',json.dumps(resumed['session']))
        missing=self.tool(child,'shin_resume',{**args,'project':projects[str(other)]})
        self.assertFalse(missing['ok']);self.assertNotIn('Private first-project note',json.dumps(missing))
        self.assertTrue(self.tool(child,'shin_resume',args)['ok'])

    def test_busy_project_status_is_fast_and_distinct_from_failed_validation(self):
        self.start();child=self.adapter();pid=self.hold_reader()
        first=self.connect();first.sendall((json.dumps(self.frame('query',query='readLimit',request_id='occupying-reader'))+'\n').encode())
        self.wait_service_state(lambda state:state['query_workers']==1)
        started=time.monotonic();status=self.tool(child,'shin_status',{},timeout=2)
        self.assertLess(time.monotonic()-started,1)
        self.assertEqual(status['error']['code'],'service-busy')
        self.assertEqual(status['error']['diagnostic']['reason'],'project-executing')
        self.assertEqual(status['recovery']['next_action'],'query-once-with-bounded-readiness-wait')
        self.assertEqual(status['recovery']['retry_after_ms'],0)
        self.assertNotIn('failure_reason',status['recovery'])
        self.assertEqual(self.raw('service-status')['result']['waiting_requests'],0)
        import signal
        os.kill(pid,signal.SIGCONT);self.assertTrue(self.receive(first)['ok'])
        self.assertTrue(self.tool(child,'shin_query',{'query':'readLimit'})['ok'])

    def test_recovery_guidance_references_only_advertised_tools(self):
        other=self.base/'guidance-scope';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other);self.roots.append(other);self.start()
        for roots in (None,[self.root,other]):
            child=self.adapter(roots=roots)
            catalog={tool['name']:tool for tool in self.rpc(child,'tools/list',{})['result']['tools']}
            import re
            instructions=child.initialization['instructions']
            names=set(re.findall(r'\bshin_[a-z]+\b',instructions))
            self.assertLessEqual(names,set(catalog))
            self.assertTrue({'shin_checkpoint','shin_resume'} <= names)
            query_hint = catalog['shin_query']['inputSchema']['properties']['query']['description']
            self.assertIn('English', query_hint)
            self.assertIn('exact identifiers', query_hint)
            for text in (instructions, catalog['shin_query']['description']):
                for field in ('question in English', 'quoted literals', 'retrieval_ready', 'local_ready=true', 'selected folder', '.shinignore',
                              'source_scope', 'MCP cannot approve changes to access'):
                    self.assertIn(field, text)
            for name in ('shin_checkpoint','shin_resume'):
                required=set(catalog[name]['inputSchema']['required'])
                self.assertTrue({'session_id','task_key','task'} <= required)
            # Hosts that do not display initialize instructions still receive
            # the independent readiness/review contract on the actual resume tool.
            description=catalog['shin_resume']['description']
            for field in ('ok','continuation_ready','review_required','ready_without_review'):
                self.assertIn(field,description)
            arguments = {}
            if roots:
                projects = self.tool(child, 'shin_projects', {})['projects']
                arguments['project'] = next(p['project'] for p in projects if p['root'] == str(self.root))
            refused = self.tool(child, 'shin_query', {
                **arguments, 'query': ' '.join(f'термин{i}' for i in range(65)),
            })
            self.assertEqual(refused['error']['code'], 'source-discovery-token-limit')
            self.assertIn('64 distinct', refused['error']['message'])
            recovery = refused['recovery']
            self.assertEqual(recovery['kind'], 'request-correction')
            self.assertFalse(recovery['retry_same_request'])
            self.assertIn(recovery['next_tool'], catalog)
            self.assertTrue(self.tool(child, 'shin_query', {**arguments, 'query': 'readLimit'})['ok'])
            self.finish_adapter(child)

    def test_handoff_survives_mcp_restart_without_project_file_changes(self):
        other=self.base/'handoff-scope';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other);self.roots.append(other);self.start()
        original={p.name:p.read_bytes() for p in self.root.iterdir() if p.is_file()}
        child=self.adapter()
        binding={'session_id':'persistent-host-chat','task_key':'current-review','task':'Review readLimit'}
        saved=self.tool(child,'shin_checkpoint',{**binding,'progress':'Located the declaration; inspect callers next',
            'queries':['readLimit'],'paths':['limits.js'],'next_steps':['Review the current callers']})
        self.assertTrue(saved['ok'],saved)
        handoff=self.base/'host-handoff.json'
        handoff.write_text(json.dumps({'root':str(self.root),'binding':binding,'revision':saved['revision']}));handoff.chmod(0o600)
        self.finish_adapter(child)
        # A new multi-project adapter has no in-memory task state from the old single-root connection.
        child=self.adapter(roots=[self.root,other])
        restored=json.loads(handoff.read_text())
        catalog=self.tool(child,'shin_projects',{})['projects']
        project=next(row['project'] for row in catalog if row['root']==restored['root'])
        resumed=self.tool(child,'shin_resume',{**restored['binding'],'project':project})
        self.assertTrue(resumed['ok'],resumed)
        self.assertTrue(resumed['ready_without_review'],resumed)
        self.assertEqual(resumed['revision'],restored['revision'])
        self.assertIn('inspect callers next',json.dumps(resumed['session']))
        self.assertIn('return 7;',json.dumps(resumed['session']))
        self.assertEqual(original,{p.name:p.read_bytes() for p in self.root.iterdir() if p.is_file()})
        self.finish_adapter(child)

    def test_compact_evidence_retains_provenance_and_diagnostic_opt_in(self):
        self.start()
        child = self.adapter()
        basic = self.tool(child, 'shin_query', {'query': 'readLimit'})
        follow = {'path': 'limits.js', 'snapshot': basic['snapshot_id']}
        for method, args, evidence in [('query', {'query': 'readLimit'}, 'source_context'),
                                       ('read', follow, 'source_context'),
                                       ('inspect', follow, 'source_inventory')]:
            with self.subTest(method=method):
                normal = self.tool(child, 'shin_' + method, args)
                probe = self.tool(child, 'shin_' + method, {**args, 'diagnostic': True})
                for key in ('phase_ms', 'transport_duration_ms'):
                    self.assertNotIn(key, normal)
                    self.assertIn(key, probe)
                for key in (evidence, 'index', 'snapshot_id', 'freshness_contract', 'source_scope'):
                    self.assertEqual(normal[key], probe[key])
                self.assertLess(len(json.dumps(normal)), len(json.dumps(probe)))

    def test_catalog_query_inspect_read_and_eof(self):
        self.start()
        child = self.adapter()
        tools = self.rpc(child, 'tools/list', {})['result']['tools']
        self.assertEqual({t['name'] for t in tools}, {'shin_query', 'shin_inspect', 'shin_read', 'shin_status', 'shin_help', 'shin_checkpoint', 'shin_resume'})
        for tool in tools:
            self.assertEqual(tool['annotations']['readOnlyHint'], tool['name'] != 'shin_checkpoint')
            self.assertEqual(tool['annotations']['destructiveHint'], tool['name'] == 'shin_checkpoint')
            self.assertFalse(tool['inputSchema']['additionalProperties'])
        query = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertIn('return 7;', query['source_context'])
        self.assertEqual(query['transport'], 'local-socket-v1')
        self.assertEqual(query['source_scope']['selection'], 'automatic-project-text')
        self.assertEqual(query['source_scope']['roots'], ['.'])
        self.assertEqual(query['source_scope']['extensions'], [])
        self.assertFalse(query['source_scope']['whole_project_coverage'])
        self.assertFalse(query['source_scope']['compiler_semantics'])
        args = {'path': 'limits.js', 'snapshot': query['snapshot_id']}
        self.assertTrue(self.tool(child, 'shin_inspect', args)['ok'])
        self.assertTrue(self.tool(child, 'shin_read', args)['ok'])
        self.assertTrue(self.tool(child, 'shin_status', {})['ok'])
        child.stdin.close()
        child.stdin = None
        child.wait(timeout=10)
        self.assertEqual(child.returncode, 0)

    def test_project_binding_cannot_be_overridden(self):
        other = self.base / 'other'
        other.mkdir()
        (other / 'README.md').write_text('# Other\n')
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        left = self.adapter()
        right = self.adapter(other)
        self.assertFalse(self.tool(left, 'shin_query', {'query': 'readLimit', 'root': str(other)})['ok'])
        self.assertIn('return 7;', self.tool(left, 'shin_query', {'query': 'readLimit'})['source_context'])
        self.assertIn('return 99;', self.tool(right, 'shin_query', {'query': 'readLimit'})['source_context'])
        foreign = self.tool(right, 'shin_query', {'query': 'readLimit'})['snapshot_id']
        self.assertFalse(self.tool(left, 'shin_read', {'path': 'limits.js', 'snapshot': foreign})['ok'])
        denied = self.rpc(left, 'tools/call', {'name': 'service-stop', 'arguments': {}})
        self.assertTrue('error' in denied or denied.get('result', {}).get('isError'))
        self.assertTrue(self.raw('service-status')['ok'])

    def test_static_help_and_service_failure_guidance(self):
        listener = self.delayed_service()
        before = {str(p.relative_to(self.home)): p.read_bytes()
                  for p in self.home.rglob('*') if p.is_file()}
        child = self.adapter()
        help_result = self.tool(child, 'shin_help', {})
        self.assertEqual(help_result['schema_version'], 'shin.mcp-help.v1')
        self.assertEqual(help_result['scope'], 'static-guidance')
        self.assertFalse(help_result['readiness_assessed'])
        self.assertEqual(help_result['versions']['observer'], self.identity['version'])
        self.assertEqual(help_result['versions']['core'], self.identity['core_version'])
        self.assertLess(len(json.dumps(help_result)), 16384)
        self.assertNotIn(str(self.root), json.dumps(help_result))
        self.assertEqual(select.select([listener], [], [], 0)[0], [])
        for args in ({'error_code': '../private'}, {'error_code': 'x' * 97},
                     {'error_code': 7}, {'root': str(self.root)}, {'session_id': 'not-a-project-request'}):
            invalid = self.tool(child, 'shin_help', args)
            self.assertEqual(invalid['error']['code'], 'invalid-arguments')
        diagnostic = {'schema_version': 'shin.validation-diagnostic.v1', 'truncated': False,
                      'gates': [{'id': 'eval', 'cases': [{'id': 'expected-guide',
                          'reasons': ['missing-required-path'], 'expected_paths': ['docs/guide.md']}]}]}
        for code, kind in [('source-observation-failed', 'maintainer-diagnosis'),
                           ('unknown-future-code', 'maintainer-diagnosis'),
                           ('refresh-validation-failed', 'project-check'),
                           ('storage-full', 'environment-action'),
                           ('access-denied', 'environment-action'),
                           ('source-io-error', 'environment-action')]:
            request_id = self.send(child, 'tools/call', {'name': 'shin_query',
                                                        'arguments': {'query': 'readLimit'}})
            connection, _ = listener.accept()
            with connection:
                connection.settimeout(3)
                data = b''
                while not data.endswith(b'\n'):
                    data += connection.recv(8192)
                request = json.loads(data)
                reply = {k: request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
                error = {'code': code, 'message': 'Test service refusal.'}
                if code == 'refresh-validation-failed':
                    error['diagnostic'] = diagnostic
                if code in ('access-denied', 'source-io-error'):
                    error['diagnostic'] = {'schema_version': 'shin.source-observation-diagnostic.v1',
                        'stage': 'source-inventory', 'operation': 'read-source-content',
                        'category': 'access-denied' if code == 'access-denied' else 'io-error'}
                reply.update(ok=False, error=error)
                connection.sendall((json.dumps(reply) + '\n').encode())
                response = self.response(child, request_id)['result']
            self.assertTrue(response['isError'])
            native = json.loads(response['content'][0]['text'])
            self.assertEqual(native['error'], error)
            hint = native['recovery']
            self.assertEqual(hint['kind'], kind)
            if code in ('access-denied', 'source-io-error'):
                self.assertEqual(hint['diagnostic'], error['diagnostic'])
            self.assertNotIn('retry_after_ms', hint)
            self.assertNotIn('source_context', native)
            if kind == 'maintainer-diagnosis':
                self.assertEqual(hint['cause_status'], 'unconfirmed')
                self.assertEqual(hint['responsible_party'], 'shin-maintainers')
                self.assertNotIn('next_tool', hint)
        self.assertEqual(select.select([listener], [], [], 0)[0], [])
        self.finish_adapter(child)
        after = {str(p.relative_to(self.home)): p.read_bytes()
                 for p in self.home.rglob('*') if p.is_file()}
        numerical_history = {'mcp-history/observer.lock', 'mcp-history/telemetry.sqlite'}
        self.assertTrue(numerical_history <= after.keys())
        self.assertEqual(before, {key: value for key, value in after.items() if key not in numerical_history})

    def test_help_does_not_bypass_changed_project_binding(self):
        child = self.adapter()
        self.root.rename(self.base / 'moved-project')
        help_result = self.tool(child, 'shin_help', {'error_code': 'source-observation-failed'})
        self.assertTrue(help_result['ok'])
        self.assertEqual(help_result['scope'], 'static-guidance')
        refused = self.tool(child, 'shin_status', {})
        self.assertFalse(refused['ok'])
        self.assertNotIn('source_context', refused)
        self.assertFalse(self.endpoint.exists())

    def test_empty_startup_root_is_never_implicit_cwd(self):
        for roots in ([''], ['', str(self.root)], [str(self.root), '']):
            argv = [str(MCP), '--home', str(self.home)]
            for root in roots:
                argv += ['--root', root]
            result = subprocess.run(argv, capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 2)
            self.assertFalse(result.stdout)

    def live_config(self, config, roots, enabled=True):
        args=['--home',str(self.home),'--client-config',str(config),'--client-format','command-code']
        for root in roots: args+=['--root',str(root)]
        content=json.dumps({'mcpServers':{'shin':{'command':str(MCP),'args':args,'enabled':enabled}}})
        stage=config.with_suffix('.pending');stage.write_text(content);stage.chmod(0o600);stage.replace(config)

    def test_agent_catalog_capacity_is_independent_of_service_enrollment(self):
        other = self.base / 'added'
        other.mkdir()
        (other / 'limits.js').write_text('export function readLimit() { return 41; }\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        config = self.base / 'agent.json'
        stale = [self.base / f'offline-{i}' for i in range(63)]
        initial = [self.root, *stale[:15]]
        self.live_config(config, initial)
        child = self.adapter(roots=initial, config=config)
        def catalog(adapter):
            return {row['root']: row for row in self.tool(adapter, 'shin_projects', {})['projects']}
        before = catalog(child)
        self.assertEqual(sum(row['binding_active'] for row in before.values()), 1)
        args = ('client-connect', '--client', 'command-code', '--config', config)
        plan = self.run_ce(*args, root=other)
        self.run_ce(*args, '--revision', plan['revision'], root=other)
        updated = catalog(child)
        self.assertEqual(set(updated), {*before, str(other)})
        self.assertEqual(updated[str(self.root)], before[str(self.root)])
        self.assertTrue(updated[str(other)]['binding_active'])
        result = self.tool(child, 'shin_query', {'project': updated[str(other)]['project'], 'query': 'readLimit'})
        self.assertTrue(result['ok'], result)
        self.assertIn('return 41;', result['source_context'])
        self.assertEqual(len(self.raw('service-status')['result']['projects']), 2)

        # A restarted client passes the stored arguments on the command line.
        full = [self.root, *stale]
        self.live_config(config, full)
        original = config.read_bytes()
        self.assertEqual(len(catalog(self.adapter(roots=full, config=config))), 64)
        self.assertEqual(len(catalog(self.adapter(roots=full))), 64)
        self.assertEqual(self.run_ce(*args)['status'], 'already-configured')
        failure = self.run_ce(*args, root=other, expected=2)
        self.assertEqual(failure['error']['code'], 'client-config-limit')
        self.assertEqual(config.read_bytes(), original)
        self.live_config(config, [*full, other])
        self.assertFalse(self.tool(child, 'shin_projects', {})['ok'])
        self.assertFalse(self.tool(child, 'shin_status', {'project': updated[str(other)]['project']})['ok'])

    def test_multi_project_live_client_access_without_reconnect(self):
        other=self.base/'added';other.mkdir();(other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        hidden=self.base/'hidden';hidden.mkdir();(hidden/'README.md').write_text('# Hidden\n')
        for root in (other,hidden): self.init(root=root);self.roots.append(root)
        self.start()
        config=self.base/'agent.json';neighbor=self.base/'neighbor.json'
        self.live_config(config,[self.root]);self.live_config(neighbor,[self.root])
        child=self.adapter(config=config);separate=self.adapter(config=neighbor)
        initial=self.tool(child,'shin_projects',{})
        self.assertEqual(initial['scope'],'explicit-client-settings')
        a=initial['projects'][0]['project'];self.assertEqual(len(initial['projects']),1)
        # This is the normal reviewed writer, while both MCP processes stay alive.
        plan=self.run_ce('client-connect','--client','command-code','--config',config,root=other)
        self.assertFalse(plan['restart_required'])
        self.run_ce('client-connect','--client','command-code','--config',config,'--revision',plan['revision'],root=other)
        catalog=self.tool(child,'shin_projects',{})
        handles={r['root']:r['project'] for r in catalog['projects']}
        self.assertEqual(set(handles),{str(self.root),str(other)});self.assertEqual(handles[str(self.root)],a)
        self.assertEqual(len(self.tool(separate,'shin_projects',{})['projects']),1)
        b=handles[str(other)]
        query=self.tool(child,'shin_query',{'project':b,'query':'readLimit'})
        self.assertTrue(query['ok'],query);self.assertIn('return 99;',query['source_context'])
        read=self.tool(child,'shin_read',{'project':b,'path':'limits.js','snapshot':query['mcp_snapshot']})
        self.assertTrue(read['ok'],read)
        self.live_config(config,[other])
        self.assertEqual(self.tool(child,'shin_status',{'project':a})['error']['code'],'mcp-project-denied')
        self.assertEqual(self.tool(child,'shin_projects',{})['projects'][0]['project'],b)
        self.live_config(config,[self.root,other])
        renewed=self.tool(child,'shin_projects',{})['projects'][0]['project']
        self.assertNotEqual(renewed,a)
        self.live_config(config,[self.root,other],enabled=False)
        self.assertEqual(self.tool(child,'shin_projects',{})['projects'],[])
        self.assertEqual(self.tool(child,'shin_status',{'project':b})['error']['code'],'mcp-project-denied')
        self.assertIsNone(child.poll());self.assertIsNone(separate.poll())

    def test_live_config_rechecks_bytes_and_binary_alias(self):
        config = self.base / 'agent.json'
        alias = self.base / 'adapter'
        alias.symlink_to(MCP)
        self.live_config(config, [self.root])
        data = json.loads(config.read_text())
        data['mcpServers']['shin']['command'] = str(alias)
        config.write_text(json.dumps(data))
        child = self.adapter(config=config)

        def catalog():
            return self.tool(child, 'shin_projects', {})

        first = catalog()['projects'][0]
        self.assertEqual(catalog()['projects'], [first])
        stamp = config.stat()
        other = self.root.with_name('x' * len(self.root.name))
        self.assertNotEqual(other, self.root)
        config.write_text(config.read_text().replace(str(self.root), str(other)))
        self.assertEqual(config.stat().st_size, stamp.st_size)
        os.utime(config, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        denied = self.tool(child, 'shin_status', {'project': first['project']})
        self.assertEqual(denied['error']['code'], 'mcp-project-denied')
        config.write_text(json.dumps(data))
        renewed = catalog()['projects'][0]
        self.assertNotEqual(first['project'], renewed['project'])
        alias.unlink()
        alias.symlink_to(config)
        self.assertEqual(catalog()['error']['code'], 'client-access-unavailable')
        alias.unlink()
        alias.symlink_to(MCP)
        self.assertNotEqual(catalog()['projects'][0]['project'], renewed['project'])

    def test_queued_query_rechecks_grant_before_service_dispatch(self):
        other = self.base / 'other'
        other.mkdir()
        (other / 'README.md').write_text('# Other\n')
        self.init(root=other)
        config = self.base / 'agent.json'
        self.live_config(config, [self.root, other])
        listener = self.delayed_service()
        child = self.adapter(config=config)
        first, second = self.tool(child, 'shin_projects', {})['projects']
        held = [self.pending_query(child, listener, project=first['project']) for _ in range(2)]
        queued = self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': {
            'project': second['project'], 'query': 'readLimit'}})
        # A control call completes after the reader has enqueued the query.
        self.assertIn('result', self.rpc(child, 'ping', {}, timeout=2))
        self.assertEqual(select.select([listener], [], [], 0.1)[0], [])
        self.live_config(config, [self.root])
        for request, connection in held:
            self.notify_cancel(child, request)
            self.assertEqual(connection.recv(1), b'')
            self.response(child, request, timeout=2)
        rejected = self.response(child, queued, timeout=2)['result']
        self.assertEqual(json.loads(rejected['content'][0]['text'])['error']['code'], 'mcp-project-denied')
        self.assertEqual(select.select([listener], [], [], 0.1)[0], [])
        self.assertEqual(self.tool(child, 'shin_projects', {})['projects'], [first])

    def test_multi_project_live_access_revoked_during_reply_discards_body(self):
        other=self.base/'other';other.mkdir();(other/'README.md').write_text('# Other\n');self.init(root=other)
        listener=self.delayed_service();config=self.base/'agent.json';self.live_config(config,[self.root,other])
        child=self.adapter(config=config)
        handle=self.tool(child,'shin_projects',{})['projects'][0]['project']
        request_id=self.send(child,'tools/call',{'name':'shin_query','arguments':{'project':handle,'query':'readLimit'}})
        connection,_=listener.accept();self.addCleanup(connection.close);connection.settimeout(2)
        request=self.receive(connection)
        self.live_config(config,[other])
        reply={k:request[k] for k in ('schema_version','request_id','observer_version','core_version')}
        reply.update({'ok':True,'result':{'ok':True,'root':str(self.root),'source_context':'must-not-escape',
                                        'snapshot_id':'fnv1a64:0123456789abcdef'}})
        connection.sendall((json.dumps(reply)+'\n').encode())
        response=self.response(child,request_id)['result'];self.assertTrue(response['isError'])
        self.assertEqual(json.loads(response['content'][0]['text'])['error']['code'],'mcp-project-denied')
        self.assertNotIn('must-not-escape',json.dumps(response))

    def test_managed_call_target_is_not_chosen_by_popularity(self):
        for name in ('east', 'west'):
            (self.root / f'{name}.ts').write_text('export function shipParcel() { return 1 }\n')
        for i, name in enumerate(('east', 'east', 'west')):
            (self.root / f'client{i}.ts').write_text(
                f"import {{shipParcel}} from './{name}'\nexport function run() {{ return shipParcel() }}\n")
        self.init()
        self.start()
        child = self.adapter()
        both = self.tool(child, 'shin_query', {'query': 'Show callers for shipParcel'})
        summary = both['context_result']
        self.assertNotIn('call_usage', summary)
        ambiguity = summary['call_ambiguity']
        self.assertEqual(ambiguity['status'], 'ambiguous')
        self.assertEqual([(group['path'], group['sites_found']) for group in ambiguity['groups']],
                         [('east.ts', 2), ('west.ts', 1)])
        self.assertNotIn('declared-reference-site', both['source_context'])
        for name, expected in (('east', 2), ('west', 1)):
            scoped = self.tool(child, 'shin_query', {'query': f'Show callers for shipParcel in {name}.ts'})
            summary = scoped['context_result']
            self.assertEqual(summary['source_basis'], 'static-reference-examples')
            self.assertEqual([v['sites_found'] for v in summary['call_usage']], [expected])

    def test_managed_reference_scope_and_intent(self):
        from source_query_test import decode_source_view
        for name in ('east', 'west'):
            (self.root / f'{name}.ts').write_text(f'export function shipParcel() {{ return "{name}" }}\n')
        (self.root / 'tools.ts').write_text('export function read() { return 7 }\n')
        (self.root / 'run.ts').write_text(
            "import {shipParcel} from './east'\nimport {read} from './tools'\n"
            "export function run(){ read(); return shipParcel() }\n")
        (self.root / 'callback.ts').write_text(
            "import {shipParcel} from './east'\nexport function cb(){ subscribe(shipParcel) }\n")
        (self.root / 'importOnly.ts').write_text("import {shipParcel} from './east'\n")
        (self.root / 'indirect.ts').write_text("import {run} from './run'\nexport function relay(){return run()}\n")
        self.init()
        self.start()
        child = self.adapter()

        def query(question):
            reply = self.tool(child, 'shin_query', {'query': question})
            self.assertTrue(reply['ok'], reply.get('error'))
            _, locators, _, receipt = decode_source_view(reply['source_context'].encode())
            self.assertTrue(receipt['shown'])
            sites = [locators[i] for i in receipt['shown']
                     if locators[i]['range_origin'] == 'declared-reference-site']
            return reply['context_result'], locators, sites

        for question, symbol, owner, kind, site in (
            ('Who calls shipParcel in east.ts?', 'shipParcel', 'east.ts', 'source-call', 'run.ts'),
            ('Who calls read in tools.ts?', 'read', 'tools.ts', 'source-call', 'run.ts'),
            ('Where is shipParcel used as an argument?', 'shipParcel', 'east.ts', 'source-callback', 'callback.ts'),
            ('Where is shipParcel in east.ts passed as a callback?', 'shipParcel', 'east.ts', 'source-callback', 'callback.ts'),
        ):
            with self.subTest(question=question):
                summary, locators, sites = query(question)
                self.assertEqual(summary['source_basis'], 'static-reference-examples')
                key = 'call_usage' if kind == 'source-call' else 'function_value_usage'
                self.assertEqual([k for k in summary if k.endswith('_usage')], [key])
                usage, = summary[key]
                self.assertEqual((usage['symbol'], locators[usage['declaration_source']]['path'],
                                  usage['sites_found'], usage['sites_shown']), (symbol, owner, 1, 1))
                self.assertEqual([(s['relation_kind'], s['path']) for s in sites], [(kind, site)])

        for question in (
            'Show callers for shipParcel in west.ts', 'Who calls shipParcel in missing.ts?',
            'Where is shipParcel in west.ts passed as a callback?', 'Who cannot call shipParcel?',
            'Show indirect callers for shipParcel', 'Who calls shipParcel outside run.ts?',
            'Show callers of shipParcel and read', 'Show callers for `shipParcel` or `read`',
            'Which files import shipParcel?', 'Which files import shipParcel from east.ts?',
        ):
            with self.subTest(question=question):
                summary, _, sites = query(question)
                self.assertEqual(summary['source_basis'], 'search-candidates')
                self.assertFalse(any(k.endswith('_usage') for k in summary))
                self.assertFalse(any(s['relation_kind'] in ('source-call', 'source-callback') for s in sites))

    def test_managed_local_callers_and_function_values(self):
        (self.root / 'actions.tsx').write_text(
            "export const saveEntry = () => 1;\n"
            "const apply = () => saveEntry();\n"
            "export const Panel = () => <button onClick={saveEntry}>{apply()}</button>;\n"
            "export function unrelated() {return 2}\n")
        (self.root / 'screen.tsx').write_text(
            "import {Panel, saveEntry as fn, unrelated} from './actions';\n"
            "export const Screen = () => <Panel/>;\n"
            "export function register(){listen(fn)}\n"
            "export function noise(){unrelated()}\n")
        (self.root / 'broken.ts').write_text("export function saveEntry(\n")
        (self.root / 'barrel.ts').write_text("export * from './actions'\nexport * from './broken'\n")
        (self.root / 'uncertain.ts').write_text("import {saveEntry} from './barrel'\nsaveEntry()\n")
        self.init()
        self.start()
        child = self.adapter()
        values = self.tool(child, 'shin_query', {'query': 'Where is saveEntry passed as a callback?'})
        use = values['context_result']['function_value_usage'][0]
        self.assertEqual((use['symbol'], use['consumer_files'], use['sites_found']), ('saveEntry', 2, 2))
        self.assertGreater(use['sites_shown'], 0)
        self.assertNotIn('call_usage', values['context_result'])
        calls = self.tool(child, 'shin_query', {'query': 'Who calls saveEntry?'})
        self.assertEqual(calls['context_result']['call_usage'][0]['sites_found'], 1)
        self.assertEqual(calls['context_result']['source_basis'], 'static-reference-examples')
        general = self.tool(child, 'shin_query', {'query': 'What does saveEntry return to the caller?'})
        summary = general['context_result']
        self.assertNotIn('call_usage', summary)
        self.assertEqual(summary['source_basis'], 'search-candidates')
        self.assertFalse(summary['answer_assessed'])
        self.assertIn('TEXT', summary['guidance'])
        from source_query_test import decode_source_view
        path = self.tool(child, 'shin_query', {
            'query': 'How does Panel in actions.tsx reach saveEntry in actions.tsx:1?'})
        trace = path['context_result']['call_path']
        self.assertEqual(trace['status'], 'observed')
        self.assertFalse(trace['runtime_reachability_proven'])
        self.assertTrue(trace['all_fragments_shown'])
        self.assertEqual([(s['caller'], s['callee']) for s in trace['steps']],
                         [('Panel', 'apply'), ('apply', 'saveEntry')])
        _, _, lines, _ = decode_source_view(path['source_context'].encode())
        self.assertIn(b'apply()', lines[trace['steps'][0]['source']])
        self.assertIn(b'saveEntry()', lines[trace['steps'][1]['source']])
        self.assertIn(b'const saveEntry', lines[trace['target_source']])
        self.assertEqual(path['context_result']['source_basis'], 'static-reference-examples')
        self.assertEqual(path['document_context']['query_coverage']['scope'], 'verified-call-path')
        self.assertFalse(path['document_context']['evidence'])
        miss = self.tool(child, 'shin_query', {'query': 'Trace saveEntry in actions.tsx to Panel in actions.tsx'})
        self.assertEqual(miss['context_result']['call_path']['status'], 'not-observed')
        self.assertEqual(miss['document_context']['command'], 'brief')
        for question in ('What does apply call?', 'Which functions are invoked by apply?'):
            callees = self.tool(child, 'shin_query', {'query': question})
            self.assertNotIn('call_usage', callees['context_result'])
            _, locators, bodies, receipt = decode_source_view(callees['source_context'].encode())
            targets = [i for i in receipt['shown'] if locators[i].get('relation_kind') == 'source-call']
            self.assertEqual([locators[i]['target_symbol'] for i in targets], ['saveEntry'])
            self.assertIn(b'const saveEntry', bodies[targets[0]])
        negative = self.tool(child, 'shin_query', {'query': 'Which functions do not call saveEntry?'})
        self.assertNotIn('call_usage', negative['context_result'])
        args = {'snapshot': calls['snapshot_id'], 'path': 'actions.tsx'}
        view = self.tool(child, 'shin_inspect', dict(args, symbol='saveEntry'))['source_inventory']
        impact = view['relation_page']['impact']
        self.assertEqual((impact['call_sites'], impact['callback_arguments'], impact['jsx_function_props']), (1, 1, 1))
        self.assertEqual((impact['same_file_sites'], view['relation_page']['total']), (2, 3))
        self.assertEqual([step['symbol'] for step in impact['chains']['examples'][-1]], ['apply', 'Panel', 'Screen'])
        self.assertFalse(impact['chains']['runtime_reachability_proven'])
        uncertain = self.tool(child, 'shin_inspect', dict(args, path='uncertain.ts'))['source_inventory']
        self.assertEqual(uncertain['relation_page']['unresolved_in_file']['partial-module'], 1)

    def test_managed_constrained_questions_keep_delivered_evidence(self):
        from source_query_test import decode_source_view

        (self.root / 'hooks.ts').write_text('export function refresh() { return 42 }\n'
                                            'export function discard() { return 7 }\n')
        (self.root / 'flows.spec.ts').write_text(
            'import { refresh, discard } from "./hooks";\nexport function open() { return refresh(); }\n'
            + '// padding\n' * 140 + 'export function close() { return discard(); }\n')
        (self.root / 'theme.css').write_text(
            '/* save button border warm tone */\n[data-kind="save"] .save:hover { border-color: orange; }\n'
            + '/* ' + 'x' * 970 + ' */\n\n.menu:hover { border-color: purple; }\n'
            + '[title=".save:hover"] { border-color: red; }\n')
        self.init()
        self.start()
        child = self.adapter()

        def delivered(question, path):
            result = self.tool(child, 'shin_query', {'query': question})
            _, sources, bodies, _ = decode_source_view(result['source_context'].encode())
            return [body for i, body in bodies.items() if sources[i]['path'] == path], sources

        for clause in ('refresh and discard', 'refresh or discard', 'refresh via an indirect call'):
            texts, records = delivered(f'Which flows tests call {clause}?', 'flows.spec.ts')
            self.assertFalse(any(row['range_origin'] == 'call-site-window' for row in records.values()))
            if 'discard' in clause:
                self.assertIn(b'return refresh();', b''.join(texts))
                self.assertIn(b'return discard();', b''.join(texts))
        styles, _ = delivered('Which CSS rule in theme.css styles the .save:hover button border?', 'theme.css')
        self.assertIn(b'.save:hover { border-color: orange;', styles[0])
        self.finish_adapter(child)

    def test_contract_comparison_rechecks_both_grants_before_reply(self):
        self.check_contract_grants(lookup=False)

    def test_contract_lookup_rechecks_both_grants_before_reply(self):
        self.check_contract_grants(lookup=True)

    def test_contract_comparison_rechecks_explicit_schema_grant_before_reply(self):
        self.check_contract_grants(lookup=False, via=True)

    def check_contract_grants(self, lookup, via=False):
        peer = self.base / 'peer'
        peer.mkdir()
        (peer / 'README.md').write_text('# Peer\n')
        self.init(root=peer)
        roots = [self.root, peer]
        if via:
            schema = self.base / 'schema'
            schema.mkdir()
            (schema / 'README.md').write_text('# Contract\n')
            self.init(root=schema)
            roots.append(schema)
        listener = self.delayed_service()
        config = self.base / 'agent.json'
        self.live_config(config, roots)
        child = self.adapter(config=config)
        handle = {r['root']: r['project'] for r in self.tool(child, 'shin_projects', {})['projects']}
        token = 'fnv1a64:0123456789abcdef'

        def selection(root):
            project = handle[str(root)]
            return {'project': project, 'snapshot': project + '/' + token, 'path': 'client.ts'}

        target = selection(peer)
        if lookup:
            target.pop('path')
        if via:
            target['openapi'] = dict(selection(schema), path='routes.yaml')
        request_id = self.send(child, 'tools/call', {'name': 'shin_inspect', 'arguments':
                               dict(selection(self.root), compare_contracts=target)})
        key = (dict(protocol='http', role='client', method='GET', name='/alerts') if via else
               dict(protocol='kafka', role='producer', name='alerts'))
        for root in roots:
            connection, request = self.accept_service_request(listener)
            self.assertEqual(request['command'], 'inspect')
            self.assertEqual(request['root'], str(root))
            if root == roots[-1]:
                if lookup:
                    self.assertEqual(request['path'], '')
                    self.assertEqual(request['analysis'], {'view': 'contract-lookup', 'keys': [key]})
                self.live_config(config, [self.root, peer] if via else [peer])
            reply = {k: request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
            reply.update(ok=True, result={'ok': True, 'root': str(root), 'snapshot_id': token,
                'source_inventory': {'path': request['path'], 'snapshot_id': token, 'live_source_verified': True,
                                     'analysis': {'view': request['analysis']['view'], 'offset': 0, 'remaining': 0,
                                                  'items': [dict(key, line=23)] if root == self.root else [],
                                                  'gaps': ['withheld-peer-data']}}})
            connection.sendall((json.dumps(reply) + '\n').encode())
            connection.close()
        result = self.response(child, request_id)['result']
        self.assertEqual(json.loads(result['content'][0]['text'])['error']['code'], 'mcp-project-denied')
        self.assertNotIn('withheld-peer-data', json.dumps(result))

    def test_managed_http_methods_before_paging_and_annotation_shadowing(self):
        api, spec = self.base / 'api', self.base / 'schema'
        api.mkdir()
        spec.mkdir()
        self.roots.extend((api, spec))
        # Different verbs on the same path must not displace the last
        # matching site. Exercise both directions and independent OpenAPI.
        (self.root / 'requests.ts').write_text(
            ''.join(f"function save{i}(){{return fetch('/items', {{method:'POST'}});}}\n" for i in range(16))
            + "function list(){return fetch('/items');}\n")
        (self.root / 'single.ts').write_text("fetch('/items');\n")
        (api / 'Many.java').write_text('class Many {\n' + ''.join(
            f' @PostMapping("/items") void save{i}() {{}}\n' for i in range(16)) +
            ' @GetMapping("/items") void list() {}\n}\n')
        (api / 'One.java').write_text('class One { @GetMapping("/items") void list() {} }\n')
        (spec / 'openapi.yaml').write_text('openapi: 3.0.1\npaths:\n  /items:\n    get:\n      operationId: items\n')
        local = '@interface GetMapping {}\n'
        api_type = '@RequestMapping("/items") class Store { @GetMapping void list() {} }\n'
        for name, text in [('Before', local + api_type), ('After', api_type + local),
                           ('Full', local + api_type.replace('@GetMapping', '@org.springframework.web.bind.annotation.GetMapping'))]:
            (api / (name + '.java')).write_text('import org.springframework.web.bind.annotation.RequestMapping;\n' + text)
        for root in self.roots:
            self.init(root=root)
        self.start()
        child = self.adapter(roots=self.roots)
        refs = {}
        for row in self.tool(child, 'shin_projects', {})['projects']:
            result = self.tool(child, 'shin_query', {'project': row['project'], 'query': 'items'})
            refs[Path(row['root'])] = dict(project=row['project'], snapshot=result['mcp_snapshot'])

        def compare(root, source, other, filename):
            target = dict(refs[other], path=filename, openapi=dict(refs[spec], path='openapi.yaml'))
            result = self.tool(child, 'shin_inspect', dict(refs[root], path=source, compare_contracts=target))
            self.assertTrue(result['ok'], result)
            return result['contract_comparison']

        for root, source, peer, path, line in [(self.root, 'single.ts', api, 'Many.java', 18),
                                               (api, 'One.java', self.root, 'requests.ts', 17),
                                               (self.root, 'single.ts', api, 'Full.java', 3)]:
            report = compare(root, source, peer, path)
            self.assertEqual((report['observed_pairs'], report['peer_remaining']), (1, 0), report)
            self.assertEqual(report['http_routes'][0]['status'], 'static-candidate')
            self.assertEqual(report['matches'][0]['peer_line'], line)
        for filename in ('Before.java', 'After.java'):
            report = compare(self.root, 'single.ts', api, filename)
            self.assertEqual(report['matches'], [])
            self.assertEqual(report['http_routes'][0]['steps'][2]['state'], 'not-observed')
        self.finish_adapter(child)

    def test_managed_http_route_evidence_and_ambiguity(self):
        api, spec, competing = (self.base / name for name in ('api', 'schema', 'competing'))
        route = '/shipping/parcels'
        schema = 'openapi: 3.0.1\npaths:\n  /shipping/parcels:\n    get:\n      operationId: parcels\n'
        handler = ('@RequestMapping("/shipping") class ParcelApi {\n'
                   '    @GetMapping("/parcels") String list() { return ""; }\n}\n')
        # A matching operation may appear after both the ordinary YAML
        # observation cap and an unrelated first page of HTTP operations.
        large = ('openapi: 3.1.0\ncomponents:\n  schemas:\n' +
                 ''.join(f'    Box{i}: {{type: object}}\n' for i in range(600)) +
                 'paths:\n' + ''.join(f'  /other{i}:\n    get: {{}}\n' for i in range(20)) +
                 '  /shipping/parcels:\n    get: {}\n    post: {}\n')
        sources = {
            self.root: {'client.ts': 'export const parcels = () => fetch("/shipping/parcels");\n',
                        'bulk.ts': 'fetch("/shipping/bulk");\n',
                        'different.ts': 'fetch("/shipping/export");\n',
                        'crowded.ts': 'fetch("/shipping/parcels");\n' * 6 + 'fetch("/shipping/next");\n',
                        'hint.ts': 'request("/shipping/parcels");\n'},
            api: {'ParcelApi.java': handler, 'openapi.yaml': schema,
                  'Export.java': 'class Export { @PostMapping("/shipping/export") void create() {} }\n',
                  'Next.java': 'class Next { @GetMapping("/shipping/next") void list() {} }\n',
                  'Post.java': 'class Post { @PostMapping("/shipping/parcels") void create() {} }\n'},
            spec: {'external.yaml': schema, 'wrong.yaml': schema.replace('get:', 'post:'), 'large.yaml': large},
            competing: {'ParcelApi.java': handler, 'Elsewhere.java': handler.replace('ParcelApi', 'Elsewhere'),
                        'openapi.yaml': schema,
                        'Several.java': 'class Several {\n' + ''.join(
                            f' @GetMapping("/shipping/bulk") void read{i}() {{}}\n' for i in range(7)) + '}\n'}
        }
        for root, files in sources.items():
            if root != self.root:
                root.mkdir()
                self.roots.append(root)
            for filename, text in files.items():
                (root / filename).write_text(text)
            self.init(root=root)
        self.start()
        child = self.adapter(roots=self.roots)
        catalog = self.tool(child, 'shin_projects', {})['projects']
        refs = {}
        for row in catalog:
            result = self.tool(child, 'shin_query', {'project': row['project'], 'query': 'shipping parcels'})
            refs[Path(row['root'])] = {'project': row['project'], 'snapshot': result['mcp_snapshot']}

        def compare(root, path, target, expected=route):
            args = dict(refs[root], path=path, compare_contracts=target)
            result = self.tool(child, 'shin_inspect', args)
            self.assertTrue(result['ok'], result)
            self.assertEqual(result['mcp_snapshot'], refs[root]['snapshot'])
            report = result['contract_comparison']
            self.assertFalse(report['runtime_verified'] or report['exhaustive'])
            self.assertEqual(report['status'], 'compared')
            self.assertEqual(len(report['http_routes']), 1, report)
            trace = report['http_routes'][0]
            self.assertEqual(trace['name'], expected)
            self.assertEqual([step['role'] for step in trace['steps']], ['client', 'operation', 'handler'])
            return report, trace

        report, trace = compare(self.root, 'client.ts', refs[api])
        self.assertEqual(trace['status'], 'static-candidate', report)
        self.assertEqual(trace['method'], 'GET')
        self.assertEqual([(s['side'], s['line']) for s in trace['steps']],
                         [('local', 1), ('peer', 4), ('peer', 2)])
        self.assertEqual([s['path'] for s in trace['steps'][1:]], ['openapi.yaml', 'ParcelApi.java'])
        self.assertTrue(all(m['direction'] == 'local-to-peer' for m in report['matches']))
        self.assertNotIn('Post.java', json.dumps(report))
        mismatch, trace = compare(self.root, 'different.ts', refs[api], '/shipping/export')
        self.assertFalse(mismatch['matches'])
        self.assertEqual(trace['status'], 'method-conflict')
        self.assertEqual(trace['steps'][2]['state'], 'different-method')
        crowded = self.tool(child, 'shin_inspect', dict(refs[self.root], path='crowded.ts',
                                                        compare_contracts=refs[api]))['contract_comparison']
        self.assertTrue(crowded['truncated'])
        self.assertEqual(len(crowded['matches']), 6)
        self.assertEqual(crowded['http_routes'][1]['steps'][2]['state'], 'not-shown')
        self.assertNotIn('Next.java', json.dumps(crowded))
        named = dict(refs[api], path='ParcelApi.java')
        operation = dict(refs[spec], path='external.yaml')
        separate, trace = compare(self.root, 'client.ts', dict(named, openapi=operation))
        self.assertEqual(trace['status'], 'static-candidate')
        self.assertEqual(trace['steps'][1]['side'], 'openapi')
        self.assertEqual({k: separate['openapi'][k] for k in operation}, operation)
        late = dict(operation, path='large.yaml')
        ordinary = self.tool(child, 'shin_inspect', dict(late, view='contracts'))['source_inventory']['analysis']
        self.assertEqual((len(ordinary['items']), ordinary['remaining']), (16, 6))
        after, trace = compare(self.root, 'client.ts', dict(named, openapi=late))
        self.assertEqual((trace['status'], trace['steps'][1]['line']), ('static-candidate', 646))
        self.assertEqual(after['openapi']['remaining'], 0)
        _, trace = compare(self.root, 'hint.ts', dict(named, openapi=late))
        self.assertEqual(trace['steps'][1]['methods'], ['GET', 'POST'])
        self.assertEqual(trace['status'], 'ambiguous')
        _, trace = compare(self.root, 'client.ts', dict(named, openapi=dict(refs[api], path='openapi.yaml')))
        self.assertEqual(trace['status'], 'static-candidate')
        reverse, trace = compare(api, 'ParcelApi.java', dict(refs[self.root], path='client.ts', openapi=operation))
        self.assertEqual([s['side'] for s in trace['steps']], ['peer', 'openapi', 'local'])
        self.assertEqual(reverse['matches'][0]['direction'], 'peer-to-local')
        _, trace = compare(self.root, 'client.ts', named)
        self.assertEqual(trace['steps'][1]['state'], 'not-observed')
        self.assertEqual(trace['status'], 'incomplete')
        _, trace = compare(self.root, 'client.ts', dict(named, openapi=dict(operation, path='wrong.yaml')))
        self.assertEqual(trace['steps'][1]['state'], 'different-method')
        self.assertEqual(trace['status'], 'method-conflict')
        _, trace = compare(self.root, 'hint.ts', dict(named, openapi=dict(operation, path='wrong.yaml')))
        self.assertEqual(trace['status'], 'method-conflict')
        mismatch, trace = compare(self.root, 'client.ts', dict(refs[api], path='Post.java', openapi=operation))
        self.assertEqual(mismatch['matches'], [])
        self.assertEqual(trace['steps'][2]['state'], 'different-method')
        self.assertNotEqual(trace['status'], 'static-candidate')
        _, trace = compare(self.root, 'client.ts', refs[competing])
        self.assertEqual(trace['status'], 'ambiguous')
        self.assertEqual(trace['steps'][2], {'role': 'handler', 'state': 'ambiguous', 'sites': 2})
        many, trace = compare(self.root, 'bulk.ts', refs[competing], '/shipping/bulk')
        self.assertEqual((len(many['matches']), many['observed_pairs'], many['truncated']), (6, 7, True))
        self.assertEqual(trace['steps'][2], {'role': 'handler', 'state': 'ambiguous', 'sites': 7})
        _, trace = compare(self.root, 'hint.ts', refs[api])
        self.assertNotEqual(trace['status'], 'static-candidate')
        for bad in ({}, dict(operation, snapshot=refs[api]['snapshot']), dict(operation, extra=True),
                    dict(operation, project='p'+'0'*64), dict(operation, path='../external.yaml')):
            result = self.tool(child, 'shin_inspect', dict(refs[self.root], path='client.ts',
                                                           compare_contracts=dict(named, openapi=bad)))
            self.assertFalse(result['ok'])
            self.assertNotIn('source_inventory', result)
            self.assertNotIn('contract_comparison', result)

        # Hold only the peer. The other source slot stays available to a
        # third project. After publication, the old peer token must fail.
        workspace = self.home / 'projects' / hashlib.sha256(str(api).encode()).hexdigest()
        args = dict(refs[self.root], path='client.ts', compare_contracts=refs[api])
        with (workspace / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (api / 'ParcelApi.java').write_text(handler.replace('/parcels', '/archived'))
            self.wait_service_state(lambda s: all(p['root'] != str(api) for p in s['qualified_projects']))
            request_id = self.send(child, 'tools/call', {'name': 'shin_inspect', 'arguments': args})
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
            live = self.tool(child, 'shin_inspect', dict(operation, view='contracts'))
            self.assertEqual(live['mcp_snapshot'], operation['snapshot'])
            result = json.loads(self.response(child, request_id)['result']['content'][0]['text'])
            self.assertTrue(result['ok'], result)
            self.assertEqual(result['contract_comparison']['status'], 'unavailable')
            self.assertEqual(result['contract_comparison']['matches'], [])
            self.assertNotIn('ParcelApi.java', json.dumps(result))
            self.assertEqual(result['mcp_snapshot'], args['snapshot'])
            self.assertEqual(result['source_inventory']['analysis']['items'][0]['role'], 'client')
        self.wait_service_state(lambda s: any(p['root'] == str(api) for p in s['qualified_projects']), timeout=12)
        stale = self.tool(child, 'shin_inspect', args)
        self.assertEqual(stale['error']['code'], 'source-snapshot-mismatch')
        self.assertNotIn('source_inventory', stale)
        new = self.tool(child, 'shin_query', {'project': refs[api]['project'], 'query': 'archived'})
        self.assertNotEqual(new['mcp_snapshot'], refs[api]['snapshot'])
        _, trace = compare(self.root, 'client.ts', dict(refs[api], snapshot=new['mcp_snapshot']))
        self.assertNotEqual(trace['status'], 'static-candidate')

    def test_contract_peer_wait_keeps_only_rechecked_local_evidence(self):
        peer = self.base / 'api'
        peer.mkdir()
        (peer / 'README.md').write_text('# Service\n')
        self.init(root=peer)
        listener = self.delayed_service()
        config = self.base / 'agent.json'
        self.live_config(config, [self.root, peer])
        child = self.adapter(config=config)
        handle = {r['root']: r['project'] for r in self.tool(child, 'shin_projects', {})['projects']}
        token = 'fnv1a64:0123456789abcdef'
        local = {'project': handle[str(self.root)], 'snapshot': handle[str(self.root)] + '/' + token, 'path': 'client.ts'}
        target = {'project': handle[str(peer)], 'snapshot': handle[str(peer)] + '/' + token}
        def respond(root, error=None, revoke=False):
            connection, request = self.accept_service_request(listener)
            self.assertEqual(request['root'], str(root))
            self.assertEqual(request['snapshot'], token)
            reply = {k: request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
            if error:
                reply.update(ok=False, error={'code': error, 'message': 'private-peer-information'})
            else:
                item = dict(protocol='kafka', role='producer', name='shipping', line=3) if outcome == 'broker' else \
                    dict(protocol='http', role='client', name='/shipping', method='GET', line=3)
                reply.update(ok=True, result={'ok': True, 'root': str(root), 'snapshot_id': token,
                    'source_inventory': {'path': request['path'], 'snapshot_id': token, 'live_source_verified': True,
                        'analysis': {'view': 'contracts', 'offset': 0, 'remaining': 0, 'items': [item], 'gaps': []}}})
            if revoke:
                self.live_config(config, [self.root])
            connection.sendall((json.dumps(reply)+'\n').encode())
            connection.close()

        for outcome in ('broker', 'pending', 'changed', 'stale-peer', 'denied'):
            local['path'] = 'Send.java' if outcome == 'broker' else 'client.ts'
            request_id = self.send(child, 'tools/call', {'name':'shin_inspect',
                'arguments':dict(local, compare_contracts=target)})
            respond(self.root)
            respond(peer, 'source-snapshot-mismatch' if outcome == 'stale-peer' else 'project-updating',
                    revoke=outcome == 'denied')
            if outcome in ('pending', 'broker', 'changed'):
                respond(self.root, 'source-snapshot-mismatch' if outcome == 'changed' else None)
            reply = json.loads(self.response(child, request_id)['result']['content'][0]['text'])
            if outcome in ('pending', 'broker'):
                self.assertTrue(reply['ok'], reply)
                self.assertEqual(reply['mcp_snapshot'], local['snapshot'])
                self.assertEqual(reply['source_inventory']['analysis']['items'][0]['line'], 3)
                self.assertEqual(reply['source_inventory']['analysis']['items'][0]['protocol'],
                                 'kafka' if outcome == 'broker' else 'http')
                report = reply['contract_comparison']
                self.assertEqual(report['status'], 'unavailable')
                self.assertEqual(report['unavailable_side'], 'peer')
                self.assertEqual(report['reason'], 'project-updating')
                self.assertEqual(report['matches'], [])
                self.assertIsNone(report['observed_pairs'])
                self.assertNotIn('flows', report)
                self.assertNotIn('http_routes', report)
                self.assertTrue(report['truncated'])
                self.assertNotIn('private-peer-information', json.dumps(reply))
            else:
                self.assertEqual(reply['error']['code'], 'mcp-project-denied' if outcome == 'denied'
                                 else 'source-snapshot-mismatch')
                self.assertNotIn('source_inventory', reply)
                self.assertNotIn('contract_comparison', reply)

    def test_managed_java_topic_identity_and_listener_registration(self):
        peer = self.base / 'inbound'
        peer.mkdir()
        producer = '''import depot.shared.Channels;
import broker.MessageTemplate;
class Send {
    private final MessageTemplate<String> sender;
    void dispatch(String body) {
        sender.sendRequest(Channels.ITEMS, body);
        sender.sendRequest(Channels.scoped(body), body);
    }
    void shadowed(Other Channels) { sender.sendRequest(Channels.WRONG, "x"); }
}'''
        consumer = '''import depot.shared.Channels;
import org.springframework.kafka.listener.ContainerProperties;
class Receive extends ContainerProperties {
    Receive(Handler input) {
        super(Channels.ITEMS.name().toString());
        Listener listener = new Listener(input);
        setMessageListener(listener);
    }
}'''
        invalid = {
            'Different.java': consumer.replace('depot.shared.', 'other.shared.'),
            'Pretend.java': consumer.replace('org.springframework.kafka.listener.', 'other.'),
            'Dynamic.java': consumer.replace('ITEMS.name()', 'ITEMS.forRegion(env).name()'),
            'Bound.java': consumer.replace('Handler input', 'Other Channels, Handler input'),
            'NoListener.java': consumer.replace('setMessageListener(listener);', ''),
            'Conditional.java': consumer.replace('setMessageListener', 'if (flag) setMessageListener'),
            'Twice.java': consumer.replace('setMessageListener(listener);', 'setMessageListener(listener); setMessageListener(input);'),
            'Override.java': consumer.replace('    Receive(Handler', '    void setMessageListener(Listener l) {}\n    Receive(Handler'),
            'Foreign.java': consumer.replace('setMessageListener(listener)', 'other.setMessageListener(listener)'),
            'Ambiguous.java': consumer.replace('import depot.shared.Channels;', 'import depot.shared.Channels; import other.Channels;'),
            'Literal.java': consumer.replace('Channels.ITEMS.name().toString()', '"depot.shared.Channels.ITEMS"'),
        }
        (self.root / 'Send.java').write_text(producer)
        # The import and reference need not share an index partition.
        (peer / 'Receive.java').write_text(consumer.replace('class Receive', '// section\n' * 600 + 'class Receive'))
        for name, source in invalid.items():
            (peer / name).write_text(source)
        self.init()
        self.init(root=peer)
        self.roots.append(peer)
        self.start()
        client = self.adapter(roots=self.roots)
        refs = {}
        for row in self.tool(client, 'shin_projects', {})['projects']:
            q = self.tool(client, 'shin_query', dict(project=row['project'], query='Channels ITEMS'))
            refs[Path(row['root'])] = dict(project=row['project'], snapshot=q['mcp_snapshot'])
        left, right = dict(refs[self.root], path='Send.java'), dict(refs[peer], path='Receive.java')
        for a, b, outgoing in [(left, right, True), (right, left, False)]:
            for automatic in (False, True):
                target = {k: v for k, v in b.items() if not automatic or k != 'path'}
                result = self.tool(client, 'shin_inspect', dict(a, compare_contracts=target, diagnostic=True))
                self.assertTrue(result['ok'], result)
                c = result['contract_comparison']
                self.assertEqual(c['observed_pairs'], 1, c)
                times = c['phase_ms']
                for key in ('matching', 'grant_rechecks', 'handler'):
                    self.assertGreaterEqual(times[key], 0)
                for side in ('local', 'peer'):
                    self.assertGreater(times[side]['rpc'], 0)
                    self.assertGreaterEqual(times[side]['retrieval'], 0)
                    self.assertNotIn('root', times[side])
                self.assertFalse(c['runtime_verified'] or c['exhaustive'])
                self.assertEqual(c['flows'][0]['status'], 'hint')
                pair, = c['matches']
                self.assertEqual((pair['basis'], pair['name'], pair['hint']),
                                 ('java-topic-symbol', 'depot.shared.Channels.ITEMS', True))
                self.assertEqual(pair['direction'], 'local-to-peer' if outgoing else 'peer-to-local')
                self.assertEqual((pair['local_line'], pair['peer_line']), (6, 605) if outgoing else (605, 6))
                self.assertEqual(pair['peer_listener_line' if outgoing else 'local_listener_line'], 607)
                if automatic:
                    self.assertEqual(pair['peer_path'], b['path'])
                self.assertEqual(len(result['source_inventory']['analysis']['items']), 1)
        for name in invalid:
            r = self.tool(client, 'shin_inspect', dict(left, compare_contracts=dict(right, path=name)))
            self.assertNotIn('phase_ms', r['contract_comparison'])
            self.assertEqual(r['contract_comparison']['matches'], [], name)
        literal = self.tool(client, 'shin_inspect', dict(refs[peer], path='Literal.java', view='contracts'))
        endpoint, = literal['source_inventory']['analysis']['items']
        self.assertEqual((endpoint['protocol'], endpoint['line'], endpoint['listener_line']), ('kafka', 5, 7))
        ambiguous = self.tool(client, 'shin_inspect', dict(refs[peer], path='Twice.java', view='contracts'))
        self.assertIn('unverified-kafka-listener', ambiguous['source_inventory']['analysis']['gaps'])

    def test_managed_contract_flows_and_site_limits(self):
        peer = self.base / 'endpoints'
        peer.mkdir()
        sender = '''import org.springframework.kafka.core.KafkaTemplate;
import org.springframework.jms.core.JmsTemplate;
class Publish {
    void relay(KafkaTemplate<String, String> bus, JmsTemplate jobs) {
        bus.send("parcel.ready", "first");
        bus.send("parcel.ready", "second");
        jobs.convertAndSend("parcel.ready", "task");
    }
}'''

        def listeners(count):
            return ('import org.springframework.kafka.annotation.KafkaListener;\n'
                    'import org.springframework.jms.annotation.JmsListener;\nclass Listeners {\n' +
                    ''.join(f' @KafkaListener(topics="parcel.ready", groupId="same") void listen{i}() {{}}\n'
                            for i in range(count)) +
                    ' @JmsListener(destination="parcel.ready") void run() {}\n}\n')

        local_files = {
            'Publish.java': sender,
            'lookup.sql': 'SELECT * FROM depot.parcels;\n' * 4 + 'SELECT * FROM labels;\n',
            'apps/Depot/queries.rsx': '<SqlQueryUnified id="lookup" resourceName="depot-db" />\n'
                                      '<SqlQueryUnified id="list" resourceName="depot-db" />\n'
                                      '<SqlQueryUnified id="dyn" resourceName={chosen.value} />\n',
            'workflows/Ship/Notify.yml': 'id: Notify\nresourceName: depot-db\nblockData:\n  uuid: notify\n',
            'apps/Depot/bulk.rsx': ''.join(
                f'<SqlQueryUnified id="save{i}" resourceName="other-db" />\n' for i in range(40)) +
                '<SqlQueryUnified id="tail" resourceName="depot-db" />\n',
            'apps/Depot/mixed.rsx': ''.join(
                f'<RESTQuery id="a{i}" type="GET" query="/parcel/item{i}" resourceName="depot-db" />\n'
                for i in range(7)),
            'foreign.sql': 'CREATE TABLE depot.queue (id bigint GENERATED BY DEFAULT AS IDENTITY,\n'
                           'parcel int, CONSTRAINT load_fk FOREIGN KEY (parcel) REFERENCES depot.parcels(id));\n',
            'many.sql': ''.join(f'SELECT * FROM depot.box{i};\n' for i in range(9)),
        }
        peer_files = {
            'Few.java': listeners(2), 'Many.java': listeners(7), 'Overflow.java': listeners(20),
            'Wrong.java': listeners(0).replace('parcel.ready', 'parcel.other'),
            'Endpoints.java': 'class Endpoints {\n' + ''.join(
                f' @GetMapping("/parcel/item{i}") void item{i}() {{}}\n' for i in range(7)) + '}\n',
            'schema.sql': 'CREATE TABLE depot.parcels (id int);\nCREATE TABLE labels (id int);\n'
                          'CREATE TABLE other.parcels (id int);\nCREATE TABLE depot."Parcels" (id int);\n',
            'migration.sql': 'CREATE VIEW depot.parcels AS SELECT 1 AS id;\n',
            'resources/Primary/resource.json': '{\n  "uuid": "depot-db"\n}',
            'resources/Replica/resource.json': '{"uuid":"depot-db"}',
            'resources/Invalid/resource.json': '{"uuid":"depot-db","uuid":"other"}',
            'boxes.sql': ''.join(f'CREATE TABLE depot.box{i} (id int);\n' for i in range(9)),
        }
        for root, files in [(self.root, local_files), (peer, peer_files)]:
            for name, source in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)
            self.init(root=root)
        self.roots.append(peer)
        self.start()
        child = self.adapter(roots=self.roots)
        refs = {}
        for row in self.tool(child, 'shin_projects', {})['projects']:
            reply = self.tool(child, 'shin_query', {'project': row['project'], 'query': 'parcel'})
            refs[Path(row['root'])] = dict(project=row['project'], snapshot=reply['mcp_snapshot'])

        def compare(path, target=None, reverse=False):
            a, b = dict(refs[self.root], path=path), dict(refs[peer])
            if target:
                b['path'] = target
            if reverse:
                a, b = b, a
            result = self.tool(child, 'shin_inspect', dict(a, compare_contracts=b))
            self.assertTrue(result['ok'], result)
            report = result['contract_comparison']
            self.assertEqual(result['mcp_snapshot'], a['snapshot'])
            self.assertEqual({key: report[key] for key in b}, b)
            self.assertFalse(report['exhaustive'] or report['runtime_verified'])
            self.assertLessEqual(len(report['matches']), 6)
            for flow in report.get('flows', []):
                start, end = flow['steps']
                self.assertNotEqual(start['side'], end['side'])
                for number in flow['match_numbers']:
                    self.assertGreaterEqual(number, 1)
                    pair = report['matches'][number - 1]
                    self.assertEqual((pair['protocol'], pair['name']), (flow['protocol'], flow['name']))
                    self.assertEqual(pair['direction'], start['side'] + '-to-' + end['side'])
                    for step in (start, end):
                        self.assertEqual(pair[step['side'] + '_role'], step['role'])
            return report

        for name, line in [('Many.java', 11), ('Overflow.java', 24)]:
            report = compare('Publish.java', name)
            self.assertEqual([p['peer_line'] for p in report['matches'] if p['protocol'] == 'jms'], [line])
            self.assertTrue(report['truncated'])
            self.assertEqual(len(report['matches']), 6)
            kafka, jms = report['flows']
            self.assertEqual(kafka['protocol'], 'kafka')
            self.assertEqual([s['sites'] for s in kafka['steps']], [2, min(15, line - 4)])
            self.assertEqual(kafka['status'], 'incomplete')
            self.assertEqual(len(kafka['match_numbers']), 5)
            self.assertEqual({p['local_line'] for p in report['matches'] if p['protocol'] == 'kafka'}, {5, 6})
            self.assertEqual(len({p['peer_line'] for p in report['matches'] if p['protocol'] == 'kafka'}), 5)
            self.assertEqual(jms['protocol'], 'jms')
            self.assertEqual(report['peer_remaining'], 5 if line == 24 else 0)
        plain = dict(refs[peer], path='Overflow.java', view='contracts')
        first = self.tool(child, 'shin_inspect', plain)['source_inventory']['analysis']
        last = self.tool(child, 'shin_inspect', dict(plain, cursor=first['next_cursor']))['source_inventory']['analysis']
        self.assertEqual([r['line'] for r in first['items'] + last['items']], list(range(4, 25)))

        for reverse in (False, True):
            report = compare('Publish.java', 'Few.java', reverse)
            self.assertEqual(report['observed_pairs'], 5)
            topic, queue = report['flows']
            self.assertEqual([s['sites'] for s in topic['steps']], [2, 2])
            self.assertEqual([s['role'] for s in queue['steps']], ['producer', 'consumer'])
            self.assertEqual([topic['status'], queue['status']], ['static-candidate'] * 2)
            self.assertEqual(len(topic['match_numbers']), 4)
            self.assertEqual(len(queue['match_numbers']), 1)
        absent = compare('Publish.java', 'Wrong.java')
        self.assertEqual(absent['matches'], [])
        self.assertTrue(all(f['status'] == 'incomplete' and f['steps'][1]['state'] == 'not-observed'
                            for f in absent['flows']))

        schema = compare('lookup.sql', 'schema.sql')
        table, unqualified = schema['flows']
        self.assertEqual([s['sites'] for s in table['steps']], [4, 1])
        self.assertEqual((table['name'], table['status']), ('depot.parcels', 'static-candidate'))
        self.assertEqual(unqualified['status'], 'hint')
        self.assertEqual(schema['matches'][unqualified['match_numbers'][0] - 1]['basis'], 'unqualified-name')
        multiple = compare('lookup.sql')
        self.assertEqual(multiple['observed_pairs'], 9)
        self.assertEqual(multiple['flows'][0]['status'], 'ambiguous')
        self.assertEqual(multiple['flows'][0]['steps'][1]['sites'], 2)
        self.assertEqual({p['peer_path'] for p in multiple['matches']}, {'schema.sql', 'migration.sql'})
        reference = compare('foreign.sql', 'schema.sql')
        self.assertEqual([(p['local_line'], p['peer_line']) for p in reference['matches']], [(2, 1)])
        self.assertEqual(reference['flows'][0]['name'], 'depot.parcels')

        app, resource = 'apps/Depot/queries.rsx', 'resources/Primary/resource.json'
        uses = compare(app, resource, True)
        self.assertEqual([s['sites'] for s in uses['flows'][0]['steps']], [2, 1])
        self.assertEqual(uses['flows'][0]['status'], 'static-candidate')
        self.assertTrue(all(p['local_scope'] == 'file' for p in uses['matches']))
        uses = compare(app)
        self.assertEqual(uses['flows'][0]['status'], 'ambiguous')
        self.assertEqual(uses['flows'][0]['steps'][1]['sites'], 2)
        self.assertNotIn('Invalid/resource.json', json.dumps(uses))
        invalid = compare(app, 'resources/Invalid/resource.json')
        self.assertEqual(invalid['peer_gaps'], ['unverified-resource-id'])
        self.assertEqual(invalid['flows'][0]['status'], 'incomplete')
        workflow = compare('workflows/Ship/Notify.yml', resource)
        self.assertEqual(workflow['flows'][0]['status'], 'static-candidate')
        self.assertEqual(workflow['matches'][0]['local_line'], 2)
        self.assertEqual(workflow['matches'][0]['peer_scope'], 'file')
        for reverse in (False, True):
            late = compare('apps/Depot/bulk.rsx', resource, reverse)
            self.assertEqual([p['peer_line' if reverse else 'local_line'] for p in late['matches']], [41])
            self.assertEqual(late['flows'][0]['name'], 'depot-db')
            self.assertEqual(late['flows'][0]['status'], 'static-candidate' if reverse else 'incomplete')
        self.assertEqual(compare('apps/Depot/bulk.rsx')['flows'][0]['status'], 'ambiguous')
        mixed = compare('apps/Depot/mixed.rsx')
        self.assertEqual(mixed['flows'][0]['status'], 'ambiguous')
        self.assertTrue(mixed['http_routes_truncated'] and mixed['truncated'])
        self.assertEqual({m['protocol'] for m in mixed['matches']}, {'http', 'retool'})
        self.assertEqual(len(mixed['http_routes']) + len(mixed['flows']), 6)
        self.assertLessEqual(sum(len(json.dumps(mixed[k], separators=(',', ':')).encode())
                                 for k in ('http_routes', 'flows')), 6144)
        boxes = compare('many.sql')
        self.assertTrue(boxes['keys_skipped'] and boxes['flows_truncated'] and boxes['truncated'])
        self.assertEqual(len(boxes['flows']), 6)
        self.assertNotIn('depot.box8', json.dumps(boxes))

    def test_managed_contract_pages_and_scoped_pairs(self):
        other = self.base / 'remote'
        other.mkdir()
        sources = {
            'Post.java': '''import org.springframework.kafka.core.KafkaTemplate;
import org.springframework.jms.core.JmsTemplate;
class Post {
    KafkaTemplate<String, String> bus;
    void relay(String event, JmsTemplate jobs) {
        bus.send("orders.new", event);
        bus.send(event, event);
        jobs.convertAndSend("jobs.ready", event);
    }
    void hidden(Other bus) { bus.send("orders.new", "ignored"); }
}''',
            'report.sql': 'WITH tmp AS (SELECT * FROM store.Orders) SELECT * FROM tmp;\n',
            'apps/Shop/api.rsx': '''<RESTQuery id="list" type="GET" query="/orders" resourceName="id-one" />
<RESTQuery id="save" method="POST" path="/orders" resourceName={selected.value} />
<RESTQuery id="dynamic" type="GET" query="/orders/{{order.id}}" />''',
            'many.ts': 'request("/orders");\n' + 'fetch("/orders");\n' * 17,
            'client.ts': 'export const list = () => fetch("/api/stock/dispatch");\n',
            'broken.java': 'class Broken { void nope( {',
        }
        peers = {
            'Receive.java': '''import org.springframework.kafka.annotation.KafkaListener;
import org.springframework.jms.annotation.JmsListener;
class Receive {
    @KafkaListener(topics = "orders.new", groupId = "demo") void record() {}
    @KafkaListener(topics = "jobs.ready") void unrelated() {}
    @KafkaListener(topics = "${dynamic}") void skip() {}
    @JmsListener(destination = "jobs.ready") void task() {}
    @GetMapping("/orders") void list() {}
}''',
            'tables.sql': 'CREATE TABLE store.orders (id int);\nCREATE TABLE tmp (id int);\n'
                          'CREATE TABLE other.orders (id int);\nCREATE TABLE store."Orders" (id int);\n',
            'resources/Demo/resource.json': '{"uuid":"id-one"}',
            'Routes.cs': 'class Api { void Map(WebApplication app) { app.MapPost("/orders", Save); } }\n',
            'peer.ts': 'fetch("/orders");\n',
            'ignored/Secret.java': 'class Secret { @GetMapping("/orders") void leak() {} }\n',
            '.shinignore': 'ignored/\n',
            'comment.java': '// @KafkaListener(topics = "orders.new")\nclass Note {}\n',
            'late.sql': ''.join(f'CREATE TABLE store.log{i} (id int);\n' for i in range(22)) +
                        'CREATE TABLE store.orders (id int);\n',
            'Warehouse.java': '@RequestMapping("/api/stock") class Warehouse {\n' +
                              ''.join(f'  private int field{i};\n' for i in range(165)) +
                              '  @GetMapping("/dispatch") void list() {}\n}\n',
            'Other.java': '@RequestMapping("/api/sales") class Other {\n'
                          '  @GetMapping("/dispatch") void list() {}\n}\n',
            'PostOnly.java': 'class PostOnly { @PostMapping("/api/stock/dispatch") void send() {} }\n',
        }
        for root, files in [(self.root, sources), (other, peers)]:
            for name, source in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)
            self.init(root=root)
        self.roots.append(other)
        self.start()
        child = self.adapter(roots=[self.root, other])
        handles = {r['root']: r['project'] for r in self.tool(child, 'shin_projects', {})['projects']}

        def selection(root):
            project = handles[str(root)]
            response = self.tool(child, 'shin_query', {'project': project, 'query': 'orders'})
            return {'project': project, 'snapshot': response['mcp_snapshot']}

        local, peer = selection(self.root), selection(other)

        def compare(path, target, reverse=False):
            a, b = dict(local, path=path), dict(peer, path=target)
            if reverse:
                a, b = b, a
            result = self.tool(child, 'shin_inspect', dict(a, compare_contracts=b))
            self.assertTrue(result['ok'], result)
            self.assertEqual(result['mcp_snapshot'], a['snapshot'])
            report = result['contract_comparison']
            self.assertEqual({key: report[key] for key in b}, b)
            self.assertFalse(report['exhaustive'] or report['runtime_verified'])
            return report

        for reverse in (True, False):
            report = compare('Post.java', 'Receive.java', reverse)
            self.assertEqual([(p['protocol'], p['name'], p['local_line'], p['peer_line'])
                              for p in report['matches']], [
                ('kafka', 'orders.new', 4 if reverse else 6, 6 if reverse else 4),
                ('jms', 'jobs.ready', 7 if reverse else 8, 8 if reverse else 7)], report)
            self.assertTrue(all(p['peer_role' if reverse else 'local_role'] == 'producer'
                                for p in report['matches']))
            self.assertTrue(all(p['direction'] == ('peer-to-local' if reverse else 'local-to-peer')
                                for p in report['matches']))
        sql = compare('report.sql', 'tables.sql')
        self.assertEqual([(p['basis'], p['name']) for p in sql['matches']], [('schema-and-object', 'store.orders')])
        self.assertEqual(sql['matches'][0]['direction'], 'local-to-peer')
        rsx = 'apps/Shop/api.rsx'
        resource = compare(rsx, 'resources/Demo/resource.json')
        self.assertEqual([p['name'] for p in resource['matches']], ['id-one'])
        self.assertEqual(resource['matches'][0]['peer_scope'], 'file')
        self.assertEqual(resource['matches'][0]['direction'], 'local-to-peer')
        self.assertEqual([p['local_method'] for p in compare(rsx, 'Receive.java')['matches']], ['GET'])
        routes = compare(rsx, 'Routes.cs')['matches']
        self.assertEqual([(p['peer_method'], p['hint']) for p in routes], [('POST', True)])
        self.assertEqual(compare(rsx, 'peer.ts')['matches'], [])
        self.assertEqual(compare('broken.java', 'Receive.java')['matches'], [])
        page = compare('many.ts', 'Receive.java')
        self.assertTrue(page['truncated'])
        self.assertEqual((len(page['matches']), page['observed_pairs'], page['local_remaining']), (6, 16, 2))
        self.assertTrue(all(not row['hint'] for row in page['matches']))
        args = dict(local, path='many.ts', view='contracts')
        first = self.tool(child, 'shin_inspect', args)['source_inventory']['analysis']
        second = self.tool(child, 'shin_inspect', dict(args, cursor=first['next_cursor']))['source_inventory']['analysis']
        self.assertEqual([i['line'] for i in first['items'] + second['items']], list(range(1, 19)))
        self.assertIsNone(second['next_cursor'])

        def discover(source, a=local, b=peer):
            result = self.tool(child, 'shin_inspect', dict(a, path=source, compare_contracts=b))
            self.assertTrue(result['ok'], result)
            comparison = result['contract_comparison']
            self.assertNotIn('path', comparison)
            self.assertEqual((comparison['project'], comparison['snapshot']), (b['project'], b['snapshot']))
            self.assertEqual(comparison['lookup'], 'indexed-contract-candidates')
            self.assertFalse(comparison['exhaustive'] or comparison['runtime_verified'])
            self.assertLessEqual(comparison['files_checked'], 16)
            return comparison

        events = discover('Post.java')
        self.assertEqual({(m['protocol'], m['peer_path'], m['peer_line']) for m in events['matches']},
                         {('kafka', 'Receive.java', 4), ('jms', 'Receive.java', 7)})
        self.assertFalse(events['truncated'])
        self.assertEqual({m['peer_path'] for m in discover('Receive.java', peer, local)['matches']
                          if m['protocol'] != 'http'}, {'Post.java'})
        self.assertEqual({(m['peer_path'], m['peer_line']) for m in discover('report.sql')['matches']},
                         {('tables.sql', 1), ('late.sql', 23)})
        interactive = discover(rsx)
        self.assertEqual({(m['protocol'], m['peer_path'], m.get('peer_method')) for m in interactive['matches']},
                         {('retool', 'resources/Demo/resource.json', None), ('http', 'Receive.java', 'GET'),
                          ('http', 'Routes.cs', 'POST')})
        self.assertNotIn('ignored/', json.dumps(interactive))
        split = discover('client.ts')
        self.assertEqual([(m['peer_path'], m['peer_method'], m['peer_line']) for m in split['matches']],
                         [('Warehouse.java', 'GET', 167)])
        self.assertGreaterEqual(split['files_checked'], 3)
        self.assertEqual(discover('broken.java')['files_checked'], 0)
        self.assertTrue(discover('many.ts')['truncated'])
        self.assertFalse(self.tool(child, 'shin_inspect', dict(local, path=rsx, compare_http=peer))['ok'])
        bad = dict(local, path=rsx, compare_contracts=dict(peer, path='Receive.java'))
        for changes in ({'compare_http': bad['compare_contracts']}, {'view': 'contracts'}, {'symbol': 'list'},
                        {'compare_contracts': dict(bad['compare_contracts'], snapshot=local['snapshot'])},
                        {'compare_contracts': dict(bad['compare_contracts'], project='p' + '0' * 64)},
                        {'compare_contracts': dict(peer, snapshot=local['snapshot'])},
                        {'compare_contracts': dict(peer, path='')},
                        {'compare_contracts': dict(peer, keys=[])},
                        {'compare_contracts': {'project': peer['project']}},
                        {'compare_contracts': local},
                        {'compare_contracts': dict(bad['compare_contracts'], path='../escape')}):
            error = self.tool(child, 'shin_inspect', {**bad, **changes})
            self.assertFalse(error['ok'], error)
            self.assertNotIn('source_inventory', error)
            self.assertNotIn('contract_comparison', error)

    def test_contract_receiver_identity_and_route_boundaries(self):
        peer = self.base / 'receivers'
        peer.mkdir()
        (self.root / 'Sender.java').write_text('''import org.springframework.kafka.core.KafkaTemplate;
import org.springframework.jms.core.JmsTemplate;
class Sender {
    KafkaTemplate<String, String> bus;
    void relay(Object x, JmsTemplate jobs) {
        try (Other bus = open()) { bus.send("hidden", "text"); }
        switch (x) { case Other bus -> bus.send("hidden", "text"); default -> {} }
        jobs.convertAndSend("payload", message -> message);
        jobs.convertAndSend("payload", this::decorate);
        jobs.convertAndSend("tasks", "body");
        jobs.convertAndSend("tasks", x, message -> message);
    }
    void send() { bus.send("visible", "text"); }
}
class Local {
    class KafkaTemplate { void send(String name, String body) {} }
    void submit(KafkaTemplate bus) { bus.send("hidden", "text"); }
}''')
        (peer / 'Listeners.java').write_text('''import org.springframework.kafka.annotation.KafkaListener;
import org.springframework.jms.annotation.JmsListener;
class Listeners {
    @KafkaListener(topics="hidden") void decoy() {}
    @KafkaListener(topics="visible") void consume() {}
    @JmsListener(destination="payload") void decoyJms() {}
    @JmsListener(destination="tasks") void task() {}
}''')
        (self.root / 'client.ts').write_text('''fetch("/catalog-b/my-orders", {method:"HEAD"});
fetch("/catalog-b/my-orders", {method:"OPTIONS"});
fetch("/catalog-b/my-orders", {method:"POST"});
fetch("/my-orders", {method:"POST"});
fetch("/local");''')
        (self.root / 'split.ts').write_text('fetch(/* target */ "/catalog-b/my-orders", /* options */ {method:"POST"});')
        (peer / 'Routes.java').write_text(
            'import org.springframework.web.bind.annotation.PostMapping;\n'
            '@org.springframework.web.bind.annotation.RequestMapping("/catalog-b") class Routes {\n' +
            ''.join(f'    private int field{i};\n' for i in range(150)) +
            '    @PostMapping("/my-orders") void post() {}\n}\n')
        (peer / 'Local.java').write_text('import example.GetMapping; class Local { @GetMapping("/local") void f() {} }')
        self.init()
        self.init(root=peer)
        self.roots.append(peer)
        self.start()
        child = self.adapter(roots=self.roots)
        handles = {r['root']: r['project'] for r in self.tool(child, 'shin_projects', {})['projects']}

        def select(root):
            project = handles[str(root)]
            query = self.tool(child, 'shin_query', {'project': project, 'query': 'orders'})
            return dict(project=project, snapshot=query['mcp_snapshot'])

        left, right = select(self.root), select(peer)
        for path, other, expected in [('Sender.java', 'Listeners.java', [(10, 'tasks'), (11, 'tasks'), (13, 'visible')]),
                                      ('client.ts', 'Routes.java', [(3, '/catalog-b/my-orders')]),
                                      ('split.ts', 'Routes.java', [(1, '/catalog-b/my-orders')])]:
            for spec in (right, dict(right, path=other)):
                with self.subTest(path=path, automatic='path' not in spec):
                    reply = self.tool(child, 'shin_inspect', dict(left, path=path, compare_contracts=spec))
                    self.assertTrue(reply['ok'], reply)
                    matches = reply['contract_comparison']['matches']
                    self.assertEqual(sorted((m['local_line'], m['name']) for m in matches), expected)
                    self.assertTrue(all(not m['hint'] for m in matches))
        self.finish_adapter(child)

    def test_managed_static_impact_and_scoped_http(self):
        (self.root / 'mock.ts').write_text('export function fetch(name: string) { return name }\n')
        (self.root / 'local.ts').write_text('import {fetch as lookup} from "./mock"; lookup("/api/sample/items");\n')
        (self.root / 'network.ts').write_text('import download from "node-fetch"; download("/api/sample/items");\n')
        (self.root / 'http.ts').write_text(
            'export function getJson(path: string) { return fetch(path) }\n'
            'export function sendJson(path: string, method: string) { return fetch(path, {method}) }\n')
        (self.root / 'routes.ts').write_text(
            'import {getJson as load, sendJson} from "./http"\n'
            'const base = "/api/sample"\n'
            'load(base + "/items")\n'
            'sendJson(base + "/items", "POST")\n'
            'sendJson(base + "/items", "DELETE")\n')
        (self.root / 'client.ts').write_text(
            'const base = "/api/sample";\n'
            'export function loadItems() { return fetch(`${base}/items`); }\n'
            'export function other() { return request(`${base}/pending`); }\n')
        (self.root / 'start.ts').write_text("import { loadItems as refresh } from './client';\nrefresh();\nrefresh();\n")
        self.init()
        other = self.base / 'server'
        other.mkdir()
        (other / 'Api.java').write_text(
            '@RequestMapping("/api/sample") class Api {\n'
            ' @GetMapping("/items") String list() {return "";}\n'
            ' @PostMapping("/items") void save() {}\n'
            ' @GetMapping("/pending") String pending() {return "";}\n}\n')
        (other / 'openapi.yaml').write_text('openapi: 3.0.1\npaths:\n  /api/sample/items:\n    get:\n      operationId: loadItems\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        child = self.adapter(roots=[self.root, other])
        handles = {r['root']: r['project'] for r in self.tool(child, 'shin_projects', {})['projects']}
        a, b = handles[str(self.root)], handles[str(other)]
        left = self.tool(child, 'shin_query', {'project': a, 'query': 'Which helpers call loadItems?'})
        right = self.tool(child, 'shin_query', {'project': b, 'query': 'sample items'})
        usage = left['context_result']['call_usage'][0]
        self.assertEqual((usage['sites_found'], usage['consumer_files'], usage['sites_shown']), (2, 1, 1))
        args = {'project': a, 'snapshot': left['mcp_snapshot'], 'path': 'client.ts'}
        page = self.tool(child, 'shin_inspect', dict(args, symbol='loadItems'))['source_inventory']['relation_page']
        analysis = self.tool(child, 'shin_inspect', dict(args, view='context', symbol='loadItems'))
        self.assertEqual(analysis['source_inventory']['analysis']['direct_sites'], 2)
        self.assertEqual(analysis['mcp_snapshot'], left['mcp_snapshot'])
        wrong = self.tool(child, 'shin_inspect', dict(args, view='surface', snapshot=right['mcp_snapshot']))
        self.assertFalse(wrong['ok'])
        self.assertEqual((page['total'], page['impact']['call_sites']), (2, 2))
        self.assertFalse(page['impact']['exhaustive'])
        peer = {'project': b, 'snapshot': right['mcp_snapshot'], 'path': 'Api.java'}
        def compare(**extra):
            return self.tool(child, 'shin_inspect', dict(args, compare_http={**peer, **extra}))
        match = compare()
        self.assertTrue(match['ok'], match)
        def imported(path):
            result = self.tool(child, 'shin_inspect', dict(args, path=path, compare_http=peer))
            return result['http_comparison']['matches']
        self.assertEqual(imported('local.ts'), [])
        self.assertEqual([r['basis'] for r in imported('network.ts')], ['method-and-path'])
        found = match['http_comparison']
        self.assertFalse(found['runtime_verified'])
        self.assertEqual({(m['basis'], m['route'], m['peer_method']) for m in found['matches']},
                         {('method-and-path', '/api/sample/items', 'GET'), ('path-only', '/api/sample/pending', 'GET')})
        api = compare(path='openapi.yaml')
        self.assertEqual([m['basis'] for m in api['http_comparison']['matches']], ['method-and-path'], api)
        wrapper = dict(args, path='routes.ts')
        for local, remote, side in [(wrapper, peer, 'local'), (peer, wrapper, 'peer')]:
            comparison = self.tool(child, 'shin_inspect', dict(local, compare_http=remote))['http_comparison']
            self.assertFalse(comparison['runtime_verified'])
            self.assertEqual([(row['local_method'], row['peer_method'], row['wrapper_hint'])
                              for row in comparison['matches']], [('GET', 'GET', side), ('POST', 'POST', side)])
        for invalid in (dict(snapshot=left['mcp_snapshot']), dict(project=a), dict(extra='unsupported'),
                        dict(project='p' + '0' * 64)):
            error = compare(**invalid)
            self.assertFalse(error['ok'])
            self.assertNotIn('source_inventory', error)
            self.assertNotIn('http_comparison', error)

    def test_multi_project_navigation_parallel_and_scoped_followup(self):
        from source_query_test import decode_source_view

        other = self.base / 'nested' / self.root.name
        other.mkdir(parents=True)
        (other / 'README.md').write_text('# Other\n')
        (other / 'limits.js').write_text('export function readLimit() { return 99; }\n')
        hidden = self.base / 'not-allowed'
        hidden.mkdir()
        (hidden / 'README.md').write_text('# Private project\n')
        (hidden / 'limits.js').write_text('export function readLimit() { return 123; }\n')
        for root in (other, hidden):
            self.init(root=root)
            self.roots.append(root)
        self.start()
        child = self.adapter(roots=[self.root, other])
        tools = self.rpc(child, 'tools/list', {})['result']['tools']
        self.assertEqual(len(tools), 8)
        for tool in tools:
            self.assertEqual(tool['annotations']['readOnlyHint'], tool['name'] != 'shin_checkpoint')
            if tool['name'] not in ('shin_projects', 'shin_help'):
                self.assertIn('project', tool['inputSchema']['required'])
        help_result = self.tool(child, 'shin_help', {})
        self.assertEqual(help_result['scope'], 'static-guidance')
        self.assertNotIn('mcp_project', help_result)
        self.assertFalse(self.tool(child, 'shin_help', {'project': 'not-an-authority'})['ok'])
        catalog = self.tool(child, 'shin_projects', {})
        self.assertFalse(catalog['readiness_assessed'])
        self.assertEqual({r['root'] for r in catalog['projects']}, {str(self.root), str(other)})
        self.assertEqual(catalog['projects'][0]['name'], catalog['projects'][1]['name'])
        handles = {r['root']: r['project'] for r in catalog['projects']}
        a, b = handles[str(self.root)], handles[str(other)]
        partial = self.adapter(roots=[self.base / 'missing-at-startup', other])
        partial_catalog = self.tool(partial, 'shin_projects', {})['projects']
        self.assertFalse(partial_catalog[0]['binding_active'])
        self.assertTrue(partial_catalog[1]['binding_active'])
        self.assertEqual(self.tool(partial, 'shin_status', {'project': partial_catalog[1]['project']})['root'], str(other))
        privileged = self.adapter(roots=[self.root, hidden])
        third = next(r['project'] for r in self.tool(privileged, 'shin_projects', {})['projects'] if r['root'] == str(hidden))
        self.assertEqual(self.tool(child, 'shin_status', {'project': third})['error']['code'], 'mcp-project-denied')
        for args in ({}, {'project': str(hidden)}, {'project': a, 'root': str(hidden)}):
            self.assertFalse(self.tool(child, 'shin_status', args)['ok'])
        # Keep two calls outstanding; returning B before reading A must not
        # change A's selected root or provenance.
        shared = {'session_id': 'joint-review', 'query': 'readLimit'}
        left = self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': {'project': a, **shared}})
        right = self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': {'project': b, **shared}})
        qb = json.loads(self.response(child, right)['result']['content'][0]['text'])
        qa = json.loads(self.response(child, left)['result']['content'][0]['text'])
        for query, root, handle, body in ((qa, self.root, a, 'return 7;'), (qb, other, b, 'return 99;')):
            self.assertTrue(query['ok'], query)
            self.assertEqual(query['root'], str(root))
            self.assertEqual(query['mcp_project'], handle)
            self.assertIn(body, query['source_context'])
            args = {'project': handle, 'path': 'limits.js', 'snapshot': query['mcp_snapshot']}
            self.assertTrue(self.tool(child, 'shin_inspect', args)['ok'])
            self.assertIn(body, str(self.tool(child, 'shin_read', args)))
            _, locators, _, _ = decode_source_view(query['source_context'].encode())
            number = next(n for n, row in locators.items() if row['path'] == 'limits.js')
            numbers = {'source_numbers': [number], 'session_id': shared['session_id'], 'project': handle,
                       'parent_request_id': query['request_trace']['request_id']}
            exact = self.tool(child, 'shin_read', {**numbers, 'snapshot': query['mcp_snapshot']})
            self.assertIn(body, exact['source_context'])
            foreign = self.tool(child, 'shin_read', {**numbers, 'project': b if handle == a else a})
            self.assertFalse(foreign['ok'])
            self.assertNotIn('source_context', foreign)
        self.assertEqual(self.tool(child, 'shin_query', {'project': a, 'query': 'readLimit'})['root'], str(self.root))
        for snapshot in (qa['mcp_snapshot'], qb['snapshot_id']):
            refused = self.tool(child, 'shin_read', {'project': b, 'path': 'limits.js', 'snapshot': snapshot})
            self.assertEqual(refused['error']['code'], 'mcp-snapshot-scope-mismatch')
            self.assertEqual(refused['recovery']['kind'], 'request-correction')
            self.assertNotIn('retry_after_ms', refused['recovery'])
            self.assertTrue(refused['recovery']['same_project_required'])
        outside = self.tool(child, 'shin_read', {'project': a, 'path': str(hidden / 'limits.js'),
                                                 'snapshot': qa['mcp_snapshot']})
        self.assertFalse(outside['ok'])
        self.assertNotIn('return 123', json.dumps(outside))
        # Reconnect without importing a mutable current project; the explicit
        # scope and unchanged snapshot receipt remain usable.
        reopened = self.adapter(roots=[other, self.root])
        deadline = time.monotonic() + 10
        while True:
            continued = self.tool(reopened, 'shin_read', {'project': a, 'path': 'limits.js', 'snapshot': qa['mcp_snapshot']})
            if continued['ok']:
                break
            self.assertEqual(continued['error']['code'], 'project-updating', continued)
            self.assertEqual(continued['recovery']['kind'], 'transient')
            self.assertTrue(continued['recovery']['fresh_snapshot_required'])
            self.assertLess(time.monotonic(), deadline, continued)
            threading.Event().wait(.02)
        (other / 'limits.js').write_text('export function readLimit() { return 101; }\n')
        deadline = time.monotonic() + 20
        while True:
            changed = self.tool(child, 'shin_query', {'project': b, 'query': 'readLimit'})
            if changed.get('ok') and 'return 101;' in changed.get('source_context', ''):
                break
            self.assertLess(time.monotonic(), deadline, changed)
            threading.Event().wait(.05)
        self.assertNotEqual(changed['mcp_snapshot'], qb['mcp_snapshot'])
        stale_numbers = self.tool(child, 'shin_read', {'project': b, 'source_numbers': [1],
            'session_id': shared['session_id'], 'parent_request_id': qb['request_trace']['request_id']})
        self.assertFalse(stale_numbers['ok'])
        self.assertNotIn('source_context', stale_numbers)
        stale = self.tool(child, 'shin_read', {'project': b, 'path': 'limits.js', 'snapshot': qb['mcp_snapshot']})
        self.assertFalse(stale['ok'])
        self.assertNotIn('source_context', stale)
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        lifecycle = workspace / 'lifecycle'
        lifecycle.mkdir(mode=0o700)
        identity = json.loads((workspace / 'state.json').read_text())['workspace_identity']
        state = {'schema_version': 'shin.local-lifecycle.v1', 'root': str(self.root),
                 'workspace_identity': identity, 'phase': 'detached', 'revision': 1}
        # Lifecycle fixture: no consumer metadata is modified. The native scope
        # test separately exercises the normal lifecycle writer.
        path = lifecycle / 'state.json'
        path.write_text(json.dumps(state)); path.chmod(0o600)
        denied = self.tool(child, 'shin_status', {'project': a})
        self.assertEqual(denied['error']['code'], 'project-detached')
        self.assertEqual(self.tool(child, 'shin_query', {'project': a, 'query': 'readLimit'})['error']['code'], 'project-detached')
        deadline = time.monotonic() + 10
        while True:
            neighbor = self.tool(child, 'shin_status', {'project': b})
            if neighbor['ok']:
                break
            self.assertEqual(neighbor['error']['code'], 'project-updating', neighbor)
            self.assertLess(time.monotonic(), deadline, neighbor)
            threading.Event().wait(.02)
        listed = self.tool(child, 'shin_projects', {})
        self.assertFalse(next(r for r in listed['projects'] if r['project'] == a)['binding_active'])

    def test_multi_project_mismatched_service_provenance_is_discarded(self):
        other = self.base / 'other'
        other.mkdir()
        (other / 'README.md').write_text('# Other\n')
        self.init(root=other)
        listener = self.delayed_service()
        child = self.adapter(roots=[self.root, other])
        handle = self.tool(child, 'shin_projects', {})['projects'][0]['project']
        request_id = self.send(child, 'tools/call', {'name': 'shin_query',
                               'arguments': {'project': handle, 'query': 'readLimit'}})
        connection, _ = listener.accept()
        self.addCleanup(connection.close)
        connection.settimeout(2)
        request = self.receive(connection)
        reply = {k: request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
        reply.update({'ok': True, 'result': {'ok': True, 'root': str(other), 'source_context': 'foreign-body',
                                             'snapshot_id': 'fnv1a64:0123456789abcdef'}})
        connection.sendall((json.dumps(reply) + '\n').encode())
        response = self.response(child, request_id)['result']
        self.assertTrue(response['isError'])
        self.assertEqual(json.loads(response['content'][0]['text'])['error']['code'], 'mcp-response-scope-mismatch')
        self.assertNotIn('foreign-body', json.dumps(response))

    def test_multi_project_revocation_during_reply_discards_body(self):
        other = self.base / 'other'
        other.mkdir()
        (other / 'README.md').write_text('# Other\n')
        self.init(root=other)
        listener = self.delayed_service()
        child = self.adapter(roots=[self.root, other])
        handle = self.tool(child, 'shin_projects', {})['projects'][0]['project']
        request_id = self.send(child, 'tools/call', {'name': 'shin_query',
                               'arguments': {'project': handle, 'query': 'readLimit'}})
        connection, _ = listener.accept()
        self.addCleanup(connection.close)
        connection.settimeout(2)
        request = self.receive(connection)
        self.assertEqual(request['root'], str(self.root))
        workspace = self.home / 'projects' / hashlib.sha256(str(self.root).encode()).hexdigest()
        lifecycle = workspace / 'lifecycle'
        lifecycle.mkdir(mode=0o700)
        identity = json.loads((workspace / 'state.json').read_text())['workspace_identity']
        path = lifecycle / 'state.json'
        path.write_text(json.dumps({'schema_version': 'shin.local-lifecycle.v1', 'root': str(self.root),
                                   'workspace_identity': identity, 'phase': 'detached', 'revision': 1}))
        path.chmod(0o600)
        reply = {k: request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
        reply.update({'ok': True, 'result': {'ok': True, 'source_context': 'must-not-escape',
                                             'snapshot_id': 'fnv1a64:0123456789abcdef'}})
        connection.sendall((json.dumps(reply) + '\n').encode())
        response = self.response(child, request_id)['result']
        self.assertTrue(response['isError'])
        value = json.loads(response['content'][0]['text'])
        self.assertEqual(value['error']['code'], 'project-detached')
        self.assertNotIn('must-not-escape', json.dumps(response))

    def native_companion(self, binary, *args):
        # Installed kits exclude fixture publishers; production companions stay installed.
        executable = os.environ.get('SHIN_TEST_CORE', str(service.fixtures.TOOL.parent / binary)) \
            if binary == 'shin-observer-test-core' else str(service.fixtures.TOOL.parent / binary)
        run = subprocess.run([executable, *args], capture_output=True,
                             text=True, timeout=45, env={**os.environ, 'PATH': '', 'LC_ALL': 'C'})
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def publish_route(self, fixture):
        self.native_companion('shin-observer-test-core', '--profile', 'observer-fixture',
                              '--profile-dir', str(fixture.profiles), '--root', str(fixture.root),
                              '--out-dir', str(fixture.out), 'build')

    def permanent_route(self, managed=False, negative_path=False):
        fixture = Fixture(self.base, 'external')
        fixture.write_source('# Limits\n\nreadLimit owns the retry ceiling.\n')
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 23; }\n')
        profile = json.loads(fixture.profile_path.read_text())
        profile.update(bootstrapOnly=False, sourceFactRoots=['.'], sourceFactExtensions=['.js'],
                       evalCases=[{'id': 'limit', 'query': 'retry ceiling', 'mustPaths': ['README.md']}],
                       packEvalCases=[{'id': 'limit-pack', 'mustPaths': ['README.md'], 'expectedComplete': True,
                           'request': {'schema_version': 'shin.task-request.v1', 'request_id': 'limit-pack',
                               'task': {'objective': 'Find retry ceiling', 'must': [{'id': 'limit', 'query': 'retry ceiling'}]},
                               'budget': {'max_evidence_bytes': 8192, 'max_records': 4,
                                          'per_query_records': 4, 'per_document_records': 2}}}])
        if negative_path:
            (fixture.root / 'other.md').write_text('# Other\n\nThe retry ceiling is here.\n')
            profile['evalCases'][0]['mustNotPaths'] = ['other.md']
        fixture.profile_path.write_text(json.dumps(profile))
        self.publish_route(fixture)
        self.native_companion('shin-observer', 'sample', '--config', str(fixture.config))
        self.run_ce('init', '--observer-config', str(fixture.config),
                    *(['--manage-index'] if managed else []), root=fixture.root)
        self.roots.append(fixture.root)
        return fixture

    def test_external_route_mcp_reads_follow_owner_publication_without_reinit(self):
        fixture = self.permanent_route()
        def canonical_files():
            return {str(p): (p.read_bytes(), p.stat().st_mtime_ns) for p in fixture.base.rglob('*') if p.is_file()}
        self.start()
        before = canonical_files()
        child = self.adapter(fixture.root)
        first = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(first['canonical_ready'])
        self.assertIn('return 23', first['source_context'])
        self.assertEqual(before, canonical_files())
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 31; }\n')
        stale = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertFalse(stale['ok'])
        self.assertNotIn('source_context', stale)
        self.publish_route(fixture)
        published = canonical_files()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            current = self.tool(child, 'shin_query', {'query': 'readLimit'})
            if current['ok']:
                break
            time.sleep(0.1)
        self.assertTrue(current['ok'])
        self.assertIn('return 31', current['source_context'])
        self.assertNotEqual(first['snapshot_id'], current['snapshot_id'])
        read = self.tool(child, 'shin_read', {'path': 'limits.js', 'snapshot': current['snapshot_id']})
        self.assertIn('return 31', read['source_context'])
        self.assertEqual(published, canonical_files())

    def test_membership_candidate_partial_context_and_automatic_recovery(self):
        fixture = self.permanent_route(managed=True, negative_path=True)
        self.start()
        client = self.adapter(fixture.root)
        original = json.loads(fixture.profile_path.read_text())
        changed = {**original, 'rootFiles': ['other.md']}
        fixture.profile_path.write_text(json.dumps(changed))
        retry = threading.Event()
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            partial = self.tool(client, 'shin_status', {})
            if partial.get('ok') and partial.get('source_coverage', {}).get('reason') == 'profile-revision-pending':
                break
            retry.wait(.05)
        else:
            self.fail('partial managed reader unavailable: ' + str(partial))
        self.assertFalse(partial['canonical_ready'])
        self.assertTrue(partial['retrieval_ready'])
        read = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': partial['snapshot_id']})
        self.assertTrue(read['ok'])
        self.assertIn('return 23;', read['source_context'])
        (fixture.root / 'limits.js').unlink()
        omitted = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': partial['snapshot_id']})
        self.assertTrue(omitted['ok'])
        self.assertFalse(omitted['native_read_complete'])
        self.assertNotIn('return 23;', omitted['source_context'])
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 88; }\n')
        (fixture.root / 'extra.md').write_text('# Extra source\n\nFresh description of readLimit.\n')
        fixture.profile_path.write_text(json.dumps({**original, 'rootFiles': [*original['rootFiles'], 'extra.md']}))
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            ready = self.tool(client, 'shin_query', {'query': 'readLimit'})
            if ready.get('canonical_ready') and 'return 88;' in ready.get('source_context', ''):
                break
            retry.wait(.05)
        else:
            self.fail('automatic membership revision did not publish: ' + str(ready))
        self.assertIsNone(client.poll())
        self.assertNotEqual(ready['snapshot_id'], partial['snapshot_id'])

    def test_managed_refresh_preserves_definition_across_four_outstanding_queries(self):
        preview = self.root / 'preview.js'
        preview.write_text('export const label = "harborRate in yesterday\'s preview";\n')
        for index in range(4):
            root = self.root if not index else self.base / f'harbor-{index}'
            if index:
                root.mkdir()
                self.roots.append(root)
            (root / 'rate.js').write_text(f'export function harborRate() {{ return {8300 + index}; }}\n')
            self.init(root=root)
        self.start()
        client = self.adapter(roots=self.roots)
        catalog = self.tool(client, 'shin_projects', {})['projects']
        handles = {row['root']: row['project'] for row in catalog}
        active = handles[str(self.root)]
        args = {'project': active, 'query': 'harborRate'}
        initial = self.tool(client, 'shin_query', args)
        self.assertIn('yesterday', initial['source_context'])
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            preview.write_text('export const label = "harborRate in tomorrow\'s preview";\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']))
            requests = [self.send(client, 'tools/call', {'name': 'shin_query',
                'arguments': {**args, 'project': handles[str(root)]}}) for root in self.roots]
            for index in reversed(range(len(requests))):
                reply = self.response(client, requests[index], timeout=10)
                result = json.loads(reply['result']['content'][0]['text'])
                self.assertTrue(result['ok'], result)
                self.assertEqual(result['mcp_project'], handles[str(self.roots[index])])
                text = result['source_context']
                self.assertIn(f'return {8300 + index};', text)
                self.assertEqual(text.count('return 830'), 1)
                if index:
                    self.assertTrue(result['local_ready'])
                    continue
                self.assertEqual(result['snapshot_id'], initial['snapshot_id'])
                self.assertEqual(result['source_coverage']['changed_candidates_omitted'], 1)
                self.assertEqual(result['context_result']['evidence'], 'partial')
                self.assertIn('omitted', result['context_result']['notice'])
                self.assertNotIn('preview.js', json.dumps(result))
                self.assertNotIn('yesterday', text)
                self.assertNotIn('tomorrow', text)
                read = self.tool(client, 'shin_read', {'project': active, 'path': 'rate.js',
                    'snapshot': result['mcp_snapshot'], 'parent_request_id': result['request_trace']['request_id']})
                self.assertIn('return 8300;', read['source_context'])
        self.wait_service_state(lambda state: any(p['root'] == str(self.root) and
            p['snapshot_id'] != initial['snapshot_id'] for p in state['qualified_projects']), timeout=12)
        self.assertIn('tomorrow', self.tool(client, 'shin_query', args)['source_context'])

    def test_managed_refresh_keeps_scoped_reads_and_literals(self):
        secret = 'sk-' + 'F3s7' * 16
        (self.root / 'unchanged.js').write_text('export const irisAnchor = 4731;\n'
                                               'const token = "' + secret + '";\n')
        self.init()
        other = self.base / 'other'
        other.mkdir()
        (other / 'limits.js').write_text('export const irisAnchor = 8899;\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        client = self.adapter(roots=self.roots)
        catalog = self.tool(client, 'shin_projects', {})['projects']
        project = next(row['project'] for row in catalog if row['root'] == str(self.root))
        sibling = next(row['project'] for row in catalog if row['root'] == str(other))
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 97; }\n')
            self.wait_service_state(lambda state: not any(row['root'] == str(self.root)
                for row in state['qualified_projects']))
            result = self.tool(client, 'shin_query', {'project': project, 'query': 'irisAnchor'}, timeout=12)
            self.assertTrue(result['ok'], result)
            self.assertTrue(result['retrieval_ready'])
            self.assertFalse(result['local_ready'])
            self.assertEqual(result['context_result']['availability'], 'refreshing')
            self.assertIn('4731', result['source_context'])
            self.assertIn(secret, result['source_context'])
            status = self.tool(client, 'shin_status', {'project': project}, timeout=2)
            self.assertTrue(status['verified_source_selection'])
            self.assertTrue(status['query_available'])
            self.assertEqual(status['next_action'], 'shin_query')
            self.assertEqual(status['query_scope'], 'verified-unchanged-sources')
            self.assertEqual(result['query_scope'], status['query_scope'])
            self.assertEqual(status['state'], 'preparing')
            self.assertNotIn('mcp_snapshot', status)
            follow = {'project': project, 'path': 'unchanged.js', 'snapshot': result['mcp_snapshot'],
                      'range': {'start_line': 1, 'end_line': 2}}
            read = self.tool(client, 'shin_read', follow)
            self.assertTrue(read['ok'], read)
            self.assertIn('4731', read['source_context'])
            self.assertNotIn('REDACTED', read['source_context'])
            self.assertIn(secret, read['source_context'])
            self.assertTrue(read['read_complete'])
            self.assertFalse(read['answer_complete'])
            # The proof is still path- and project-bound, even during a build.
            for wrong in ({**follow, 'snapshot': result['snapshot_id']}, {**follow, 'project': sibling}):
                denied = self.tool(client, 'shin_read', wrong)
                self.assertEqual(denied['error']['code'], 'mcp-snapshot-scope-mismatch')
                self.assertNotIn('source_context', denied)
        self.wait_service_state(lambda state: any(p['root'] == str(self.root) and p['snapshot_id'] != result['snapshot_id']
            for p in state['qualified_projects']), timeout=12)
        self.assertEqual(self.tool(client, 'shin_read', follow)['error']['code'], 'source-snapshot-mismatch')
        self.assertIn('return 97;', self.tool(client, 'shin_query', {'project': project, 'query': 'readLimit'})['source_context'])

    def test_managed_edited_definition_and_ranges_expire_independently_of_the_base(self):
        target = self.root / 'limits.js'
        neighbor = self.root / 'stable.js'
        neighbor.write_text('export function anotherLimit() { return 82; }\n')
        self.init()
        other = self.base / 'another'
        other.mkdir()
        (other / 'source.ts').write_text('export const limit = 33;\n')
        self.init(root=other)
        self.roots.append(other)
        self.start()
        client = self.adapter(roots=self.roots)
        project = next(p['project'] for p in self.tool(client, 'shin_projects', {})['projects']
                       if p['root'] == str(self.root))
        common = {'project': project, 'session_id': 'edited-definition'}
        question = {**common, 'query': 'Where is readLimit defined?'}
        initial = self.tool(client, 'shin_query', question)
        self.assertTrue(initial['local_ready'], initial)
        with (self.workspace() / 'index/docs/kb/.shin-context-writer.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            tmp = target.with_suffix('.saving')
            tmp.write_text('// updated\nexport function readLimit() { return 73; }\n')
            tmp.replace(target)
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            self.assertEqual(self.raw('query', query='readLimit', selection_edits='a'*64)['error']['code'],
                             'service-request-invalid')
            changed = self.tool(client, 'shin_query', question, timeout=6)
            self.assertTrue(changed['ok'], changed)
            self.assertNotEqual(changed['snapshot_id'], initial['snapshot_id'])
            self.assertTrue(changed['snapshot_id'].startswith('edit-v1:'))
            self.assertFalse(changed['local_ready'])
            self.assertTrue(changed['retrieval_ready'])
            self.assertEqual(changed['query_scope'], 'verified-edited-source')
            self.assertEqual(changed['context_result']['availability'], 'refreshing')
            self.assertEqual(changed['source_coverage']['state'], 'partial')
            self.assertEqual(changed['document_context']['evidence'], [])
            self.assertFalse(changed['answer_complete'])
            self.assertNotIn('selection_edits', json.dumps(changed))
            self.assertNotIn('return 7;', changed['source_context'])
            self.assertIn('return 73;', changed['source_context'])
            number = {**common, 'source_numbers': [1], 'parent_request_id': changed['request_trace']['request_id']}
            bound = {**common, 'path': target.name, 'snapshot': changed['mcp_snapshot']}
            for req in (number, bound, {**bound, 'range': {'start_line': 2, 'end_line': 2}}):
                read = self.tool(client, 'shin_read', req)
                self.assertTrue(read['ok'], read)
                self.assertEqual(read['mcp_snapshot'], changed['mcp_snapshot'])
                self.assertTrue(read['read_complete'])
                self.assertIn('return 73;', read['source_context'])
                if req != bound:
                    self.assertNotIn('// updated', read['source_context'])
            wrong = self.tool(client, 'shin_read', {**bound, 'path': neighbor.name})
            self.assertEqual(wrong['error']['code'], 'source-snapshot-mismatch')
            self.assertNotIn('source_context', wrong)
            same = self.tool(client, 'shin_query', {**common, 'query': 'Where is readLimit defined in limits.js?'})
            self.assertEqual(same['snapshot_id'], changed['snapshot_id'])
            kept = self.tool(client, 'shin_query', {**common, 'query': 'anotherLimit'})
            self.assertEqual(kept['snapshot_id'], initial['snapshot_id'])
            self.assertIn('return 82;', kept['source_context'])
            stamp = target.stat()
            target.write_text('// updated\nexport function readLimit() { return 74; }\n')
            os.utime(target, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            stale = self.tool(client, 'shin_read', bound)
            self.assertFalse(stale['ok'], stale)
            self.assertNotIn('source_context', stale)
        self.wait_service_state(lambda s: any(p['root'] == str(self.root) and p['snapshot_id'] != initial['snapshot_id']
            for p in s['qualified_projects']), timeout=15)
        self.assertEqual(self.tool(client, 'shin_read', bound)['error']['code'], 'source-snapshot-mismatch')
        full = self.tool(client, 'shin_query', question)
        self.assertTrue(full['local_ready'], full)
        self.assertIn('return 74;', full['source_context'])

    def test_managed_selection_retries_a_busy_publication_before_retrieval(self):
        (self.root / 'stable.js').write_text('export const violetHarbor = 4301;\n')
        self.init()
        self.start()
        client = self.adapter()
        previous = self.tool(client, 'shin_query', {'query': 'violetHarbor'})
        self.assertTrue(previous['ok'], previous)
        control = self.workspace() / 'index/docs/kb'
        with (control / '.shin-context-writer.lock').open('a+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            (self.root / 'limits.js').write_text('export function readLimit() { return 92; }\n')
            self.wait_service_state(lambda s: any(p.get('verified_source_selection')
                for p in s['telemetry']['project_states']), timeout=10)
            # Keep the writer blocked while the separate publication lock
            # briefly denies the first admission. No new head can rescue it.
            with (control / '.shin-context.lock').open('a+b') as index:
                fcntl.flock(index, fcntl.LOCK_EX)
                request = self.send(client, 'tools/call', {'name': 'shin_query',
                    'arguments': {'query': 'violetHarbor'}})
                self.wait_service_state(lambda s: s['waiting_requests'] == 1 and s['query_workers'] == 0)
                self.assertFalse(select.select([client.stdout], [], [], .15)[0])
            response = self.response(client, request, timeout=3)['result']
            result = json.loads(response['content'][0]['text'])
            self.assertTrue(result['ok'], result)
            self.assertEqual(result['snapshot_id'], previous['snapshot_id'])
            self.assertEqual(result['query_scope'], 'verified-unchanged-sources')
            self.assertIn('4301', result['source_context'])
            self.assertNotIn('return 7;', json.dumps(result))
            self.assertEqual(self.raw('service-status')['result']['waiting_requests'], 0)

    def test_active_edits_new_file_waits_for_its_first_snapshot(self):
        # No sleep between the write and the first query. A neighbouring
        # declaration is deliberately plausible, but cannot answer for a new file.
        folder = self.root / 'src'
        folder.mkdir()
        (folder / 'other.ts').write_text('export function calculateParcelRoute() { return 1 }\n')
        (self.root / '.shinignore').write_text('src/*.scratch\n')
        self.init()
        self.start()
        child = self.adapter()

        def locate(symbol, path):
            result = self.tool(child, 'shin_query', {'query': f'Where is {symbol} defined in {path}?'}, timeout=30)
            self.assertTrue(result['ok'], result)
            self.assertIn('function ' + symbol + '(', result['source_context'])
            self.assertIn(path, result['source_context'])
            return result['snapshot_id']

        snapshot = locate('calculateParcelRoute', 'src/other.ts')
        (folder / 'ignored.scratch').write_text('This is outside the index.\n')
        self.assertEqual(snapshot, locate('calculateParcelRoute', 'src/other.ts'))
        for leaf, symbol in [('mail.ts', 'calculateParcelMailbox'), ('more/rail.ts', 'calculateParcelRailway')]:
            source = folder / leaf
            source.parent.mkdir(exist_ok=True)
            source.write_text('export function ' + symbol + '() { return 2 }\n')
            replacement = locate(symbol, 'src/' + leaf)
            self.assertNotEqual(snapshot, replacement)
            snapshot = replacement

    def test_active_edits_retry_and_recover_in_same_mcp_session(self):
        fixture = self.permanent_route(managed=True)
        self.start()
        client = self.adapter(fixture.root)
        stopped = threading.Event()
        def edit():
            value = 100
            while not stopped.is_set():
                pending = fixture.root / 'limits.pending'
                pending.write_text('export function readLimit() { return ' + str(value) + '; }\n')
                pending.replace(fixture.root / 'limits.js')
                value += 1
                stopped.wait(.025)
        writer = threading.Thread(target=edit)
        writer.start()
        try:
            deadline = time.monotonic() + 4
            retries = 0
            while time.monotonic() < deadline:
                result = self.tool(client, 'shin_query', {'query': 'readLimit'}, timeout=35)
                if not result['ok']:
                    self.assertIn(result['error']['code'], ('project-updating', 'service-busy', 'query-source-changed',
                                                           'source-read-hash-mismatch', 'file-changed-during-verification'))
                    self.assertNotIn('source_context', result)
                    retries += 1
                stopped.wait(.05)
            self.assertGreater(retries, 0)
        finally:
            stopped.set()
            writer.join(timeout=5)
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 9876; }\n')
        deadline = time.monotonic() + 20
        retry = threading.Event()
        while time.monotonic() < deadline:
            result = self.tool(client, 'shin_query', {'query': 'readLimit'}, timeout=35)
            if result['ok'] and 'return 9876;' in result['source_context']:
                break
            retry.wait(.05)
        else:
            self.fail('active-edit route did not recover: ' + str(result))
        self.assertIsNone(client.poll())
        read = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': result['snapshot_id']})
        self.assertTrue(read['ok'])
        self.assertIn('return 9876;', read['source_context'])

    def test_source_permission_diagnostic_and_recovery(self):
        fixture = self.permanent_route(managed=True)
        self.start()
        client = self.adapter(fixture.root)
        source = fixture.root / 'limits.js'
        mode = source.stat().st_mode & 0o777
        source.chmod(0)
        try:
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = self.tool(client, 'shin_query', {'query': 'readLimit'}, timeout=35)
                if result.get('error', {}).get('code') == 'access-denied' and 'diagnostic' in result['error']:
                    break
                threading.Event().wait(.05)
            else:
                self.fail('permission diagnostic did not reach MCP: ' + str(result))
            self.assertNotIn('source_context', result)
            self.assertEqual(result['recovery']['kind'], 'environment-action')
            self.assertNotIn('retry_after_ms', result['recovery'])
            detail = result['error']['diagnostic']
            self.assertEqual(detail['category'], 'access-denied')
            self.assertNotIn(str(fixture.root), json.dumps(detail))
        finally:
            source.chmod(mode)
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            result = self.tool(client, 'shin_query', {'query': 'readLimit'}, timeout=35)
            if result['ok']:
                break
            threading.Event().wait(.05)
        else:
            self.fail('permission restoration did not recover: ' + str(result))
        self.assertIsNone(client.poll())

    def qualified_cold_project(self):
        # Qualify more projects than the resident cache holds, so a query must prepare a reader.
        for index in range(5):
            root = self.base / f'cold-{index}'
            root.mkdir()
            (root / 'limits.js').write_text('export function readLimit() { return 37; }\n')
            self.init(root=root)
            self.roots.append(root)
        server = self.start(ready=False)
        state = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots)
                                        and all(r['ready'] for r in s['resident_projects']), timeout=15)
        warm = {r['root'] for r in state['resident_projects']}
        return server, next(root for root in self.roots if str(root) not in warm)

    def test_cold_reader_stop_acknowledges_before_preparation(self):
        server, root = self.qualified_cold_project()
        client = self.adapter(root)
        workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.send(client, 'tools/call', {'name': 'shin_query', 'arguments': {'query': 'readLimit'}})
            self.wait_service_state(lambda s: any(r['root'] == str(root) and not r['ready']
                                                  and r['preparation'] is None for r in s['resident_projects']))
            stopped = self.raw('service-stop')
            self.assertTrue(stopped['ok'], stopped)
            self.assertTrue(stopped['result']['stop_requested'])
        server.wait(timeout=8)
        self.assertEqual(server.returncode, 0)

    def test_cold_reader_cache_lock_keeps_one_query_until_requalified(self):
        _, root = self.qualified_cold_project()
        client = self.adapter(root)
        workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
        cache, = (workspace / 'observer/source-cache').glob('*.lock')
        with cache.open('rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            request_id = self.send(client, 'tools/call',
                                   {'name': 'shin_query', 'arguments': {'query': 'readLimit'}})
            state = self.wait_service_state(
                lambda s: s['resident_errors'].get(str(root)) == 'source-cache-busy')
            self.assertEqual(state['waiting_requests'], 1)
            self.assertFalse(any(r['root'] == str(root) for r in state['qualified_projects']))
            project = next(p for p in state['telemetry']['project_states'] if p['root'] == str(root))
            self.assertTrue(project['recovering'])
            self.assertFalse(project['query_ready'])
        result = json.loads(self.response(client, request_id, timeout=25)['result']['content'][0]['text'])
        self.assertTrue(result['ok'], result.get('error'))
        self.assertIn('return ', result['source_context'])
        self.assertNotIn(str(root), self.raw('service-status')['result']['resident_errors'])
        self.finish_adapter(client)

    def test_cold_reader_permission_diagnostic_reaches_waiting_and_later_calls(self):
        server, root = self.qualified_cold_project()
        processes = subprocess.check_output(['/bin/ps', '-axo', 'pid=,ppid=,args='], text=True)
        refreshers = [int(parts[0]) for row in processes.splitlines()
                      if len(parts := row.split(None, 2)) == 3
                      and int(parts[1]) == server.pid and parts[2].endswith(' _refresh-worker')]
        self.assertEqual(len(refreshers), 1, refreshers)
        refresher = refreshers[0]
        source = root / 'limits.js'
        mode = source.stat().st_mode & 0o777
        workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
        os.kill(refresher, signal.SIGSTOP)
        try:
            client = self.adapter(root)
            with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                request_id = self.send(client, 'tools/call',
                                       {'name': 'shin_query', 'arguments': {'query': 'readLimit'}})
                self.wait_service_state(lambda s: s['waiting_requests'] == 1
                                        and any(r['root'] == str(root) and not r['ready']
                                                for r in s['resident_projects']))
                source.chmod(0)
            pending = self.response(client, request_id)['result']
            result = json.loads(pending['content'][0]['text'])
            for response in (result, self.tool(client, 'shin_query', {'query': 'readLimit'})):
                self.assertEqual(response['error']['code'], 'access-denied', response)
                self.assertEqual(response['error'].get('diagnostic', {}).get('category'), 'access-denied', response)
                self.assertEqual(response['recovery']['diagnostic'], response['error']['diagnostic'])
                self.assertNotIn(str(root), json.dumps(response['error']['diagnostic']))
                self.assertNotIn('source_context', response)
            self.assertEqual(self.raw('service-status')['result']['resident_errors'][str(root)], 'access-denied')
        finally:
            source.chmod(mode)
            os.kill(refresher, signal.SIGCONT)
        result = self.tool(client, 'shin_query', {'query': 'readLimit'})
        deadline = time.monotonic() + 20
        while not result['ok'] and time.monotonic() < deadline:
            time.sleep(.05)
            result = self.tool(client, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(result['ok'], result)
        self.assertIsNone(client.poll())

    def test_profile_change_same_size_and_time_cannot_reuse_validated_bytes(self):
        fixture = self.permanent_route(managed=True)
        self.start()
        client = self.adapter(fixture.root)
        self.assertTrue(self.tool(client, 'shin_query', {'query': 'readLimit'})['ok'])
        profile = fixture.profile_path
        stamp = profile.stat()
        original = profile.read_bytes()
        changed = original.replace(b'retry ceiling', b'retry maximum', 1)
        self.assertNotEqual(original, changed)
        self.assertEqual(len(original), len(changed))
        profile.write_bytes(changed)
        os.utime(profile, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        result = self.tool(client, 'shin_query', {'query': 'readLimit'})
        self.assertFalse(result['ok'])
        self.assertNotIn('source_context', result)
        self.assertEqual(profile.read_bytes(), changed)

    def test_profile_change_guidance_requires_review_then_same_mcp_recovers(self):
        fixture = self.permanent_route(managed=True)
        self.start()
        client = self.adapter(fixture.root)
        self.assertTrue(self.tool(client, 'shin_query', {'query': 'readLimit'})['ok'])
        manifest = fixture.out / 'docs/kb/generated/manifest.json'
        original = manifest.read_bytes()
        profile = json.loads(fixture.profile_path.read_text())
        (fixture.root / 'firestore.md').write_text('# Firestore\n\nNative firestore execution.\n')
        profile['rootFiles'].append('firestore.md')
        profile['documentIncludePrefixes'] = ['README.md', 'firestore.md']
        fixture.profile_path.write_text(json.dumps(profile))
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            blocked = self.tool(client, 'shin_status', {})
            if blocked.get('error', {}).get('code') == 'route-revision-conflict':
                break
            time.sleep(.05)
        else:
            self.fail('profile change was not fenced: ' + str(blocked))
        self.assertEqual(manifest.read_bytes(), original)
        self.assertNotIn('source_context', blocked)
        hint = blocked['recovery']
        self.assertEqual(hint['kind'], 'operator-review')
        self.assertTrue(hint['approval_required'])
        self.assertTrue(hint['same_project_required'])
        self.assertTrue(hint['fresh_snapshot_required'])
        self.assertNotIn('retry_after_ms', hint)
        self.assertNotIn('next_tool', hint)
        self.assertIn('profile-review', hint['message'])
        # Status/query do not approve the profile; the exact owner action is separate.
        review = self.run_ce('profile-review', root=fixture.root)['profile_review']
        self.assertTrue(review['changed'])
        workspace = self.home / 'projects' / hashlib.sha256(str(fixture.root).encode()).hexdigest()
        grant_path = workspace / 'publication/state.json'
        unapproved = json.loads(grant_path.read_text())
        reviewed_bytes = fixture.profile_path.read_bytes()
        # Approval shares the publisher's writer lease. A busy refusal must not
        # change authority; retry only that refusal with the same reviewed bytes.
        with (workspace / 'observer.lock').open('rb') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            refused = self.run_ce('profile-accept', review['revision'], '--review-token', review['review_token'],
                                  root=fixture.root, expected=2)
            self.assertEqual(refused['error']['code'], 'writer-busy')
            self.assertEqual(json.loads(grant_path.read_text()), unapproved)
            self.assertEqual(manifest.read_bytes(), original)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            approval = subprocess.run([str(service.fixtures.TOOL), 'profile-accept', review['revision'],
                '--review-token', review['review_token'], '--root', str(fixture.root), '--home', str(self.home)],
                capture_output=True, text=True, timeout=max(.001, deadline - time.monotonic()),
                env={**os.environ, 'PATH': '', 'LC_ALL': 'C'})
            if approval.returncode == 0:
                self.assertFalse(approval.stderr)
                self.assertLessEqual(len(approval.stdout.encode()), 65536)
                accepted = json.loads(approval.stdout)
                self.assertTrue(accepted['ok'])
                self.assertEqual(accepted['approved_profile_hash'], review['revision'])
                self.assertFalse(accepted['index_mutated'])
                break
            self.assertEqual(approval.returncode, 2, approval.stdout + approval.stderr)
            self.assertFalse(approval.stdout)
            self.assertEqual(json.loads(approval.stderr)['error']['code'], 'writer-busy')
            self.assertEqual(json.loads(grant_path.read_text()), unapproved)
            self.assertEqual(fixture.profile_path.read_bytes(), reviewed_bytes)
            time.sleep(.02)
        else:
            self.fail('publisher did not release the profile writer')
        self.assertEqual(fixture.profile_path.read_bytes(), reviewed_bytes)
        self.assertEqual(json.loads(grant_path.read_text())['approved_profile_hash'], review['revision'])
        while time.monotonic() < deadline:
            result = self.tool(client, 'shin_query', {'query': 'readLimit'}, timeout=35)
            if result['ok']:
                break
            time.sleep(.05)
        else:
            self.fail('same MCP did not recover after approval: ' + str(result))
        self.assertTrue(result['canonical_ready'])
        self.assertIsNone(client.poll())
        read = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': result['snapshot_id']})
        self.assertTrue(read['native_read_complete'])

    def test_managed_refresh_preserves_gate_reasons_and_recovers(self):
        fixture = self.permanent_route(managed=True)
        self.start()
        client = self.adapter(fixture.root)
        original = (fixture.root / 'README.md').read_text()
        manifest = fixture.out / 'docs/kb/generated/manifest.json'
        accepted = manifest.read_bytes()
        (fixture.root / 'README.md').write_text(original + '\n[Unpublished document](missing-private-document.md)\n')
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            blocked = self.tool(client, 'shin_status', {})
            if blocked.get('error', {}).get('code') == 'refresh-validation-failed':
                break
            time.sleep(.05)
        else:
            self.fail('broken-link refresh refusal was not observed: ' + str(blocked))
        self.assertEqual(manifest.read_bytes(), accepted)
        self.assertNotIn('source_context', blocked)
        diagnostic = blocked['error']['diagnostic']
        doctor = next(g for g in diagnostic['gates'] if g['id'] == 'doctor')
        self.assertIn('broken-local-link', doctor['reasons'])
        self.assertIn('broken-local-link', blocked['error']['message'])
        self.assertIn('Report this blocker', blocked['error']['message'])
        self.assertNotIn('missing-private-document', json.dumps(diagnostic))
        native = self.run_ce('status', '--service', root=fixture.root, expected=2)
        self.assertEqual(native['error']['diagnostic'], diagnostic)
        project = next(p for p in self.raw('service-status')['result']['telemetry']['project_states']
                       if p['root'] == str(fixture.root))
        self.assertTrue(project['active_issue'])
        self.assertEqual(project['validation_diagnostic'], diagnostic)
        (fixture.root / 'README.md').write_text(original)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            current = self.tool(client, 'shin_query', {'query': 'readLimit'})
            if current['ok']:
                self.assertIn('return 23;', current['source_context'])
                break
            time.sleep(.05)
        else:
            self.fail('managed query did not recover after link repair: ' + str(current))
        project = next(p for p in self.raw('service-status')['result']['telemetry']['project_states']
                       if p['root'] == str(fixture.root))
        self.assertFalse(project['active_issue'])

    def test_managed_session_survives_restart_stale_snapshot_and_quality_failure(self):
        fixture = self.permanent_route(managed=True)
        external_state = (fixture.state / 'state.json').read_bytes()
        owner = (fixture.out / 'docs/kb/.shin-context-owner').read_bytes()
        daemon = self.start()
        client = self.adapter(fixture.root)
        other = self.adapter()
        initial = self.tool(client, 'shin_query', {'query': 'readLimit'})
        self.assertTrue(initial['ok'])
        self.assertIn('return 23;', initial['source_context'])
        self.assertEqual(initial['index'], str(fixture.out))
        initial_service = self.raw('service-status')['result']['instance_id']

        def current(value):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = self.tool(client, 'shin_query', {'query': 'readLimit'})
                if result['ok']:
                    self.assertIn(f'return {value};', result['source_context'])
                    return result
                self.assertNotIn('source_context', result)
                time.sleep(.05)
            self.fail('managed MCP query did not recover: ' + str(result))

        self.assertTrue(self.raw('service-stop')['ok'])
        daemon.communicate(timeout=15)
        self.assertEqual(daemon.returncode, 0)
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 31; }\n')
        unavailable = self.tool(client, 'shin_query', {'query': 'readLimit'})
        self.assertFalse(unavailable['ok'])
        self.assertEqual(unavailable['error']['code'], 'service-unavailable')
        self.assertNotIn('source_context', unavailable)
        self.assertIsNone(client.poll())
        self.assertEqual(self.rpc(client, 'ping', {})['result'], {})
        second_daemon = self.start()
        self.assertNotEqual(self.raw('service-status')['result']['instance_id'], initial_service)
        refreshed = current(31)
        self.assertNotEqual(refreshed['snapshot_id'], initial['snapshot_id'])
        stale_read = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': initial['snapshot_id']})
        self.assertFalse(stale_read['ok'])
        self.assertNotIn('source_context', stale_read)
        read = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': refreshed['snapshot_id']})
        self.assertTrue(read['ok'])
        self.assertIn('return 31;', read['source_context'])

        manifest = fixture.out / 'docs/kb/generated/manifest.json'
        accepted = manifest.read_bytes()
        original = (fixture.root / 'README.md').read_text()
        (fixture.root / 'README.md').write_text('# Unrelated\n\nNo required contract evidence.\n')
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 37; }\n')
        warning = current(37)
        self.assertNotEqual(manifest.read_bytes(), accepted)
        self.assertFalse(warning['canonical_ready'])
        self.assertTrue(warning['local_ready'])
        self.assertEqual(warning['project_quality'], 'degraded')
        self.assertEqual(warning['context_result']['availability'], 'ready')
        self.assertEqual(warning['context_result']['diagnostic_owner'], 'shin')
        self.assertEqual(warning['context_result']['search_checks'], 'warning')
        self.assertFalse(warning['context_result']['answer_assessed'])
        diagnostic = warning['quality_warning']['diagnostic']
        self.assertEqual(diagnostic['schema_version'], 'shin.validation-diagnostic.v1')
        eval_gate = next(g for g in diagnostic['gates'] if g['id'] == 'eval')
        missing = next(c for c in eval_gate['cases'] if 'missing-required-path' in c['reasons'])
        self.assertIn('README.md', missing['expected_paths'])
        self.assertNotIn('readLimit', json.dumps(diagnostic))
        self.assertNotIn(str(fixture.root), json.dumps(diagnostic))
        self.assertEqual(set(diagnostic), {'schema_version', 'gates', 'truncated'})
        for gate in diagnostic['gates']:
            self.assertLessEqual(set(gate), {'id', 'cases', 'error_code', 'reasons'})
            identifiers = [gate['id'], *gate.get('reasons', [])]
            if 'error_code' in gate:
                identifiers.append(gate['error_code'])
            for case in gate['cases']:
                self.assertLessEqual(set(case), {'id', 'reasons', 'expected_paths'})
                self.assertTrue({'id', 'reasons'} <= set(case))
                if 'expected_paths' in case:
                    self.assertLessEqual(len(case['expected_paths']), 2)
                    for path in case['expected_paths']:
                        self.assertFalse(path.startswith('/'))
                        self.assertNotIn('..', path.split('/'))
                identifiers.extend([case['id'], *case['reasons']])
            for identifier in identifiers:
                self.assertRegex(identifier, r'\A[A-Za-z0-9_.-]{1,96}\Z')
        native = self.run_ce('query', 'readLimit', '--service', root=fixture.root)
        self.assertEqual(native['quality_warning'], warning['quality_warning'])
        self.assertIn('return 37;', native['source_context'])
        for name in ('shin_read', 'shin_inspect'):
            result = self.tool(client, name, {'path': 'limits.js', 'snapshot': warning['snapshot_id']})
            self.assertTrue(result['ok'], result)
        stale = self.tool(client, 'shin_read', {'path': 'limits.js', 'snapshot': refreshed['snapshot_id']})
        self.assertFalse(stale['ok'])
        self.assertNotIn('source_context', stale)
        project = next(p for p in self.raw('service-status')['result']['telemetry']['project_states']
                       if p['root'] == str(fixture.root))
        self.assertFalse(project['active_issue'])
        self.assertEqual(project['quality_warning']['diagnostic'], diagnostic)
        self.assertNotEqual(project['query_phase'], 'blocked')
        self.assertIn('return 7;', self.tool(other, 'shin_query', {'query': 'readLimit'})['source_context'])
        # A new resident reader must retain the warning from the qualified cache.
        self.raw('service-stop')
        second_daemon.communicate(timeout=15)
        self.assertEqual(second_daemon.returncode, 0)
        self.start()
        self.assertEqual(current(37)['quality_warning'], warning['quality_warning'])

        (fixture.root / 'README.md').write_text(original)
        (fixture.root / 'limits.js').write_text('export function readLimit() { return 47; }\n')
        recovered = current(47)
        self.assertIsNone(recovered['quality_warning'])
        self.assertTrue(recovered['canonical_ready'])
        project = next(p for p in self.raw('service-status')['result']['telemetry']['project_states']
                       if p['root'] == str(fixture.root))
        self.assertFalse(project['active_issue'])
        self.assertNotEqual(project['query_phase'], 'blocked')
        self.assertNotEqual(recovered['snapshot_id'], refreshed['snapshot_id'])
        self.assertIsNone(client.poll())
        reconnected = self.adapter(fixture.root)
        self.assertEqual(self.tool(reconnected, 'shin_query', {'query': 'readLimit'})['snapshot_id'],
                         recovered['snapshot_id'])
        self.assertEqual(external_state, (fixture.state / 'state.json').read_bytes())
        self.assertEqual(owner, (fixture.out / 'docs/kb/.shin-context-owner').read_bytes())

    def test_missing_service_and_invalid_arguments_fail_closed(self):
        child = self.adapter()
        result = self.tool(child, 'shin_query', {'query': 'readLimit'})
        self.assertFalse(result['ok'])
        self.assertNotIn('source_context', result)
        self.assertFalse(self.tool(child, 'shin_query', {'query': ''})['ok'])
        self.assertFalse(self.tool(child, 'shin_read', {'path': 'limits.js'})['ok'])
        self.assertTrue(self.run_ce('query', 'readLimit')['ok'])

    def test_oversized_and_duplicate_key_frames_close_channel(self):
        for frame in [b'x' * 65537, b'{"jsonrpc":"2.0","id":1,"id":2}\n']:
            child = self.adapter()
            child.stdin.write(frame)
            child.stdin.flush()
            child.wait(timeout=10)
            self.assertEqual(child.returncode, 0)

    def test_cancel_is_prompt_typed_and_does_not_cancel_another_request(self):
        listener = self.delayed_service()
        child = self.adapter()
        first, left = self.pending_query(child, listener)
        second, right = self.pending_query(child, listener)
        self.notify_cancel(child, str(first))
        self.assertIn('result', self.rpc(child, 'ping', {}))
        self.assertEqual(select.select([left, right], [], [], 0.1)[0], [])
        started = time.monotonic()
        self.notify_cancel(child, first)
        self.assertEqual(left.recv(1), b'')
        result = self.response(child, first, timeout=2)['result']
        self.assertTrue(result['isError'])
        self.assertEqual(json.loads(result['content'][0]['text'])['error']['code'], 'service-request-cancelled')
        self.assertLess(time.monotonic() - started, 2)
        self.assertEqual(select.select([right], [], [], 0.1)[0], [])
        self.notify_cancel(child, second)
        self.assertEqual(right.recv(1), b'')
        self.assertTrue(self.response(child, second, timeout=2)['result']['isError'])

    def test_help_and_catalog_remain_available_during_two_source_calls(self):
        other=self.base/'control-scope';other.mkdir()
        (other/'limits.js').write_text('export function readLimit() { return 99; }\n')
        self.init(root=other)
        listener=self.delayed_service();child=self.adapter(roots=[self.root,other])
        initial=self.tool(child,'shin_projects',{})
        project=next(row['project'] for row in initial['projects'] if row['root']==str(self.root))
        first,left=self.pending_query(child,listener,project=project);second,right=self.pending_query(child,listener,project=project)
        started=time.monotonic();help_result=self.tool(child,'shin_help',{},timeout=2)
        self.assertTrue(help_result['ok']);self.assertLess(time.monotonic()-started,1)
        self.assertEqual(self.tool(child,'shin_projects',{})['projects'],initial['projects'])
        self.assertIn('tools',self.rpc(child,'tools/list',{})['result'])
        for request_id,connection in ((first,left),(second,right)):
            self.notify_cancel(child,request_id);self.assertEqual(connection.recv(1),b'')
            self.response(child,request_id,timeout=2)

    def test_lightweight_controls_keep_the_total_eight_request_bound(self):
        listener=self.delayed_service();child=self.adapter()
        held=[self.pending_query(child,listener) for _ in range(2)]
        held += [self.pending_query(child,listener,method='status') for _ in range(6)]
        denied=self.rpc(child,'tools/call',{'name':'shin_help','arguments':{}})
        self.assertIn('capacity',denied['error']['message'])
        for request_id,connection in held:
            self.notify_cancel(child,request_id);self.assertEqual(connection.recv(1),b'')
            self.response(child,request_id,timeout=2)
        self.assertTrue(self.tool(child,'shin_help',{})['ok'])

    def test_capacity_recovers_and_conflicting_ids_are_rejected(self):
        listener = self.delayed_service()
        child = self.adapter()
        first, left = self.pending_query(child, listener)
        second, right = self.pending_query(child, listener)
        def query(name):
            return {'name': 'shin_query', 'arguments': {'query': name}}
        third = self.send(child, 'tools/call', query('third'))
        fourth = self.send(child, 'tools/call', query('fourth'))
        denied = self.rpc(child, 'tools/call', query('overflow'))
        self.assertIn('capacity', denied['error']['message'])
        child.stdin.write((json.dumps({'jsonrpc': '2.0', 'id': str(third), 'method': 'ping'}) + '\n').encode())
        child.stdin.flush()
        self.assertIn('conflicts', self.response(child, str(third), timeout=2)['error']['message'])
        self.notify_cancel(child, str(third))
        self.assertIn('result', self.rpc(child, 'ping', {}, timeout=2))
        # Simulate cold readers holding both slots past the old 500 ms cutoff.
        self.assertEqual(select.select([listener], [], [], 0.65)[0], [])
        self.assertTrue(self.tool(child, 'shin_help', {}, timeout=2)['ok'])
        for request_id, connection, expected in [(first, left, 'third'), (second, right, 'fourth')]:
            self.notify_cancel(child, request_id)
            self.assertEqual(connection.recv(1), b'')
            self.response(child, request_id, timeout=2)
            replacement, request = self.accept_service_request(listener)
            self.assertEqual(request['query'], expected)
            self.assertGreaterEqual(request['readiness_wait_ms'], 5000)
            self.assertLess(request['readiness_wait_ms'], 19500)
            if expected == 'third':
                third_connection = replacement
            else:
                fourth_connection = replacement
        for request_id, connection in [(third, third_connection), (fourth, fourth_connection)]:
            self.notify_cancel(child, request_id)
            self.assertEqual(connection.recv(1), b'')
            self.response(child, request_id, timeout=2)

    def test_snapshot_read_shares_parent_wait_without_extra_capacity(self):
        service_process = self.start()
        child = self.adapter()
        identity = {'session_id': 'queue-test'}
        question = {'name': 'shin_query', 'arguments': {'query': 'readLimit', **identity}}
        query = self.tool(child, 'shin_query', question['arguments'])
        args = {**identity, 'snapshot': query['snapshot_id'], 'path': 'limits.js',
                'parent_request_id': query['request_trace']['request_id'],
                'range': {'start_line': 1, 'end_line': 1}}
        def read(**changes):
            return self.send(child, 'tools/call', {'name': 'shin_read', 'arguments': {**args, **changes}})

        service_process.send_signal(signal.SIGSTOP)
        try:
            held = [self.send(child, 'tools/call', question) for _ in range(2)]
            cancelled = read()
            queued = read()
            self.assertIn('capacity', self.response(child, read(), timeout=2)['error']['message'])
            self.notify_cancel(child, cancelled)
            self.assertEqual(self.response(child, cancelled, timeout=2)['error']['code'], -32800)
            # An unrelated read behind a valid follow-up must still expire.
            other = read(session_id='another-session')
            started = time.monotonic()
            self.assertIn('capacity', self.response(child, other, timeout=2)['error']['message'])
            self.assertGreaterEqual(time.monotonic() - started, 0.4)
            self.assertIn('result', self.rpc(child, 'ping', {}, timeout=2))
            self.assertNotIn(queued, child.responses)
        finally:
            service_process.send_signal(signal.SIGCONT)
        for request_id in held:
            self.assertFalse(self.response(child, request_id)['result'].get('isError', False))
        reply = json.loads(self.response(child, queued)['result']['content'][0]['text'])
        self.assertTrue(reply['read_complete'])
        self.assertEqual(reply['snapshot_id'], query['snapshot_id'])
        self.assertIn('return 7', reply['source_context'])

    def test_independent_admission_respects_real_execution_contention(self):
        for i in range(2):
            other = self.base / f'active-{i}'
            other.mkdir()
            (other / 'limits.js').write_text(f'export function readLimit() {{ return {8+i}; }}\n')
            self.init(root=other)
            self.roots.append(other)
        self.start()
        child = self.adapter(roots=self.roots)
        handles = {Path(row['root']): row['project'] for row in self.tool(child, 'shin_projects', {})['projects']}
        def args(root):
            return {'project': handles[root], 'query': 'readLimit'}
        # These workers have already started execution. A third project
        # cannot borrow a worker or convert contention into a readiness wait.
        pids = [self.hold_reader(root) for root in self.roots[:2]]
        try:
            held = [self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': args(root)})
                    for root in self.roots[:2]]
            self.wait_service_state(lambda s: s['query_workers'] == 2)
            reply = self.tool(child, 'shin_query', args(self.roots[2]), timeout=3)
            error = reply['error']
            self.assertEqual(error['code'], 'service-busy')
            self.assertEqual(error['diagnostic']['reason'], 'execution-capacity')
            self.assertFalse(error['diagnostic']['execution_started'])
            self.assertEqual(error['diagnostic']['execution_wait_limit_ms'], 500)
            self.assertIn('result', self.rpc(child, 'ping', {}, timeout=2))
        finally:
            for pid in pids:
                os.kill(pid, signal.SIGCONT)
        for ticket in held:
            self.assertFalse(self.response(child, ticket)['result'].get('isError', False))
        self.assertTrue(self.tool(child, 'shin_query', args(self.roots[2]))['ok'])

    def test_four_scoped_queries_share_the_same_source_bound_and_cancel_independently(self):
        for i in range(4):
            root = self.base / f'catalog-{i}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export const limit = {i};\n')
            self.init(root=root)
            self.roots.append(root)
        config = self.base / 'agent.json'
        self.live_config(config, self.roots)
        listener = self.delayed_service()
        child = self.adapter(config=config)
        projects = self.tool(child, 'shin_projects', {})['projects']
        held = [self.pending_query(child, listener, project=p['project']) for p in projects[:4]]
        extra = {'name': 'shin_query', 'arguments': {'project': projects[4]['project'], 'query': 'readLimit'}}
        self.assertIn('capacity', self.rpc(child, 'tools/call', extra, timeout=2)['error']['message'])
        self.assertTrue(self.tool(child, 'shin_help', {}, timeout=2)['ok'])
        self.assertEqual(select.select([listener], [], [], .1)[0], [])
        cancelled, peer = held.pop()
        self.notify_cancel(child, str(cancelled))
        self.assertIn('result', self.rpc(child, 'ping', {}, timeout=2))
        self.assertEqual(select.select([peer], [], [], .1)[0], [])
        self.notify_cancel(child, cancelled)
        self.assertEqual(peer.recv(1), b'')
        self.assertTrue(self.response(child, cancelled, timeout=2)['result']['isError'])
        retry = self.send(child, 'tools/call', extra)
        connection, request = self.accept_service_request(listener)
        self.assertEqual(request['root'], projects[4]['root'])
        self.live_config(config, [Path(p['root']) for p in projects[:4]])
        reply = {k:request[k] for k in ('schema_version', 'request_id', 'observer_version', 'core_version')}
        reply.update({'ok': True, 'result': {'ok': True, 'root': request['root'],
            'snapshot_id': 'fnv1a64:0123456789abcdef', 'source_context': 'withdrawn body'}})
        connection.sendall((json.dumps(reply) + '\n').encode())
        res = self.response(child, retry, timeout=2)['result']
        self.assertEqual(json.loads(res['content'][0]['text'])['error']['code'], 'mcp-project-denied')
        self.assertNotIn('withdrawn body', json.dumps(res))
        for ticket, peer in held:
            self.notify_cancel(child, ticket)
            self.assertEqual(peer.recv(1), b'')
            self.assertTrue(self.response(child, ticket, timeout=2)['result']['isError'])

    def test_cold_reader_waits_leave_independent_query_and_followup_runnable(self):
        from contextlib import ExitStack

        # Pick readers by their actual state. Both warming readers stay
        # behind real publication locks until the hot read has returned.
        for index in range(1, 7):
            root = self.base / f'books-{index}'
            root.mkdir()
            (root / 'limits.js').write_text(f'export function readLimit() {{ return {index + 7}; }}\n')
            self.init(root=root)
            self.roots.append(root)
        self.start(ready=False)
        state = self.wait_service_state(lambda s: len(s['qualified_projects']) == len(self.roots) and
            len(s['resident_projects']) == s['max_resident_projects'] and
            all(row['ready'] for row in s['resident_projects']), timeout=15)
        resident = {Path(row['root']) for row in state['resident_projects']}
        cold = [root for root in self.roots if root not in resident]
        self.assertEqual(len(cold), 2)
        child = self.adapter(roots=self.roots)
        catalog = self.tool(child, 'shin_projects', {})['projects']
        handles = {Path(row['root']): row['project'] for row in catalog}

        def ask(root):
            return self.send(child, 'tools/call', {'name': 'shin_query', 'arguments': {
                'project': handles[root], 'query': 'readLimit', 'diagnostic': True}})

        def answer(ticket, root):
            reply = self.response(child, ticket, timeout=3)
            value = json.loads(reply['result']['content'][0]['text'])
            self.assertTrue(value['ok'], value.get('error'))
            self.assertEqual(value['mcp_project'], handles[root])
            self.assertIn(f'return {self.roots.index(root) + 7};', value['source_context'])
            return value

        with ExitStack() as locks:
            for root in cold:
                workspace = self.home / 'projects' / hashlib.sha256(str(root).encode()).hexdigest()
                lock = locks.enter_context((workspace / 'index/docs/kb/.shin-context.lock').open('rb'))
                fcntl.flock(lock, fcntl.LOCK_EX)
            held = [ask(root) for root in cold]
            state = self.wait_service_state(lambda s: s['waiting_requests'] == 2 and s['query_workers'] == 0)
            self.assertEqual(state['max_query_workers'], 2)
            hot = [Path(row['root']) for row in state['resident_projects'] if row['ready']][:2]
            self.assertEqual(len(hot), 2)
            tickets = [ask(root) for root in hot]
            for root, ticket in zip(hot, tickets):
                query = answer(ticket, root)
                times = query['adapter_phase_ms']
                self.assertEqual(set(times), {'queue', 'dispatch', 'prepare', 'bridge', 'complete'})
                self.assertTrue(all(t >= 0 for t in times.values()))
                self.assertEqual(times['queue'], 0)
                self.assertGreaterEqual(times['bridge'], query['transport_duration_ms'])
                follow = self.send(child, 'tools/call', {'name': 'shin_read', 'arguments': {
                    'project': handles[root], 'snapshot': query['mcp_snapshot'], 'path': 'limits.js',
                    'parent_request_id': query['request_trace']['request_id']}})
                read = answer(follow, root)
                self.assertNotIn('adapter_phase_ms', read)
                self.assertEqual(read['mcp_snapshot'], query['mcp_snapshot'])
            self.assertFalse(set(held).intersection(child.responses))
            self.notify_cancel(child, held[0])
            self.assertTrue(self.response(child, held[0], timeout=2)['result']['isError'])
            self.wait_service_state(lambda s: s['waiting_requests'] == 1)
        answer(held[1], cold[1])
        self.assertTrue(self.tool(child, 'shin_help', {})['ok'])

    def test_source_admission_cancel_and_timeout_never_reach_service(self):
        listener = self.delayed_service()
        child = self.adapter()
        held = [self.pending_query(child, listener) for _ in range(2)]
        query = {'name': 'shin_query', 'arguments': {'query': 'readLimit'}}
        cancelled = self.send(child, 'tools/call', query)
        self.notify_cancel(child, cancelled)
        self.assertEqual(self.response(child, cancelled, timeout=2)['error']['code'], -32800)
        # The short read expires even though a longer-lived query is ahead of it.
        queued = self.send(child, 'tools/call', query)
        waiting = self.send(child, 'tools/call', {'name': 'shin_read', 'arguments': {'path': 'limits.js'}})
        self.assertIn('capacity', self.response(child, waiting, timeout=2)['error']['message'])
        self.notify_cancel(child, queued)
        self.assertEqual(self.response(child, queued, timeout=2)['error']['code'], -32800)
        for request_id, connection in held:
            self.notify_cancel(child, request_id)
            self.assertEqual(connection.recv(1), b'')
            self.response(child, request_id, timeout=2)
        self.assertIn('result', self.rpc(child, 'ping', {}))
        self.assertEqual(select.select([listener], [], [], 0.1)[0], [])
        self.finish_adapter(child)
        codes = {row['error_code'] for row in self.activity_rows()}
        self.assertIn('mcp-adapter-source-wait-timeout', codes)
        self.assertIn('service-request-cancelled', codes)

    def test_eof_and_termination_close_pending_service_calls(self):
        listener = self.delayed_service()
        for action in ['eof', 'terminate']:
            child = self.adapter()
            _, connection = self.pending_query(child, listener)
            started = time.monotonic()
            if action == 'eof':
                child.stdin.close()
                child.stdin = None
            else:
                child.terminate()
            self.assertEqual(connection.recv(1), b'')
            child.wait(timeout=2)
            self.assertEqual(child.returncode, 0)
            self.assertLess(time.monotonic() - started, 2)


if __name__ == '__main__':
    # Every case belongs to exactly one group. Each group gets its own CTest
    # deadline and failure output; direct invocation still runs every case.
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('--group', choices=('protocol', 'projects', 'bridge'))
    options, remaining = parser.parse_known_args()
    sys.argv[1:] = remaining
    if options.group:
        project_prefixes = ('test_external_route_', 'test_membership_candidate_', 'test_active_edits_',
                            'test_source_permission_', 'test_cold_reader_', 'test_profile_change_', 'test_managed_')
        def load_tests(loader, tests, pattern):
            groups = {'protocol': [], 'projects': [], 'bridge': []}
            for name in loader.getTestCaseNames(McpTests):
                group = 'protocol'
                if name.startswith('test_bridge_'):
                    group = 'bridge'
                elif name.startswith(project_prefixes):
                    group = 'projects'
                groups[group].append(McpTests(name))
            return unittest.TestSuite(groups[options.group])
    unittest.main()
