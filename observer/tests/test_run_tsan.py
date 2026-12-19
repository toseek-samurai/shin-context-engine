"""Regression checks for evidence that must stop the thread gate."""
from contextlib import redirect_stderr
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import run_tsan


class ThreadGateTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.build = Path(directory.name)
        self.probe_path = self.build / 'tsan-report.987'
        self.ok = subprocess.CompletedProcess([], 0, 'ordinary build', '')

    def probe(self):
        self.probe_path.write_text('    #0 __sanitizer_print_stack_trace\n')
        return self.ok

    def test_uninstrumented_service_is_refused(self):
        help_only = subprocess.CompletedProcess([], 0, '', str(self.build / 'tsan-report'))
        with patch.object(subprocess, 'run', return_value=help_only), redirect_stderr(io.StringIO()), \
                self.assertRaisesRegex(SystemExit, 'instrumented'):
            run_tsan.check(self.build, 'shin-ce')

    def test_probe_does_not_hide_a_real_finding(self):
        def launch(*args, **kwargs):
            self.probe_path.write_text('WARNING: ThreadSanitizer: data race\n    #0 function\n')
            return self.ok

        with patch.object(subprocess, 'run', side_effect=launch), redirect_stderr(io.StringIO()), \
                self.assertRaisesRegex(SystemExit, 'Unexpected sanitizer output'):
            run_tsan.check(self.build, 'shin-ce')
        self.assertTrue(self.probe_path.exists())

    def test_silent_child_report_fails_a_successful_parent(self):
        def launch(command, **kwargs):
            if '--version' in command:
                self.assertNotIn('TSAN_OPTIONS', kwargs['env'])
                self.assertEqual(kwargs['env']['SHIN_TSAN_PROBE'], '1')
                return self.probe()
            self.assertFalse(self.probe_path.exists())
            self.assertNotIn('SHIN_TSAN_PROBE', kwargs['env'])
            (self.build / 'tsan-report.123').write_text('worker report')
            return self.ok

        with patch.object(subprocess, 'run', side_effect=launch), \
                redirect_stderr(io.StringIO()) as log, self.assertRaisesRegex(SystemExit, 'produced a report'):
            run_tsan.check(self.build, 'shin-ce')
        self.assertIn('worker report', log.getvalue())

    def test_previous_report_is_preserved_without_masking_a_failed_test(self):
        previous = self.build / 'tsan-report.456'
        previous.write_text('previous')
        failed = subprocess.CompletedProcess([], 1)
        def launch(command, **kwargs):
            if '--version' in command:
                return self.probe()
            return self.ok if command == ['coordinator'] else failed

        with patch.object(subprocess, 'run', side_effect=launch) as run, \
                self.assertRaisesRegex(SystemExit, 'status 1'):
            run_tsan.check(self.build, 'shin-ce', 'coordinator')
        self.assertEqual(previous.read_text(), 'previous')
        self.assertEqual(run.call_args.kwargs['env']['TSAN_OPTIONS'], 'halt_on_error=1')


if __name__ == '__main__':
    unittest.main()
