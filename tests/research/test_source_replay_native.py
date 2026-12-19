"""Smoke test the real source query and Observer view on a disposable project."""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

from evaluate_source_retrieval import compare


class NativeReplay(unittest.TestCase):
    def test_replay(self):
        core, recorder, profiles = sys.argv[1:]
        with TemporaryDirectory(prefix="shin-replay-") as directory:
            base = Path(directory).resolve()
            root, index, requests = base / "root", base / "index", base / "queries.json"
            root.mkdir()
            source = root / "queue.cpp"
            synthetic = "sk-" + "Q" * 64
            source.write_text('int pendingPackets() {\n  // token = "' + synthetic +
                              '";\n  return 1735;\n}\n', encoding="utf-8")
            subprocess.run([core, "--root", root, "--out-dir", index, "--profile-dir", profiles,
                            "--profile", "generic-source", "build"], check=True, capture_output=True)
            question = "Where is pendingPackets defined?"
            batch = {"project": "queue", "questions": [{"id": "case-a", "question": question}]}

            def replay():
                requests.write_text(json.dumps(batch), encoding="utf-8")
                return subprocess.run([recorder, root, index, profiles, "generic-source", requests], capture_output=True)

            run = replay()
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertNotIn(b"return 1735", run.stdout)
            self.assertNotIn(b"pendingPackets", run.stdout)
            self.assertNotIn(synthetic.encode(), run.stdout)
            rows = json.loads(run.stdout)
            labels = [dict(id="case-a", project="queue", snapshot=rows[0]["snapshot"], split="replay",
                           question_sha256=hashlib.sha256(question.encode()).hexdigest(),
                           alternatives=[[["queue.cpp", 1, 1], ["queue.cpp", 3, 4]]])]
            report = compare(labels, rows, rows)
            self.assertEqual(report["coverage_basis"], "nonblank-bytes")
            self.assertEqual(len(rows[0]["line_edges"]["bodies"]), len(rows[0]["bodies"]))
            self.assertEqual(report["counts"]["replay"]["after_visible_complete"], 1)
            self.assertFalse(report["changes"])
            hidden = [dict(labels[0], alternatives=[[["queue.cpp", 2, 2]]])]
            self.assertEqual(rows[0]["line_edges"]["candidate_hidden"]["1"], [[2, 2]])
            counts = compare(hidden, rows, rows)["counts"]["replay"]
            for stage in ("candidates", "native", "visible"):
                self.assertEqual(counts["after_" + stage + "_missing"], 1)
            batch["questions"].append(dict(batch["questions"][0]))
            duplicate = replay()
            self.assertNotEqual(duplicate.returncode, 0)
            self.assertEqual(duplicate.stdout, b"")
            batch["questions"].pop()
            source.write_text("int pendingPackets() { return 0; }\n", encoding="utf-8")
            stale = replay()
            self.assertNotEqual(stale.returncode, 0)
            self.assertEqual(stale.stdout, b"")


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
