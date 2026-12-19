#!/usr/bin/env python3
"""Compare frozen source queries using locators and decoded delivery receipts only."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re

from source_ranges import covered


def require(test, message):
    if not test:
        raise ValueError(message)


def spans(items):
    require(isinstance(items, list), "Expected a list of source ranges")
    for item in items:
        require(isinstance(item, list) and len(item) == 3, "Invalid source range")
        path, start, end = item
        require(isinstance(path, str) and path and type(start) is int and type(end) is int
                and 1 <= start <= end, "Invalid source coordinates")
    return items


def contains(ranges, need):
    path, first, last = need
    return covered([(a, b) for p, a, b in ranges if p == path], first, last)


def coverage(alternatives, ranges, partial=()):
    # Each alternative is sufficient by itself. Never assemble an answer
    # from incomplete portions of mutually exclusive alternatives.
    if any(all(contains(ranges, need) for need in option) for option in alternatives):
        return "complete"
    if any(p == path and a <= last and b >= first for p, a, b in (*ranges, *partial)
           for option in alternatives for path, first, last in option):
        return "partial"
    return "missing"


def readable(body):
    path, start, end = spans([body["range"]])[0]
    hidden = body["hidden"]
    require(isinstance(hidden, list), "Missing redaction inventory")
    for pair in hidden:
        require(isinstance(pair, list) and len(pair) == 2 and all(type(x) is int for x in pair)
                and start <= pair[0] <= pair[1] <= end, "Invalid hidden interval")
        if pair[0] > start:
            yield [path, start, pair[0] - 1]
        start = pair[1] + 1
    if start <= end:
        yield [path, start, end]


def delivered(items, cuts, indices):
    """Union nonblank bytes on cut lines only among the delivered, readable parts."""
    require(isinstance(cuts, list) and len(cuts) == len(items), "Missing line edges")
    complete, by_line = [], {}
    for i in indices:
        item = items[i]
        path, first, last = item["range"]
        edges = cuts[i]
        require(isinstance(edges, list) and len(edges) <= 2, "Invalid edge inventory")
        limits = {}
        for edge in edges:
            require(isinstance(edge, list) and len(edge) == 4 and all(type(n) is int for n in edge),
                    "Invalid line edge")
            line, left, right, total = edge
            require(line in (first, last) and line not in limits and 0 <= left <= right <= total
                    and (left or right < total), "Invalid clipped line")
            limits[line] = left, right, total
        for _, start, end in readable(item):
            for line in sorted(limits):
                if not start <= line <= end:
                    continue
                if start < line:
                    complete.append([path, start, line - 1])
                start = line + 1
                left, right, total = limits[line]
                size, pieces = by_line.setdefault((path, line), (total, []))
                require(size == total, "Inconsistent line sizes")
                if left < right:
                    pieces.append((left, right - 1))
            if start <= end:
                complete.append([path, start, end])
    partial = []
    for (path, line), (size, pieces) in by_line.items():
        if pieces:
            target = complete if covered(pieces, 0, size - 1) else partial
            target.append([path, line, line])
    return complete, partial


def assess_with_visible_lines(case, run):
    for key in ("project", "snapshot", "question_sha256"):
        require(case[key] == run[key], "Different project, snapshot or question")
    candidates, bodies = spans(run["candidates"]), run["bodies"]
    require(isinstance(bodies, list) and len(bodies) <= 12, "Invalid native body inventory")
    require(len(candidates) <= 8 and all(n <= 2 for n in Counter(r[0] for r in candidates).values()),
            "Candidate budget exceeded")
    shown = run["shown"]
    require(isinstance(shown, list) and all(type(i) is int and 1 <= i <= len(bodies) for i in shown)
            and len(set(shown)) == len(shown), "Invalid delivery inventory")
    require(type(run["response_bytes"]) is int and 0 < run["response_bytes"] <= 8192, "Invalid response size")
    edges = run.get("line_edges", {"candidates": [[] for _ in candidates], "bodies": [[] for _ in bodies]})
    require(isinstance(edges, dict) and set(edges) - {"candidate_hidden"} == {"candidates", "bodies"},
            "Invalid line edges")
    hidden = edges.get("candidate_hidden", {})
    require(isinstance(hidden, dict) and set(hidden) <= {str(i + 1) for i in range(len(candidates))},
            "Invalid candidate redaction inventory")
    selected = [dict(range=span, hidden=hidden.get(str(i), [])) for i, span in enumerate(candidates, 1)]
    initial = delivered(selected, edges["candidates"], range(len(candidates)))
    native = delivered(bodies, edges["bodies"], range(len(bodies)))
    visible = delivered(bodies, edges["bodies"], (i - 1 for i in shown))
    original = case["alternatives"][0][0]
    result = {"original_overlap": coverage([[original]], *visible) != "missing"}
    for stage, ranges in (("candidates", initial), ("native", native), ("visible", visible)):
        result[stage] = coverage(case["alternatives"], *ranges)
    return result, visible[0]


def assess(case, run):
    return assess_with_visible_lines(case, run)[0]


def indexed(records):
    require(isinstance(records, list) and records, "Empty replay")
    result = {}
    for row in records:
        key = row["id"]
        require(isinstance(key, str) and key and key not in result, "Missing or duplicate case ID")
        result[key] = row
    return result


def compare(cases, baseline, trial):
    labels, left, right = map(indexed, (cases, baseline, trial))
    require(labels.keys() == left.keys() == right.keys(), "Incomplete paired replay")
    measured = "line_edges" in baseline[0]
    require(all(("line_edges" in row) == measured for side in (baseline, trial) for row in side),
            "Mixed line coverage methods. Record both builds with the same replay tool")
    projects, snapshots, questions = {}, {}, set()
    counts = {split: Counter() for split in ("replay", "holdout")}
    transitions, by_project, displaced = {}, {}, []
    for key, case in labels.items():
        split, project = case["split"], case["project"]
        require(split in counts and isinstance(project, str) and project and
                isinstance(case["snapshot"], str) and case["snapshot"] and
                isinstance(case["question_sha256"], str) and re.fullmatch(r"[0-9a-f]{64}", case["question_sha256"]),
                "Invalid case binding")
        binding = split, case["snapshot"]
        require(projects.setdefault(project, binding) == binding, "Project crossed splits or snapshots")
        require(snapshots.setdefault(case["snapshot"], split) == split, "Snapshot crossed splits under an alias")
        options = case["alternatives"]
        require(isinstance(options, list) and options and all(spans(choice) for choice in options),
                "Missing answer ranges")
        old, previous_lines = assess_with_visible_lines(case, left[key])
        new, current_lines = assess_with_visible_lines(case, right[key])
        totals = counts[split]
        local = by_project.setdefault(project, Counter())
        local["cases"] += 1
        totals["cases"] += 1
        # The labelled answer can improve while a caller or another useful
        # excerpt disappears. Audit the union of complete visible lines,
        # irrespective of how the renderer split or reordered the bodies.
        if any(not contains(current_lines, span) for span in previous_lines):
            displaced.append(key)
            totals["context_displaced"] += 1
            local["context_displaced"] += 1
        question = project, case["question_sha256"]
        if question not in questions:
            totals["unique_questions"] += 1
            questions.add(question)
        else:
            require(split != "holdout", "Repeated holdout question. Use one case with multiple ranges")
        for name, outcome in (("before", old), ("after", new)):
            if outcome["visible"] != "complete":
                reason = "projection" if outcome["native"] == "complete" else "before_projection"
                totals[f"{name}_incomplete_{reason}"] += 1
            elif outcome["candidates"] != "complete":
                totals[f"{name}_completed_by_context"] += 1
            for stage, value in outcome.items():
                totals[f"{name}_{stage}_{value}"] += 1
                if value == "complete":
                    local[f"{name}_{stage}_complete"] += 1
        for stage in ("original_overlap", "candidates", "native", "visible"):
            values = (False, True) if stage == "original_overlap" else ("missing", "partial", "complete")
            delta = values.index(new[stage]) - values.index(old[stage])
            if delta:
                change = stage + ("_gained" if delta > 0 else "_lost")
                totals[change] += 1
                local[change] += 1
                transitions.setdefault(key, {})[stage] = [old[stage], new[stage]]
        if old["visible"] != "complete" and new["visible"] == "complete":
            totals["new_complete"] += 1
    # A range match does not prove that a model gave the correct answer.
    preserved = all(not group["visible_lost"] and not group["original_overlap_lost"] for group in counts.values())
    stable = preserved and all(not group["candidates_lost"] and not group["native_lost"] for group in counts.values())
    return {"counts": counts, "by_project": by_project, "changes": transitions,
            "displaced_context_cases": displaced, "answer_correctness": "unassessed",
            "no_stage_regressions": stable,
            "coverage_basis": "nonblank-bytes" if measured else "line-intersection",
            "holdout_gain_without_visible_losses": preserved and bool(counts["holdout"]["new_complete"])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("labels", type=Path)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("trial", type=Path)
    parser.add_argument("--labels-sha256", required=True)
    parser.add_argument("--require-line-edges", action="store_true",
                        help="Require nonblank byte coverage of cut lines in both recordings")
    parser.add_argument("--require-holdout-gain", action="store_true",
                        help="Exit with status 1 without a new full holdout range or on visible regression")
    parser.add_argument("--require-no-regressions", action="store_true",
                        help="Reject any decline in candidates, native context, visible evidence or original overlap")
    args = parser.parse_args()
    raw = args.labels.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == args.labels_sha256, "Changed answer labels")
    report = compare(json.loads(raw), json.loads(args.baseline.read_bytes()), json.loads(args.trial.read_bytes()))
    require(not args.require_line_edges or report["coverage_basis"] == "nonblank-bytes", "Missing line edges")
    report["labels_sha256"] = args.labels_sha256
    print(json.dumps(report, sort_keys=True, indent=2))
    if args.require_holdout_gain and not report["holdout_gain_without_visible_losses"]:
        raise SystemExit(1)
    if args.require_no_regressions and not report["no_stage_regressions"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
