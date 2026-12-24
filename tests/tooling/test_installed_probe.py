#!/usr/bin/env python3
import json
import unittest
from unittest.mock import patch
from probe_installed_local_service import locator, measure_mcp


class McpTimingTests(unittest.TestCase):
    def response(self, snapshot='same'):
        value = {'ok': True, 'local_ready': True, 'snapshot_id': snapshot, 'transport_duration_ms': 5,
                 'source_context': 'private text',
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
        self.assertNotIn('private', json.dumps(timing))

    def test_changed_snapshot_and_refusals_cannot_be_fast_samples(self):
        for reply in [self.response('other'), {'isError': True}]:
            with self.assertRaises(RuntimeError):
                measure_mcp(lambda *_: reply, 'query', 'same', 1)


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
