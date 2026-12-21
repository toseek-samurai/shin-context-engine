"""Exercise both Brief drivers on one snapshot, with no timing thresholds."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CORE, BENCH, PROFILE, ROW_BATCH = (sys.argv.pop(1) for _ in range(4))
PROFILES = Path(__file__).resolve().parents[2] / "profiles"


class BenchmarkSmoke(unittest.TestCase):
    def test_prepared_field_accounting(self):
        result = json.loads(subprocess.check_output([ROW_BATCH]))
        self.assertTrue(result["synthetic"] and result["ok"])

    def test_compact_results_and_peak_memory(self):
        with tempfile.TemporaryDirectory(prefix="shin-brief-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            (root / "docs").mkdir(parents=True)
            (root / "README.md").write_text("# Entry\nEpsilon zeta eta theta.\n", encoding="utf-8")
            (root / "docs/first.md").write_text("# Reference\nAlpha beta gamma delta.\n", encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            questions = b"alpha beta gamma delta epsilon zeta eta theta\nalpha beta\nalpha-beta gamma delta\n"

            def measure(driver):
                data = subprocess.check_output([driver, root, output, PROFILES, "generic-source"], input=questions)
                rows = [json.loads(line) for line in data.splitlines()]
                self.assertEqual([row["ordinal"] for row in rows], [1, 2, 3])
                self.assertEqual([row["evidence_count"] for row in rows], [2, 1, 1])
                for row in rows:
                    self.assertGreater(row["peak_rss_bytes"], 0)
                return rows

            baseline, instrumented = measure(BENCH), measure(PROFILE)
            for plain, timed in zip(baseline, instrumented):
                self.assertEqual(plain["snapshot"], timed["snapshot"])
                self.assertEqual(plain["compact_hash"], timed["compact_hash"])
                self.assertGreater(timed["field_work"]["byte_mask_rejections"], 0)
                keys = timed["key_work"]
                self.assertLessEqual(keys["exact_probes"], keys["length_matches"])
                self.assertGreater(timed["phases"]["offsets"]["calls"], 0)
                self.assertEqual(set(timed["candidate_strategies"]), {"empty", "single", "probe", "dense", "sparse"})
            self.assertGreater(sum(sum(row["candidate_strategies"].values()) for row in instrumented), 0)
            compound = instrumented[-1]["key_work"]
            self.assertGreater(compound["exact_probes"], 0)
            self.assertLess(compound["exact_probes"], compound["length_matches"])
            self.assertEqual(compound["phrase_normalizations"], 0)


if __name__ == "__main__":
    unittest.main()
