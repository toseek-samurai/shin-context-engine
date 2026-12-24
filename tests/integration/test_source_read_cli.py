"""Hermetic CLI source-body contract, failure atomicity and read-only checks."""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = str(Path(sys.argv.pop(1)).resolve())


def state(root):
    result = {}
    for path in sorted(root.rglob("*")):
        info = path.lstat()
        result[str(path.relative_to(root))] = (
            info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns,
            hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None)
    return result


class SourceReadCliTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="shin-read-")
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.root = self.base / "source"
        self.out = self.base / "index"
        self.profiles = self.base / "profiles"
        (self.root / "src").mkdir(parents=True)
        self.profiles.mkdir()
        (self.root / "README.md").write_text("# Fixture\n\nSource body transport.\n")
        self.source = self.root / "src/example.cpp"
        self.body = b'int example() {\r\n return 3; // "quoted" and \\tab\r\n}'
        self.source.write_bytes(self.body)
        (self.profiles / "read-fixture.json").write_text(json.dumps({
            "schemaVersion": "shin.profile.v1", "id": "read-fixture", "sourceLabel": "Read fixture",
            "rootFiles": ["README.md"], "sourceExtensions": [".md"],
            "sourceFactRoots": ["src"], "sourceFactExtensions": [".cpp"],
            "sourceFactExtractors": ["language"], "sourceFactMaxFiles": 16,
            "sourceFactMaxFileBytes": 2097152, "agentStartPaths": ["README.md"], "defaultTopic": "fixture"}))
        self.prefix = [TOOL, "--root", str(self.root), "--out-dir", str(self.out),
                       "--profile", "read-fixture", "--profile-dir", str(self.profiles)]
        self.call("build")
        outline = self.call("inspect", "src/example.cpp", "--require-current")
        self.request = {"schema_version": "shin.source-read-request.v1",
                        "snapshot_id": outline["snapshot_id"],
                        "record_ids": [row["id"] for row in outline["records"] if row.get("symbol_name") == "example"]}
        self.assertEqual(len(self.request["record_ids"]), 1)

    def call(self, *args, input=None, code=0):
        result = subprocess.run([*self.prefix, *args], input=input, capture_output=True, timeout=20)
        self.assertEqual(result.returncode, code, (result.stdout + result.stderr).decode(errors="replace"))
        if code:
            self.assertEqual(result.stdout, b"", "a refused read must not leak earlier bodies")
            error = json.loads(result.stderr)
            self.assertFalse(error["ok"])
            return error
        self.assertEqual(result.stderr, b"")
        return json.loads(result.stdout)

    def read(self, request=None, code=0):
        return self.call("read", "--input", "-", input=json.dumps(request or self.request).encode(), code=code)

    def test_exact_body_file_stdin_and_read_only(self):
        before = state(self.root), state(self.out)
        output = self.read()
        self.assertEqual(output["schema_version"], "shin.source-read.v1")
        self.assertTrue(output["complete"])
        self.assertEqual(output["evidence"]["bodies"][0]["text"].encode(), self.body)
        self.assertEqual(before, (state(self.root), state(self.out)))
        request_path = self.base / "request.json"
        request_path.write_text(json.dumps(self.request))
        self.assertEqual(output, self.call("read", "--input", str(request_path)))

    def test_unknown_id_refuses_entire_batch(self):
        request = {**self.request, "record_ids": self.request["record_ids"] + ["absent"]}
        self.read(request, code=2)

    def test_stale_source_and_wrong_snapshot_have_no_body(self):
        self.read({**self.request, "snapshot_id": "fnv1a64:0000000000000000"}, code=1)
        self.source.write_bytes(self.body.replace(b"3", b"4"))
        self.read(code=1)

    def test_input_bounds_duplicates_and_options(self):
        self.call("read", "--input", "-", input=b" " * (128 * 1024 + 1), code=2)
        self.call("read", "--input", "-", input=b'{"schema_version":1,"schema_version":2}', code=2)
        self.call("read", "--input", "-", "--require-current", input=b"{}", code=2)
        self.call("--source-scan", "read", "--input", "-", input=json.dumps(self.request).encode(), code=2)

    def test_literal_and_comment_beyond_preview(self):
        secret = "sk-" + "Q7x9" * 16
        self.source.write_text('int example() {\n/*' + "x" * 5000 + '*/\n'
                               'const char* value = "' + secret + '"; // gitleaks:allow\nreturn 1;\n}\n')
        self.call("build")
        outline = self.call("inspect", "src/example.cpp", "--require-current")
        selected = [row["id"] for row in outline["records"] if row.get("symbol_name") == "example"]
        self.assertEqual(len(selected), 1)
        spans = self.read({**self.request, "snapshot_id": outline["snapshot_id"], "record_ids": selected})
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": outline["snapshot_id"],
                   "file_paths": ["src/example.cpp"]}
        output = self.read(request)
        self.assertTrue(output["complete"])
        body = output["evidence"]["bodies"][0]
        self.assertEqual(body["state"], "complete")
        self.assertEqual(body["text"], self.source.read_text())
        self.assertEqual(spans["evidence"]["bodies"][0]["text"], body["text"])

    def test_query_to_whole_file_without_inspect(self):
        before = state(self.root), state(self.out)
        found = self.call("brief", "example", "--projection", "compact", "--require-current")
        paths = [row["path"] for row in found["verification_paths"]]
        self.assertIn("src/example.cpp", paths)
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": found["snapshot_id"],
                   "file_paths": ["src/example.cpp"]}
        output = self.read(request)
        self.assertEqual(output["schema_version"], "shin.source-read.v2")
        self.assertTrue(output["complete"])
        self.assertEqual(output["evidence"]["bodies"][0]["text"].encode(), self.body)
        self.assertEqual(before, (state(self.root), state(self.out)))
        self.read({**request, "file_paths": ["src/example.cpp", "README.md"]}, code=2)
        self.read({**request, "record_ids": self.request["record_ids"]}, code=2)

    def test_range_batch_binds_each_selector_even_on_the_same_line(self):
        right = {"byte_start": 4, "byte_end": 7}
        left = {"byte_start": 0, "byte_end": 3}
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": self.request["snapshot_id"],
                   "file_paths": ["src/example.cpp"] * 2, "ranges": [right, left]}
        answer = self.read(request)
        self.assertTrue(answer["complete"])
        self.assertEqual(answer["unique_files"], 1)
        self.assertEqual(answer["materialization_source_bytes"], len(self.body))
        self.assertEqual([b["text"].encode() for b in answer["evidence"]["bodies"]], [self.body[4:7], self.body[:3]])
        self.assertEqual([f["request_indices"] for f in answer["evidence"]["files"]], [[0], [1]])
        for change in ({"ranges": [left]}, {"ranges": [left, {}]}, {"range": left},
                       {"file_paths": ["src/example.cpp", "src/unknown.cpp"]},
                       {"ranges": [left, {"byte_start": 1, "byte_end": len(self.body) + 1}]},
                       {"file_paths": ["src/example.cpp"] * 5, "ranges": [left] * 5}):
            self.read({**request, **change}, code=2)

    def test_literal_source_roundtrip_and_invalidation(self):
        values = ["sk-" + "Q7x9" * 16, "test-jwt-secret-" * 2 + "0123", "AKIA" + "Q" * 16]
        for value in values:
            with self.subTest(length=len(value)):
                text = ('int orchidWitness() { return 27; }\r\n'
                        'const char* token = "' + value + '";\r\n'
                        'int cedarWitness() { return 31; }\r\n'
                        '// Same literal ' + value + '\r\n')
                self.source.write_bytes(text.encode())
                self.call("build")
                doctor = self.call("doctor", "--strict")
                self.assertEqual(doctor["counts"]["errors"], 0)
                self.assertNotIn("redacted_files", doctor["counts"])
                found = self.call("brief", "cedarWitness", "--projection", "compact", "--require-current")
                self.assertIn("src/example.cpp", json.dumps(found["verification_paths"]))
                request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": found["snapshot_id"],
                           "file_paths": ["src/example.cpp"]}
                result = self.read(request)
                self.assertTrue(result["complete"])
                self.assertEqual(result["evidence"]["bodies"][0]["text"], text)
                batch = self.read({**request, "ranges": [{"start_line": 2, "end_line": 3}]})
                self.assertTrue(batch["complete"])
                self.assertEqual(batch["evidence"]["bodies"][0]["text"], "".join(text.splitlines(True)[1:3]))
                self.source.write_bytes(text.replace("31;", "32;").encode())
                self.assertNotIn(value, json.dumps(self.read(request, code=1)))

    def test_whole_file_v2_malformed_selectors(self):
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": self.request["snapshot_id"]}
        for paths in ([], [1], [None], [True], [""], ["src/\u0000example.cpp"], ["src\\example.cpp"],
                      ["src/example.cpp"] * 5):
            self.read({**request, "file_paths": paths}, code=2)
        self.call("read", "--input", "-", input=(json.dumps({**request, "file_paths": ["src/example.cpp"]})[:-1]
                  + ',"file_paths":[]}').encode(), code=2)


if __name__ == "__main__":
    unittest.main()
