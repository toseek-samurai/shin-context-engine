"""A long unrelated filename must never disable wide document queries."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CORE = sys.argv.pop(1)
PROFILES = Path(__file__).resolve().parents[2] / "profiles"


class ProjectPathLimit(unittest.TestCase):
    def test_automatic_discovery_and_brief(self):
        with tempfile.TemporaryDirectory(prefix="shin-paths-") as temp:
            root, output = Path(temp) / "root", Path(temp) / "index"
            (root / "docs").mkdir(parents=True)
            (root / "README.md").write_text("# Entry\nEpsilon zeta eta theta.\n", encoding="utf-8")
            (root / "docs/first.md").write_text("# Reference\nAlpha beta gamma delta.\n", encoding="utf-8")
            # NTFS accepts both paths. Every component is below its per-name limit.
            prefix = ("z" * 199 + "/") * 20
            accepted = prefix + "m" * 93 + ".md"
            omitted = prefix + "m" * 94 + ".md"
            self.assertEqual(len(accepted.encode()), 4096)
            self.assertEqual(len(omitted.encode()), 4097)
            (root / prefix).mkdir(parents=True)
            (root / accepted).write_text("# Boundary\nAllowed contents.\n", encoding="utf-8")
            (root / omitted).write_text("# Beyond\nSkipped contents.\n", encoding="utf-8")
            subtree = root / prefix / ("d" * 97)
            subtree.mkdir()
            for name in ("one.md", "two.md"):
                (subtree / name).write_text("# Pruned\n", encoding="utf-8")

            def run(*args):
                return json.loads(subprocess.check_output(
                    [CORE, "--profile-dir", PROFILES, "--profile", "generic-source",
                     "--root", root, "--out-dir", output, *args]))

            self.assertTrue(run("build")["published"])
            manifest = json.loads((output / "docs/kb/generated/manifest.json").read_bytes())
            self.assertEqual(manifest["project_files"]["max_path_bytes"], 4096)
            self.assertEqual(manifest["project_files"]["overlong_paths"], 2)
            self.assertEqual({row["path"] for row in manifest["sources"]}, {"README.md", "docs/first.md", accepted})
            for query, expected in (("alpha beta gamma delta epsilon zeta eta theta", {"README.md", "docs/first.md"}),
                                    ("alpha beta", {"docs/first.md"})):
                result = run("brief", query, "--projection", "compact", "--limit", "4", "--per-doc", "2",
                             "--require-current")
                self.assertEqual({row["path"] for row in result["evidence"]}, expected)

            # An ignore rule takes precedence, even for an overlong file.
            (root / prefix / ".gitignore").write_text("m" * 94 + ".md\n", encoding="utf-8")
            self.assertTrue(run("build")["published"])
            refreshed = json.loads((output / "docs/kb/generated/manifest.json").read_bytes())
            self.assertEqual(refreshed["project_files"]["overlong_paths"], 1)
            self.assertIn(accepted, {row["path"] for row in refreshed["sources"]})


if __name__ == "__main__":
    unittest.main()
