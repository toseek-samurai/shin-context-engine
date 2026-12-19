"""Paired replay checks. No models, working copies or project indexes required."""

from copy import deepcopy
import unittest

from evaluate_source_retrieval import assess, compare, coverage


class SourceRetrieval(unittest.TestCase):
    def setUp(self):
        identity = dict(id="q1", project="library", snapshot="v1", question_sha256="d" * 64)
        self.label = dict(identity, split="holdout", alternatives=[
            [["reader.c", 4, 9], ["guard.c", 1, 1]], [["bridge.c", 10, 20]]])
        self.trial = dict(identity, response_bytes=2048, candidates=[["reader.c", 4, 9]],
                          bodies=[dict(range=["reader.c", 4, 6], hidden=[]),
                                  dict(range=["reader.c", 7, 9], hidden=[]),
                                  dict(range=["guard.c", 1, 2], hidden=[])], shown=[1, 2, 3])
        self.old = dict(self.trial, shown=[1])

    def test_all_required_spans_and_receipt(self):
        result = compare([self.label], [self.old], [self.trial])
        self.assertTrue(result["holdout_gain_without_visible_losses"])
        self.assertEqual(result["changes"], {"q1": {"visible": ["partial", "complete"]}})
        self.assertEqual(result["counts"]["holdout"]["before_native_complete"], 1)
        self.assertEqual(result["counts"]["holdout"]["before_incomplete_projection"], 1)
        self.assertEqual(result["counts"]["holdout"]["after_completed_by_context"], 1)
        self.assertEqual(result["answer_correctness"], "unassessed")

    def test_disjoint_alternatives(self):
        choices = self.label["alternatives"]
        self.assertEqual(coverage(choices, [["bridge.c", 10, 20]]), "complete")
        self.assertEqual(coverage(choices, [["bridge.c", 10, 19], ["reader.c", 4, 9]]), "partial")
        self.assertEqual(coverage(choices, [["bridge.c", 8, 9]]), "missing")

    def test_delivery_gain_cannot_hide_a_candidate_regression(self):
        promoted = dict(self.old, candidates=[["bridge.c", 10, 20]])
        result = compare([self.label], [promoted], [self.trial])
        self.assertTrue(result["holdout_gain_without_visible_losses"])
        self.assertFalse(result["no_stage_regressions"])
        project = result["by_project"]["library"]
        self.assertEqual(project["before_candidates_complete"], 1)
        self.assertEqual(project["candidates_lost"], 1)
        self.assertEqual(project["visible_gained"], 1)
        self.assertTrue(compare([self.label], [self.old], [self.trial])["no_stage_regressions"])

    def test_redacted_lines_are_not_evidence(self):
        trial = deepcopy(self.trial)
        trial["bodies"][1]["hidden"] = [[8, 8]]
        report = compare([self.label], [self.trial], [trial])
        self.assertEqual(report["changes"]["q1"]["visible"], ["complete", "partial"])
        self.assertFalse(report["holdout_gain_without_visible_losses"])

    def test_context_displacement_is_separate_from_label_coverage(self):
        # The second guard line is outside the label. It was still readable.
        changed = deepcopy(self.trial)
        changed["bodies"][2]["hidden"] = [[2, 2]]
        result = compare([self.label], [self.trial], [changed])
        self.assertTrue(result["no_stage_regressions"])
        self.assertEqual(result["changes"], {})
        self.assertEqual(result["displaced_context_cases"], ["q1"])
        self.assertEqual(result["by_project"]["library"]["context_displaced"], 1)
        self.assertEqual(result["counts"]["holdout"]["context_displaced"], 1)
        self.assertEqual(compare([self.label], [changed], [self.trial])["displaced_context_cases"], [])

    def test_context_audit_combines_complementary_edges_but_not_gaps(self):
        old = dict(self.old, line_edges=dict(candidates=[[]], bodies=[[], [], []]))
        split = dict(self.trial, shown=[1, 2], bodies=[
            dict(range=["reader.c", 6, 6], hidden=[]), dict(range=["reader.c", 4, 6], hidden=[])],
            line_edges=dict(candidates=[[]], bodies=[[[6, 3, 7, 7]], [[6, 0, 3, 7]]]))
        self.assertEqual(compare([self.label], [old], [split])["displaced_context_cases"], [])
        split["line_edges"]["bodies"][0][0] = [6, 4, 7, 7]
        self.assertEqual(compare([self.label], [old], [split])["displaced_context_cases"], ["q1"])

    def test_only_newline_is_not_evidence_and_disjoint_parts_can_join(self):
        label = dict(self.label, alternatives=[[["reader.c", 6, 6]]])
        row = dict(self.trial, candidates=[["reader.c", 6, 8]], bodies=[
            dict(range=["reader.c", 6, 8], hidden=[]), dict(range=["reader.c", 4, 6], hidden=[])],
            shown=[1], line_edges=dict(candidates=[[[6, 10, 10, 10]]],
                                       bodies=[[[6, 10, 10, 10]], [[6, 0, 5, 10]]]))
        result = assess(label, row)
        self.assertFalse(result["original_overlap"])
        self.assertEqual((result["candidates"], result["native"], result["visible"]),
                         ("missing", "partial", "missing"))
        row["line_edges"]["bodies"][0][0] = [6, 5, 10, 10]
        self.assertEqual(assess(label, row)["native"], "complete")
        self.assertEqual(assess(label, row)["visible"], "partial")
        both = dict(row, shown=[1, 2])
        report = compare([label], [row], [both])
        self.assertEqual(report["coverage_basis"], "nonblank-bytes")
        self.assertTrue(report["holdout_gain_without_visible_losses"])
        row["line_edges"]["bodies"][0][0] = [6, 6, 10, 10]
        self.assertEqual(assess(label, both)["visible"], "partial")
        row["line_edges"]["bodies"][0][0] = [6, 4, 10, 10]
        self.assertEqual(assess(label, both)["visible"], "complete")
        row["bodies"][1]["hidden"] = [[6, 6]]
        self.assertEqual(assess(label, both)["visible"], "partial")

    def test_redacted_candidate_is_not_evidence_even_if_the_body_was_omitted(self):
        row = dict(self.trial, bodies=[], shown=[], line_edges=dict(
            candidates=[[]], bodies=[], candidate_hidden={"1": [[6, 6]]}))
        target = dict(self.label, alternatives=[[["reader.c", 6, 6]]])
        self.assertEqual(assess(target, row)["candidates"], "missing")
        for invalid in ({"0": [[6, 6]]}, {"2": [[6, 6]]}, {"1": [[3, 3]]}, []):
            row["line_edges"]["candidate_hidden"] = invalid
            with self.subTest(hidden=invalid), self.assertRaises(ValueError):
                assess(target, row)

    def test_line_edges_must_be_consistent_and_paired(self):
        edges = dict(candidates=[[]], bodies=[[], [], []])
        trial = dict(self.trial, line_edges=edges)
        with self.assertRaises(ValueError):
            compare([self.label], [self.old], [trial])
        for invalid in ([[4, 0, 5, 3]], [[5, 1, 2, 3]], [[6, 0, 2, 4]] * 2, [[6, False, 2, 4]]):
            edges["bodies"][0] = invalid
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                assess(self.label, trial)
        edges["bodies"] = []
        with self.assertRaises(ValueError):
            assess(self.label, trial)

    def test_replay_regression_blocks_transfer(self):
        another = dict(id="q2", project="old", snapshot="old-v1")
        report = compare([self.label, dict(self.label, **another, split="replay")],
                         [self.old, dict(self.trial, **another)], [dict(self.old, **another), self.trial])
        self.assertFalse(report["holdout_gain_without_visible_losses"])
        self.assertEqual(report["counts"]["holdout"]["new_complete"], 1)

    def test_fail_closed(self):
        for change in (dict(snapshot="v2"), dict(project="another"), dict(question_sha256="1" * 64),
                       dict(candidates=[["a", 1, 1]] * 3), dict(candidates=[[str(i), 1, 3] for i in range(9)]),
                       dict(response_bytes=8193), dict(shown=[0]), dict(shown=[1, 1]), dict(shown=[True]),
                       dict(bodies=[dict(range=["x", 1, 2], hidden=[[1, 3]])], shown=[1])):
            with self.subTest(change=change), self.assertRaises(ValueError):
                compare([self.label], [self.old], [dict(self.trial, **change)])
        for choices in ([], [[]], [[["x", 3, 2]]], [[["x", True, 1]]]):
            with self.assertRaises(ValueError):
                compare([dict(self.label, alternatives=choices)], [self.old], [self.trial])

    def test_repetitions_are_counted_once_and_forbidden_in_holdout(self):
        def score(split):
            return compare([dict(self.label, split=split), dict(self.label, id="q2", split=split)],
                           [self.old, dict(self.old, id="q2")], [self.trial, dict(self.trial, id="q2")])
        with self.assertRaises(ValueError):
            score("holdout")
        summary = score("replay")["counts"]["replay"]
        self.assertEqual((summary["cases"], summary["unique_questions"]), (2, 1))

    def test_no_cross_split_projects_or_missing_cases(self):
        alias = dict(project="also-library", id="alias")
        with self.assertRaises(ValueError):
            compare([self.label, dict(self.label, **alias, split="replay")],
                    [self.old, dict(self.old, **alias)], [self.trial, dict(self.trial, **alias)])
        for label in (self.label, dict(self.label, id="q2", split="replay")):
            with self.assertRaises(ValueError):
                compare([self.label, label], [self.old, dict(self.old, id=label["id"])],
                        [self.trial, dict(self.trial, id=label["id"])])
        with self.assertRaises(ValueError):
            compare([self.label], [self.old], [dict(self.trial, id="extra")])


if __name__ == "__main__":
    unittest.main()
