#!/usr/bin/env python3
"""Bound cold admission independently of the long service/recovery suite."""
import fcntl
import hashlib
import json
import os
import signal
import time
import unittest

import local_service_test as service


class ColdAdmissionTests(unittest.TestCase):
    setUp = service.LocalServiceTests.setUp
    init = service.LocalServiceTests.init
    run_ce = service.LocalServiceTests.run_ce
    start = service.LocalServiceTests.start
    connect = service.LocalServiceTests.connect
    receive = service.LocalServiceTests.receive
    frame = service.LocalServiceTests.frame
    raw = service.LocalServiceTests.raw

    def test_cold_demand_wakes_idle_requalification(self):
        self.start()
        deadline = time.monotonic() + 45
        while True:
            status = self.raw('service-status')['result']
            row = status['telemetry']['project_states'][0]
            if row['phase'] == 'current' and row.get('retry_after_ms') == 30000:
                break
            self.assertLess(time.monotonic(), deadline, status)
            time.sleep(.03)
        # Lose only this disposable process, leaving sources, authority and the
        # qualified publication untouched. An idle refresh is nearly 30s away.
        reader = status['resident_projects'][0]
        os.kill(reader['pid'], signal.SIGTERM)
        deadline = time.monotonic() + 2
        while self.raw('service-status')['result']['resident_projects']:
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        with self.connect() as client:
            client.settimeout(3)
            started = time.monotonic()
            client.sendall((json.dumps(self.frame('query', query='readLimit', request_id='idle-cold')) + '\n').encode())
            response = self.receive(client)
            self.assertTrue(response['ok'], response)
            self.assertIn('return 7', response['result']['source_context'])
            self.assertLess(time.monotonic() - started, 3)
        metric = self.raw('service-status')['result']['telemetry']['request_metrics']['recent'][-1]
        self.assertEqual(metric['reader_state'], 'cold')
        self.assertGreater(metric['wait_ms'], 0)

    def test_cold_demand_survives_short_refusal_behind_another_refresh(self):
        other = self.base / 'other'
        other.mkdir()
        (other / 'limits.js').write_text('export function readLimit() { return 91; }\n')
        (other / 'README.md').write_text('# Limits\n\nreadLimit owns the ceiling.\n')
        self.init(root=other)
        # Occupy both eligible workers. With only one locked index a
        # spare worker can correctly satisfy the very first cold request.
        blocked = self.base / 'second-blocker'
        blocked.mkdir()
        (blocked / 'limits.js').write_text('export function readLimit() { return 12; }\n')
        self.init(root=blocked)
        self.roots.extend([blocked, other])
        self.start()
        deadline = time.monotonic() + 25
        while True:
            status = self.raw('service-status')['result']
            if all(r['phase'] == 'current' and r.get('retry_after_ms') == 15000
                   for r in status['telemetry']['project_states']):
                break
            self.assertLess(time.monotonic(), deadline, status)
            time.sleep(.03)
        workspace = service.fixtures.LocalProjectTests.workspace(self)
        second = self.home / 'projects' / hashlib.sha256(str(blocked).encode()).hexdigest()
        target = self.home / 'projects' / hashlib.sha256(str(other).encode()).hexdigest()
        with (workspace / 'index/docs/kb/.shin-context.lock').open('rb') as lock, \
             (second / 'index/docs/kb/.shin-context.lock').open('rb') as lock2, \
             (target / 'index/docs/kb/.shin-context.lock').open('rb') as target_lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            fcntl.flock(lock2, fcntl.LOCK_EX)
            (blocked / 'limits.js').write_text('export function readLimit() { return 18; }\n')
            (self.root / 'limits.js').write_text('export function readLimit() { return 73; }\n')
            deadline = time.monotonic() + 3
            while True:
                status = self.raw('service-status')['result']
                active = [r['root'] for r in status['telemetry']['project_states']
                          if r['root'] in (str(self.root), str(blocked)) and r['phase'] == 'checking']
                if (len(active) == 2 and status['refresh_workers'] == 2) or (
                        len(active) == 1 and status['refresh_workers'] == 1 and status['refresh_pair_refusal']):
                    break
                self.assertLess(time.monotonic(), deadline, status)
                time.sleep(.02)
            if len(active) == 1:
                # A pressure refusal is transient. The second slot may open
                # during the five-second wait and correctly serve the request.
                # Hold the target publication only in that fallback case.
                fcntl.flock(target_lock, fcntl.LOCK_EX)
            reader = next(r for r in status['resident_projects'] if r['root'] == str(other))
            os.kill(reader['pid'], signal.SIGTERM)
            deadline = time.monotonic() + 2
            while any(r['root'] == str(other) for r in self.raw('service-status')['result']['resident_projects']):
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            started = time.monotonic()
            response = self.raw('query', root=other, query='readLimit')
            self.assertFalse(response['ok'], response)
            self.assertEqual(response['error']['code'], 'project-updating', response)
            self.assertFalse(response['error']['diagnostic']['execution_started'])
            self.assertLess(time.monotonic() - started, 7)
            fcntl.flock(lock2, fcntl.LOCK_UN)
            fcntl.flock(lock, fcntl.LOCK_UN)
        # No second project request to wake it: the initial demand must remain
        # queued after the explicit refusal, without restarting the whole service.
        deadline = time.monotonic() + 3
        while True:
            status = self.raw('service-status')['result']
            if any(r['root'] == str(other) and r['ready'] for r in status['resident_projects']):
                break
            self.assertLess(time.monotonic(), deadline, status)
            time.sleep(.02)
        response = self.raw('query', root=other, query='readLimit')
        self.assertTrue(response['ok'], response)
        self.assertIn('return 91', response['result']['source_context'])


if __name__ == '__main__':
    unittest.main()
