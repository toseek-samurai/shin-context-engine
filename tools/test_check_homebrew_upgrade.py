import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

from check_homebrew_upgrade import Cancelled, CleanupPending, group_running, run_attempt


WORKER = r"""
import json
import os
from pathlib import Path
import signal
import sys
import time

marker, mode = sys.argv[1:]
marker = Path(marker)
deadline = time.monotonic() + 12
if os.fork():
    while time.monotonic() < deadline and (mode != "orphan" or not marker.exists()):
        time.sleep(0.02)
    os._exit(0)

workspace = Path.cwd()
def term(_signal, _frame):
    marker.with_suffix(".term").write_text(str(workspace.is_dir()))
signal.signal(signal.SIGTERM, term)
with Path("tmp_pack").open("wb") as pack:
    Path("tmp_pack").unlink()
    marker.with_suffix(".pending").write_text(json.dumps({"group": os.getpgrp(), "workspace": str(workspace)}))
    marker.with_suffix(".pending").replace(marker)
    while time.monotonic() < deadline:
        pack.seek(0)
        pack.write(b"x" * 4096)
        pack.flush()
        time.sleep(0.02)
"""


def drive_fixture(parent, mode):
    try:
        run_attempt(
            lambda runner: runner.run(sys.executable, "-c", WORKER, parent / "ready.json", mode),
            parent, 2 if mode == "timeout" else 8,
        )
        return 0
    except subprocess.TimeoutExpired:
        return 124
    except Cancelled as error:
        return 128 + error.signum
    except RuntimeError:
        return 1


@unittest.skipUnless(sys.platform == "darwin", "requires macOS process groups and kqueue")
class HomebrewProcessTests(unittest.TestCase):
    def check_interruption(self, mode, expected, signum=None):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            driver = subprocess.Popen([sys.executable, "-B", __file__, "--fixture", str(parent), mode],
                                      start_new_session=True)
            try:
                marker = parent / "ready.json"
                until = time.monotonic() + 6
                while not marker.exists() and driver.poll() is None and time.monotonic() < until:
                    time.sleep(0.02)
                self.assertTrue(marker.exists(), "fixture did not open its temporary pack")
                evidence = json.loads(marker.read_text())
                if signum:
                    driver.send_signal(signum)
                self.assertEqual(driver.wait(timeout=12), expected)
                self.assertEqual(marker.with_suffix(".term").read_text(), "True")
                self.assertFalse(group_running(evidence["group"]))
                self.assertFalse(Path(evidence["workspace"]).exists())
            finally:
                if driver.poll() is None:
                    driver.terminate()
                    driver.wait(timeout=15)

    def test_timed_out_command_stops_its_descendants_before_cleanup(self):
        self.check_interruption("timeout", 124)

    def test_cancelled_check_stops_its_descendants_before_cleanup(self):
        for signum in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signum=signum):
                self.check_interruption("cancel", 128 + signum, signum)

    def test_successful_leader_with_a_live_descendant_is_rejected(self):
        self.check_interruption("orphan", 1)

    def test_attempts_use_distinct_directories(self):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            workspaces = []
            for _ in range(2):
                run_attempt(lambda runner: workspaces.append(runner.workspace), parent, 2)
            self.assertEqual(len(set(workspaces)), 2)
            self.assertEqual(list(parent.iterdir()), [])

    def test_unconfirmed_group_exit_keeps_attempt_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            def pending(runner):
                (runner.workspace / "evidence").touch()
                raise CleanupPending("Cannot confirm process group exit")

            parent = Path(directory)
            with self.assertRaisesRegex(CleanupPending, "Preserved"):
                run_attempt(pending, parent, 2)
            self.assertEqual(len(list(parent.glob("shin-brew-upgrade-*/evidence"))), 1)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--fixture"]:
        sys.exit(drive_fixture(Path(sys.argv[2]), sys.argv[3]))
    unittest.main()
