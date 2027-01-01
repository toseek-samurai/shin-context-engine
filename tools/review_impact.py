#!/usr/bin/env python3
"""Summarize explicitly supplied Core impact packs. No repository or service access."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import sys


def require(condition):
    if not condition:
        raise ValueError("invalid, oversized or mismatched review input")


def unique_keys(items):
    result = dict(items)
    require(len(result) == len(items))
    return result


def load(path):
    with path.open("rb") as stream:
        data = stream.read(512 * 1024 + 1)
    require(len(data) <= 512 * 1024)
    doc = json.loads(data, object_pairs_hook=unique_keys)
    require(isinstance(doc, dict))
    return doc


def text(value):
    require(isinstance(value, str) and 0 < len(value) <= 4096)
    return value


def line(number):
    require(type(number) is int and 0 < number <= 2**31 - 1)
    return number


def site(edge):
    return (text(edge["from"]), text(edge["source_symbol"]), line(edge["source_start_line"]),
            line(edge["line"]), text(edge["to"]), text(edge["target_symbol"]), line(edge["target_start_line"]))


def group_map(calls):
    """Distinct file neighbors for named calls in this bounded capture."""
    incoming, outgoing = defaultdict(set), defaultdict(set)
    for source, _, _, _, target, _, _ in calls:
        if source != target:
            incoming[target].add(source)
            outgoing[source].add(target)
    files = incoming.keys() | outgoing.keys()
    ranked = sorted(files, key=lambda path: (-len(incoming.get(path, ())), -len(outgoing.get(path, ())), path))
    return {"basis": "captured-named-calls-only", "omitted_files": max(0, len(ranked) - 12),
            "files": [{"path": p, "incoming_files": len(incoming[p]), "outgoing_files": len(outgoing[p])}
                      for p in ranked[:12]]}


def focus_map(calls, path):
    """One static witness per direct neighbor and direction in this capture."""
    require("\\" not in text(path) and "\0" not in path and ":" not in path.split("/")[0]
            and all(part not in ("", ".", "..") for part in path.split("/")))
    incoming, outgoing = defaultdict(list), defaultdict(list)
    internal = 0
    for key in calls:
        source, target = key[0], key[4]
        if source == target == path:
            internal += 1
        elif target == path:
            incoming[source].append(key)
        elif source == path:
            outgoing[target].append(key)

    def neighbors(groups):
        ranked = sorted(groups, key=lambda name: (-len(groups[name]), name))
        files = []
        for name in ranked[:6]:
            first = min(groups[name], key=lambda key: (key[3], key))
            files.append({"path": name, "sites": len(groups[name]),
                          "example": {"caller": first[1], "caller_start_line": first[2],
                                      "call_line": first[3], "target": first[5],
                                      "target_start_line": first[6], "source_state": calls[first]["source_state"]}})
        return {"files": files, "total_files": len(ranked), "omitted_files": len(ranked) - len(files)}

    return {"path": path, "basis": "captured-named-calls-only",
            "status": "captured-static-sites" if incoming or outgoing or internal else "no-captured-named-call",
            "internal_sites": internal, "callers": neighbors(incoming), "callees": neighbors(outgoing)}


def static_calls(pack):
    result = {}
    for row in pack["reread"]:
        require(isinstance(row["relations"], list) and len(row["relations"]) <= 8)
        for edge in row["relations"]:
            if (edge["kind"] != "source-call" or edge["basis"] != "published-snapshot" or
                    not edge.get("source_symbol") or not edge.get("target_symbol") or
                    not edge.get("source_start_line") or not edge.get("target_start_line")):
                continue
            key = site(edge)
            require(key not in result or result[key]["source_state"] == edge["source_state"])
            result[key] = edge
    return result


def compare_run(pack, calls, trace):
    # The trace describes the *published* graph. A call observed at a site
    # can disagree with a static edge for legitimate dispatch reasons.
    require(trace["schema_version"] == "shin.review-observations.v1")
    require(all(trace[k] == pack[k] for k in ("root", "profile", "snapshot_id")))
    require(isinstance(trace["calls"], list) and len(trace["calls"]) <= 512)
    known = {key[:4] for key in calls}
    rows = []
    seen = set()
    for edge in trace["calls"]:
        require(edge.get("kind", "source-call") == "source-call")
        key = site(edge)
        require(key not in seen)
        seen.add(key)
        match = ("same-static-site" if key in calls else
                 "different-target-at-site" if key[:4] in known else "not-in-captured-sites")
        rows.append({"from": key[0], "source_symbol": key[1], "source_start_line": key[2], "line": key[3],
                     "to": key[4], "target_symbol": key[5], "target_start_line": key[6], "comparison": match})
    return {"run": text(trace["run"]), "authority": "caller-reported", "observations": rows}


def check_boundaries(calls, rules):
    """Only explicit directory boundaries, never executable patterns."""
    require(0 < len(rules) <= 32)
    boundaries = set()
    for rule in rules:
        parts = rule.split("=")
        require(len(parts) == 2)
        for folder in parts:
            require(folder.endswith("/") and len(folder) <= 1024 and "\\" not in folder and
                    all(p not in ("", ".", "..") for p in folder[:-1].split("/")))
        boundaries.add(tuple(parts))
    return [{"from": src, "line": use, "to": dst, "target_start_line": start}
            for src, _, _, use, dst, _, start in sorted(calls)
            if any(src.startswith(left) and dst.startswith(right) for left, right in boundaries)]


def summarize(pack):
    calls = static_calls(pack)
    unchanged = defaultdict(list)
    for key, edge in calls.items():
        if edge["source_state"] == "unchanged":
            unchanged[key[4:]].append({"path": key[0], "caller": key[1], "line": key[3]})
    changes, tests = [], []
    for row in pack["reread"]:
        path = text(row["path"])
        require(len(row.get("declaration_changes", [])) <= 4)
        for item in row.get("declaration_changes", []):
            change = {"path": path, "symbol": text(item["symbol"]), "kind": text(item["record_type"]),
                      "change": item["change"], "before": item["before"], "after": item["after"]}
            if item.get("symbol_truncated"):
                change["symbol_truncated"] = True
            if item.get("observed_header_changed"):
                change["observed_header_changed"] = True
            before = item["before"]
            if before and before.get("source_symbol"):
                target = (path, text(before["source_symbol"]), line(before["start_line"]))
                if target in unchanged:
                    change["unchanged_callers_in_snapshot"] = unchanged[target]
            changes.append(change)
        for chain in row.get("symbol_chains", []):
            for steps in chain.get("test_or_example_witnesses", {}).get("examples", []):
                require(1 <= len(steps) <= 3 and all(step["kind"] == "source-call" for step in steps))
                tests.append({"path": path, "symbol": chain["symbol"], "line": chain["declaration_line"],
                              "basis": "historical-snapshot", "outward_steps": steps})
    return {"snapshot_id": pack["snapshot_id"], "worktree_id": pack["worktree"]["worktree_id"],
            "coverage": pack["coverage"], "changes": changes, "static_test_or_example_paths": tests,
            "test_files": [item["path"] for item in pack["tests_to_review"]],
            "file_map": group_map(calls), "captured_named_call_sites": len(calls)}, calls


def review(packs, trace=None, rules=(), focus=None):
    require(1 <= len(packs) <= 8)
    captures, history = [], defaultdict(list)
    for i, pack in enumerate(packs):
        require(pack["schema_version"] == "shin.impact-pack.v1" and pack["command"] == "impact" and
                pack["ok"] is True and pack["policy"]["graph_basis"] == "published-snapshot")
        require(all(text(pack[k]) == packs[0][k] for k in ("root", "profile")))
        text(pack["snapshot_id"])
        text(pack["worktree"]["worktree_id"])
        require(len(pack["reread"]) == pack["coverage"]["returned_paths"] <= 128)
        capture, calls = summarize(pack)
        if focus is not None:
            capture["focus_map"] = focus_map(calls, focus)
        if rules:
            capture["snapshot_boundary_matches"] = check_boundaries(calls, rules)
        captures.append(capture)
        for change in capture["changes"]:
            if change.get("symbol_truncated"):
                continue
            key = (change["path"], change["kind"], change["symbol"])
            entries = history[key]
            old, new = change["before"], change["after"]
            previous = entries[-1] if entries else None
            # Equal names alone establish neither continuity nor a rename.
            same_span = bool(previous and previous["capture"] == i - 1 and old and
                             previous["after_hash"] == text(old["span_hash"]))
            entries.append({"capture": i, "same_span_as_previous_after": same_span,
                            "after_hash": text(new["span_hash"]) if new else None})
    if trace is not None:
        captures[-1]["reported_run"] = compare_run(packs[-1], calls, trace)
    output = {"schema_version": "shin.review-summary.v1", "profile": packs[0]["profile"],
              "basis": "supplied-captures-in-input-order", "complete_semantic_impact": False,
              "test_policy": "review-hints-only-run-full-suite", "captures": captures,
              "repeated_declarations": [
                  {"path": path, "kind": kind, "symbol": name, "observations": rows}
                  for (path, kind, name), rows in sorted(history.items()) if len(rows) > 1]}
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("packs", nargs="+", type=Path, help="one to eight compact Core impact JSON captures")
    parser.add_argument("--observations", type=Path, help="caller-reported sites for the last baseline only")
    parser.add_argument("--focus", metavar="FILE", help="show direct callers and callees of one project-relative file")
    parser.add_argument("--forbid", action="append", default=[], metavar="FROM/=TO/",
                        help="report named baseline calls between two relative directories")
    args = parser.parse_args()
    try:
        require(len(args.packs) <= 8)
        data = review([load(path) for path in args.packs], load(args.observations) if args.observations else None,
                      args.forbid, args.focus)
        print(json.dumps(data, allow_nan=False))
    except (OSError, KeyError, TypeError, AttributeError, ValueError, RecursionError):
        parser.error("Check bounded impact packs, observation scope, relative focus file and FROM/=TO/ rules.")


if __name__ == "__main__":
    main()
