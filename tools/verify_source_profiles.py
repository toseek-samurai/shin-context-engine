#!/usr/bin/env python3
"""Qualify self profiles in a new external directory, without enrolling projects."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def check_inventory(core, root, output, component, policy):
    """Compare the declared scope with disk, including the tail past a file cap."""
    profile = Path(policy["profile"]).stem
    config = json.loads((root / policy["profile"]).read_text(encoding="utf-8"))
    manifest = output / profile / "docs/kb/generated/manifest.json"
    inventory = json.loads(manifest.read_text(encoding="utf-8"))
    expected = {path.relative_to(root).as_posix(): directory
                for directory in policy["sourceRoots"] for path in (root / directory).rglob("*")
                if path.is_file() and not path.is_symlink() and path.suffix in policy["sourceExtensions"]}
    observed = {row["path"]: row["status"] for row in inventory["source_fact_sources"]}
    missing = sorted(expected.keys() - observed.keys())
    not_scanned = sorted(path for path in expected if observed.get(path) != "scanned")
    matching_scope = (config["sourceFactRoots"] == policy["sourceRoots"] and
                      config["sourceFactExtensions"] == policy["sourceExtensions"])
    # Runtime and test profiles intentionally bound individual source files.
    # Keep that boundary visible. Independently verify any oversized input
    # with the actual automatic reader policy in its own disposable index.
    automatic = []
    if component in ("observer", "observerTests"):
        large = [path for path in not_scanned if observed.get(path) == "skipped-large" and
                 (root / path).stat().st_size > config["sourceFactMaxFileBytes"]]
        for index, directory in enumerate(sorted({expected[path] for path in large})):
            separate = output / f"{component}-automatic-{index}"
            result = subprocess.run([str(core), "--root", str(root / directory),
                                     "--profile-dir", str(root / "profiles"), "--profile", "generic-source",
                                     "--out-dir", str(separate), "build"], capture_output=True, text=True,
                                    encoding="utf-8", timeout=180)
            if result.returncode or not json.loads(result.stdout).get("ok"):
                continue
            extra = json.loads((separate / "docs/kb/generated/manifest.json").read_text(encoding="utf-8"))
            for row in extra["source_fact_sources"]:
                name = directory + "/" + row["path"]
                if (name in large and row["status"] == "scanned" and row["content_hash"]
                        and row["bytes"] == (root / name).stat().st_size):
                    automatic.append(name)
    gaps = sorted(set(not_scanned) - set(automatic))
    coverage = {"expected_files": len(expected), "observed_files": len(observed),
                "missing_paths": missing, "not_scanned_paths": not_scanned,
                "scanned_automatically": sorted(automatic), "uncovered_paths": gaps,
                "matching_declared_scope": matching_scope, "counts": inventory["source_fact_counts"]}
    (output / f"{component}-source-coverage.json").write_text(json.dumps(coverage, indent=2) + "\n", encoding="utf-8")
    return (bool(expected) and matching_scope and expected.keys() == observed.keys()
            and not gaps and not inventory["source_fact_counts"]["capped_files"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("core", type=Path)
    parser.add_argument("output", type=Path, nargs="?",
                        help="New external proof directory; omitted uses disposable temporary storage")
    args = parser.parse_args()
    if args.output is None:
        with tempfile.TemporaryDirectory(prefix="shin-source-profiles-") as temporary:
            return subprocess.call([sys.executable, str(Path(__file__).resolve()), str(args.core),
                                    str(Path(temporary) / "proof")])
    root = Path(__file__).resolve().parents[1]
    output = args.output.resolve()
    if output == root or root in output.parents or output in root.parents:
        parser.error("output must be disjoint from source")
    if args.output.is_symlink() or output.exists():
        parser.error("choose a new output directory; existing indexes are not replaced")
    core = args.core.resolve(strict=True)
    output.mkdir(parents=True, mode=0o700)
    failed = []
    policies = json.loads((root / "docs/machine/shin-component-profiles-v1.json").read_text(encoding="utf-8"))
    scopes = {"shin-observer": "observer", "shin-observer-api": "observerApi",
              "shin-observer-tests": "observerTests", "shin-ui": "ui"}
    for profile in ("shin", *scopes):
        common = [str(core), "--root", str(root), "--profile-dir", str(root / "profiles"),
                  "--profile", profile, "--out-dir", str(output / profile)]
        for command in (["build"], ["validate", "--strict"],
                        ["brief", "source facts", "--require-current"]):
            result = subprocess.run(common + command, capture_output=True, text=True,
                                    encoding="utf-8", timeout=180)
            (output / f"{profile}-{command[0]}.json").write_text(result.stdout, encoding="utf-8")
            (output / f"{profile}-{command[0]}.stderr").write_text(result.stderr, encoding="utf-8")
            value = json.loads(result.stdout)
            if result.returncode or value.get("ok") is not True:
                failure = {"profile": profile, "command": command[0], "exit": result.returncode}
                gates = [gate for gate in value.get("gates", []) if gate.get("status") == "failed"]
                if gates:
                    failure["failed_gates"] = [gate["id"] for gate in gates][:16]
                    failure["failed_cases"] = [
                        {"gate": gate["id"], "id": case["id"]}
                        for gate in gates for case in (gate.get("result") or {}).get("cases", [])
                        if case.get("passed") is False][:16]
                failed.append(failure)
                break
        else:
            if profile in scopes:
                component = scopes[profile]
                policy = policies[component]
                if (policy["profile"] != f"profiles/{profile}.json" or
                        not check_inventory(core, root, output, component, policy)):
                    failed.append({"profile": profile, "command": "source-coverage", "exit": 1})
    print(json.dumps({"ok": not failed, "failed": failed}))
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
