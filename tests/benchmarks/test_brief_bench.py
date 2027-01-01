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
    def test_periodic_false_hit_does_not_disable_later_block_checks(self):
        # "ab" passes the old two-byte probe but misses the middle 'd'.
        # "axdb" also matches the middle, forcing full comparison and a
        # false block before the long run of misses and the final hit.
        for prefix in ("", "axdb"):
            with self.subTest(prefix=prefix):
                self.check_periodic_spelling(prefix)

    def check_periodic_spelling(self, prefix):
        with tempfile.TemporaryDirectory(prefix="shin-periodic-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            root.mkdir()
            (root / "README.md").write_text("# Entry\n" + prefix + "ab" * 256 + " acdb\n", encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            args = [root, output, PROFILES, "generic-source"]
            plain, profile = [json.loads(subprocess.check_output([driver, *args], input=b"acdb\n"))
                              for driver in (BENCH, PROFILE)]
            self.assertEqual(profile["compact_hash"], plain["compact_hash"])
            self.assertEqual(profile["evidence_count"], 1)
            work = profile["spelling_work"]
            if prefix:
                self.assertGreater(work["compact_false_blocks"], 0)
            else:
                self.assertEqual(work["compact_false_blocks"], 0)
            self.assertGreaterEqual(work["compact_skipped"], 16)
            self.assertLessEqual(work["compact_skipped"] + 16 * work["compact_false_blocks"],
                                 work["compact_positions"])

    def test_spelling_work_is_bounded_and_query_local(self):
        with tempfile.TemporaryDirectory(prefix="shin-spelling-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            root.mkdir()
            (root / "README.md").write_text("# Entry\n" + "c" * 512 + " client\n", encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            command = [PROFILE, root, output, PROFILES, "generic-source"]
            rows = subprocess.check_output(command, input=b"client\nunknownmarker\nclient\n")
            first, missing, again = map(json.loads, rows.splitlines())
            work = first["spelling_work"]
            self.assertEqual(first["evidence_count"], 1)
            self.assertGreater(work["compact_skipped"], 0)
            self.assertEqual(work["compact_skipped"] % 16, 0)
            self.assertLessEqual(work["compact_skipped"], work["compact_positions"])
            self.assertGreater(work["word_comparisons"], 0)
            self.assertLess(work["word_comparisons"], work["word_visited"])
            self.assertLessEqual(work["word_visited"], work["word_positions"])
            self.assertFalse(any(missing["spelling_work"].values()))
            self.assertEqual(work, again["spelling_work"])

    def test_shared_probe_rejects_an_entire_alias_group(self):
        with tempfile.TemporaryDirectory(prefix="shin-shared-probe-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            root.mkdir()
            (root / "README.md").write_text("# Entry\nClients guide.\n", encoding="utf-8")
            # The heading passes the byte mask for 'client' in the wrong
            # order. Both real spellings remain present in the body.
            (root / "guide.md").write_text("# Tneilc\nService clients, client.\n", encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            questions = b"client\nclients\nclient service\nclients service\n"
            rows = subprocess.check_output([PROFILE, root, output, PROFILES, "generic-source"], input=questions)
            results = list(map(json.loads, rows.splitlines()))
            self.assertEqual([r["evidence_count"] for r in results], [2, 2, 1, 1])
            for row in results:
                work = row["field_work"]
                self.assertGreater(work["shared_probe_misses"], 0)
                self.assertGreaterEqual(work["skipped_terms"], work["shared_probe_misses"])
                self.assertLessEqual(work["shared_probe_misses"] + work["byte_mask_rejections"],
                                     work["eligible_pairs"])

    def test_field_scores_expire_between_questions(self):
        with tempfile.TemporaryDirectory(prefix="shin-field-reuse-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            root.mkdir()
            (root / "orchard.cpp").write_text("".join(
                f"int item_{i}() {{ return {i}; }}\n" for i in range(12)), encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            # A path-only owner lookup can finish before a repeated field
            # needs scoring. Exercise two distinct groups on the same rows.
            command = [PROFILE, root, output, PROFILES, "generic-source"]
            questions = b"item orchard\nfunction orchard\nmissingword\nitem orchard\n"
            rows = subprocess.check_output(command, input=questions)
            first, other, empty, repeated = map(json.loads, rows.splitlines())
            isolated = json.loads(subprocess.check_output(command, input=b"function orchard\n"))
            for row in (first, other):
                plan = row["plan"]
                self.assertGreater(plan["field_score_reuses"], 0)
                self.assertLess(plan["field_score_reuses"], plan["field_score_probes"])
            self.assertEqual(other["plan"], isolated["plan"])
            self.assertEqual(other["compact_hash"], isolated["compact_hash"])
            self.assertEqual(empty["plan"]["field_score_probes"], 0)
            self.assertEqual(empty["plan"]["field_score_reuses"], 0)
            self.assertEqual(first["plan"], repeated["plan"])
            self.assertEqual(first["compact_hash"], repeated["compact_hash"])

    def test_prepared_field_accounting(self):
        result = json.loads(subprocess.check_output([ROW_BATCH]))
        self.assertTrue(result["synthetic"] and result["ok"])

    def test_source_fact_choices(self):
        with tempfile.TemporaryDirectory(prefix="shin-choices-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            root.mkdir()
            for i in range(12):
                (root / f"item{i}.cpp").write_text(f"int amber_{i}() {{ return 0; }}\n", encoding="utf-8")
            subprocess.check_output([CORE, "--root", root, "--out-dir", output, "--profile-dir",
                                     PROFILES, "--profile", "generic-source", "build"])
            questions = b"amber cobalt pebble violet bronze orchard crimson meadow\namber\n"
            rows = subprocess.check_output([PROFILE, root, output, PROFILES, "generic-source"], input=questions)
            wide, narrow = map(json.loads, rows.splitlines())
            choices = wide["source_fact_choices"]
            self.assertEqual(choices["considered"], 12)
            self.assertLessEqual(choices["retained"], choices["admitted"])
            self.assertEqual(choices["retained"], 4)
            self.assertEqual(narrow["source_fact_choices"], {"considered": 0, "admitted": 0, "retained": 0})

    def test_compact_results_and_peak_memory(self):
        with tempfile.TemporaryDirectory(prefix="shin-brief-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            (root / "docs").mkdir(parents=True)
            (root / "README.md").write_text("# Entry\nEpsilon zeta eta theta.\n", encoding="utf-8")
            # The heading survives whole-field pruning but cannot match every
            # group. The body still supplies the compound phrase.
            (root / "docs/first.md").write_text("# Reference alpha gamma\nAlpha beta gamma delta.\n", encoding="utf-8")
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
                self.assertGreater(timed["field_work"]["pruned_fields"], 0)
                self.assertLess(timed["field_work"]["pruned_fields"], timed["field_work"]["input_fields"])
                self.assertGreater(timed["field_work"]["byte_mask_rejections"], 0)
                self.assertLess(timed["field_work"]["byte_mask_rejections"], timed["field_work"]["eligible_pairs"])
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
