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
        self.probe = subprocess.CompletedProcess([], 0, '', str(self.build / 'tsan-report'))
        self.ok = subprocess.CompletedProcess([], 0, 'ordinary build', '')

    def test_uninstrumented_service_is_refused(self):
        with patch.object(subprocess, 'run', return_value=self.ok), \
                self.assertRaisesRegex(SystemExit, 'instrumented'):
            run_tsan.check(self.build, 'shin-ce')

    def test_silent_child_report_fails_a_successful_parent(self):
        def launch(command, **kwargs):
            if '--version' in command:
                return self.probe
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
        with patch.object(subprocess, 'run', side_effect=[self.probe, self.ok, failed]) as run, \
                self.assertRaisesRegex(SystemExit, 'status 1'):
            run_tsan.check(self.build, 'shin-ce', 'coordinator')
        self.assertEqual(previous.read_text(), 'previous')
        self.assertEqual(run.call_args.kwargs['env']['TSAN_OPTIONS'], 'halt_on_error=1')


if __name__ == '__main__':
    unittest.main()
