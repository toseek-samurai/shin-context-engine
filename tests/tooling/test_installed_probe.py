#!/usr/bin/env python3
import json
import unittest
from unittest.mock import patch
from probe_installed_local_service import locator, measure_mcp, measure_parallel


class McpTimingTests(unittest.TestCase):
    def response(self, snapshot='same'):
        value = {'ok': True, 'local_ready': True, 'snapshot_id': snapshot, 'transport_duration_ms': 5,
                 'source_context': 'private text',
                 'adapter_phase_ms': {'queue': 0.5, 'dispatch': 0.25, 'prepare': 0.5, 'bridge': 5.5, 'complete': 0.25},
                 'phase_ms': {'retrieval': 2, 'admission': 1, 'final_verification': 1}}
        return {'content': [{'text': json.dumps(value)}]}

    def test_warm_samples_use_same_project_and_keep_only_timings(self):
        def rpc(method, params):
            self.assertEqual(method, 'tools/call')
            self.assertEqual(params, {'name': 'shin_query', 'arguments': {'query': 'private query', 'diagnostic': True}})
            return self.response()

        times = [0, 8_000_000, 10_000_000, 20_000_000]
        with patch('probe_installed_local_service.time.monotonic_ns', side_effect=times):
            timing = measure_mcp(rpc, 'private query', 'same', 2)
        self.assertEqual(timing['ms']['wall'], {'p50': 9, 'p95': 10})
        self.assertEqual(timing['ms']['outside_transport'], {'p50': 4, 'p95': 5})
        self.assertEqual(timing['ms']['adapter_queue'], {'p50': 0.5, 'p95': 0.5})
        self.assertEqual(timing['ms']['outside_adapter'], {'p50': 2, 'p95': 3})
        self.assertNotIn('private', json.dumps(timing))

    def test_missing_malformed_or_overlapping_adapter_timings_fail(self):
        for change in ({'queue': -1}, {'dispatch': True}, {'bridge': 4}, {'prepare': float('nan')},
                       {'extra': 1}, {'complete': 50}, None):
            reply = self.response()
            body = reply['content'][0]
            value = json.loads(body['text'])
            if change is None:
                del value['adapter_phase_ms']
            else:
                value['adapter_phase_ms'].update(change)
            body['text'] = json.dumps(value)
            with patch('probe_installed_local_service.time.monotonic_ns', side_effect=[0, 8_000_000]):
                with self.assertRaisesRegex(RuntimeError, 'invalid-timing'):
                    measure_mcp(lambda *_: reply, 'query', 'same', 1)

    def test_changed_snapshot_and_refusals_cannot_be_fast_samples(self):
        for reply in [self.response('other'), {'isError': True}]:
            with self.assertRaises(RuntimeError):
                measure_mcp(lambda *_: reply, 'query', 'same', 1)

    def scoped_reply(self, project):
        reply = self.response()
        body = reply['content'][0]
        value = json.loads(body['text'])
        value.update(mcp_project=project, mcp_snapshot=project + '/same')
        body['text'] = json.dumps(value)
        return reply

    def test_parallel_samples_rotate_inputs_and_match_reversed_responses(self):
        projects = [(name, 'private query', 'same') for name in ('east', 'west', 'north', 'south')]
        orders = []
        def batch(calls):
            order = [params['arguments']['project'] for _, params in calls]
            orders.append(order)
            return [(i, self.scoped_reply(order[i]), 20 - i) for i in reversed(range(4))]
        result = measure_parallel(batch, projects, 4)
        for position in range(4):
            self.assertEqual(len({row[position] for row in orders}), 4)
            self.assertEqual(result['position_ms'][position]['wall']['p50'], 20 - position)
        self.assertEqual(result['first_ms']['p50'], 17)
        self.assertEqual(result['last_ms']['p95'], 20)
        self.assertNotIn('private', json.dumps(result))
        self.assertNotIn('east', json.dumps(result))

    def test_parallel_samples_reject_missing_duplicate_or_crossed_responses(self):
        projects = [('a', 'one', 'same'), ('b', 'two', 'same')]
        a, b = self.scoped_reply('a'), self.scoped_reply('b')
        for replies in ([(0, a, 10)], [(0, a, 10), (0, a, 11)], [(0, b, 10), (1, a, 11)]):
            with self.assertRaises(RuntimeError):
                measure_parallel(lambda _: replies, projects, 1)


class LocatorTests(unittest.TestCase):
    def test_source_locator_precedes_documents(self):
        self.assertEqual(locator({
            'source_context': 'SHIN {"locator_columns":["path"]}\nSOURCE 1 ["src/a.cpp"]',
            'document_context': {'evidence': [{'path': 'docs/a.md'}]},
        }), ('src/a.cpp', 'source'))

    def test_document_only_project(self):
        self.assertEqual(locator({
            'source_context': 'SHIN {"locator_columns":["path"]}',
            'document_context': {'evidence': [{'path': 'docs/contract.json'}]},
        }), ('docs/contract.json', 'document'))

    def test_no_evidence_is_not_success(self):
        with self.assertRaisesRegex(RuntimeError, 'no-source-or-document-locator'):
            locator({'source_context': '', 'document_context': {'evidence': []}})


if __name__ == '__main__':
    unittest.main()
