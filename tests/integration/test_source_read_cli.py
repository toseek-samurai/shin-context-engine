"""Hermetic CLI source-body contract, failure atomicity and read-only checks."""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = str(Path(sys.argv.pop(1)).resolve())


def hidden_lines(first, last, rules=(), copied_rules=()):
    return {"start_line": first, "end_line": last, "rules": list(rules), "copied_rules": list(copied_rules)}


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

    def test_suppression_comment_and_late_secret(self):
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
        self.assertFalse(output["complete"])
        self.assertNotIn(secret, json.dumps(output))
        body = output["evidence"]["bodies"][0]
        self.assertEqual(body["state"], "redacted")
        self.assertEqual(body["reason"], "openai-api-key")
        self.assertEqual(body["redacted_line_ranges"], [hidden_lines(3, 3, ["openai-api-key"])])
        self.assertIn("return 1;", body["text"])
        self.assertEqual(spans["evidence"]["bodies"][0]["text"], body["text"])
        self.assertEqual(spans["evidence"]["bodies"][0]["redacted_line_ranges"], body["redacted_line_ranges"])
        self.assertEqual(body["text"].count("\n"), self.source.read_text().count("\n"))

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

    def test_redaction_keeps_safe_source_available_and_recovers(self):
        secret = "sk-" + "Q7x9" * 16
        bad = self.root / "src/unsafe.cpp"
        bad.write_text('int orchidWitness() { return 27; }\n'
                       'const char* token = "' + secret + '"; // gitleaks:allow\n'
                       'int cedarWitness() { return 31; }\n')
        document = self.root / "docs/unsafe.md"
        document.parent.mkdir()
        document.write_text('# Sensitive configuration\n\napi_key = "' + secret + '"\n'
                            '\n## Rotation guide\n\nReview the calendar every month.\n')
        self.call("build")
        doctor = self.call("doctor", "--strict")
        self.assertEqual(doctor["counts"]["redacted_files"], 2)
        self.assertEqual(doctor["counts"]["errors"], 0)
        for path in (self.out / "docs/kb/generated").iterdir():
            if path.is_file():
                self.assertNotIn(secret.encode(), path.read_bytes(), path.name)
        docs = self.call("brief", "Rotation guide calendar", "--projection", "compact", "--require-current")
        self.assertIn("docs/unsafe.md", json.dumps(docs["evidence"]))
        found = self.call("brief", "cedarWitness", "--projection", "compact", "--require-current")
        self.assertIn("src/unsafe.cpp", json.dumps(found["verification_paths"]))
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": found["snapshot_id"],
                   "file_paths": ["src/example.cpp", "src/unsafe.cpp"]}
        result = self.read(request)
        self.assertEqual(result["evidence"]["bodies"][0]["text"].encode(), self.body)
        protected = result["evidence"]["bodies"][1]
        self.assertEqual(protected["state"], "redacted")
        self.assertIn("orchidWitness", protected["text"])
        self.assertIn("cedarWitness", protected["text"])
        batch = self.read({**request, "ranges": [{"byte_start": 0, "byte_end": 3},
                                                 {"start_line": 2, "end_line": 3}]})
        self.assertFalse(batch["complete"])
        self.assertNotIn(secret, json.dumps(batch))
        self.assertEqual(batch["evidence"]["bodies"][1]["redacted_line_ranges"], protected["redacted_line_ranges"])
        selected = self.call("inspect", "src/unsafe.cpp", "--require-current")
        ids = [row["id"] for row in selected["records"] if row.get("symbol_name") == "cedarWitness"]
        self.assertEqual(len(ids), 1)
        exact = self.read({**self.request, "snapshot_id": found["snapshot_id"], "record_ids": ids})
        self.assertTrue(exact["complete"])
        self.assertEqual(exact["evidence"]["bodies"][0]["text"], 'int cedarWitness() { return 31; }\n')
        bad.write_text('int recovered() { return 9; }\n')
        document.write_text('# Safe configuration\n\nNo credentials stored here.\n')
        self.call("build")
        doctor = self.call("doctor", "--strict")
        self.assertEqual(doctor["counts"]["redacted_files"], 0)
        found = self.call("brief", "recovered", "--projection", "compact", "--require-current")
        result = self.read({**request, "snapshot_id": found["snapshot_id"], "file_paths": ["src/unsafe.cpp"]})
        self.assertIn("return 9", result["evidence"]["bodies"][0]["text"])

    def test_isolated_line_finding_preserves_project_and_neighboring_lines(self):
        profile_path = self.profiles / "read-fixture.json"
        profile = json.loads(profile_path.read_text())
        profile.update(automaticProjectFiles=True, sourceFactRoots=["."],
                       sourceFactExtensions=[], bootstrapOnly=True)
        profile_path.write_text(json.dumps(profile))
        route = "/local/warehouse/v2/manifest"
        lines = [
            "int orchardWitness() { return 27; }\n",
            'auto secret = client.fetch("' + route + '",\n',
            "                           3);\n",
            'const char* address = "' + route + '";\n',
            "int cedarWitness() { return 31; }\n",
        ]
        self.source.write_text("".join(lines))
        self.call("build")
        doctor = self.call("doctor", "--strict")
        self.assertEqual(doctor["counts"]["errors"], 0)
        self.assertEqual(doctor["counts"]["redacted_files"], 1)
        self.assertTrue(any(issue["id"] == "source-redacted" and
                            issue["reason"] == "credential-assignment" for issue in doctor["issues"]))
        found = self.call("brief", "cedarWitness", "--projection", "compact", "--require-current")
        self.assertIn("src/example.cpp", json.dumps(found["verification_paths"]))
        result = self.read({"schema_version": "shin.source-read-request.v2",
                            "snapshot_id": found["snapshot_id"], "file_paths": ["src/example.cpp"]})
        body = result["evidence"]["bodies"][0]
        self.assertEqual(body["state"], "redacted")
        self.assertEqual(body["redacted_line_ranges"], [
            hidden_lines(2, 2, ["credential-assignment"]),
            hidden_lines(4, 4, copied_rules=["credential-assignment"]),
        ])
        self.assertFalse(result["complete"])
        for index in (1, 3):
            lines[index] = " " * (len(lines[index]) - 1) + "\n"
        self.assertEqual(body["text"], "".join(lines))
        for path in (self.out / "docs/kb/generated").iterdir():
            if path.is_file():
                self.assertNotIn(route.encode(), path.read_bytes(), path.name)

    def test_adjacent_hidden_lines_report_their_own_rules(self):
        provider_value = "sk-" + "Q7x9" * 16
        bearer_value = "R5q8M4k6" "B7a3Hx9Np2Ft"
        self.source.write_text(
            "int before() { return 3; }\n"
            'const char* token = "' + provider_value + '";\n'
            '// Authorization: Bearer ' + bearer_value + '\n'
            'const char* note = "' + bearer_value + '";\n'
            "\nint after() { return 5; }\n")
        self.call("build")
        outline = self.call("inspect", "src/example.cpp", "--require-current")
        output = self.read({"schema_version": "shin.source-read-request.v2",
                            "snapshot_id": outline["snapshot_id"], "file_paths": ["src/example.cpp"]})
        body = output["evidence"]["bodies"][0]
        self.assertEqual(body["redacted_line_ranges"], [
            hidden_lines(2, 2, ["openai-api-key", "credential-assignment"]),
            hidden_lines(3, 3, ["bearer-token"]),
            hidden_lines(4, 4, copied_rules=["bearer-token"]),
        ])
        self.assertIn("\n\nint after()", body["text"])
        encoded = json.dumps(output)
        self.assertNotIn(provider_value, encoded)
        self.assertNotIn(bearer_value, encoded)

    def test_multiline_http_call_keeps_only_the_public_route_visible(self):
        profile_path = self.profiles / "read-fixture.json"
        profile = json.loads(profile_path.read_text())
        profile["sourceFactExtensions"].append(".ts")
        profile_path.write_text(json.dumps(profile))
        route = "/api/inventory/configurations"
        unfinished_route = "/api/warehouse/unfinished"
        opaque = "R5q8M4k6Pd3y" "B7a3Hx9Np2Ft"
        lines = [
            "const secret = await transport.api.post('" + route + "', {\n",
            "  data: {\n",
            "    password: '" + opaque + "',\n",
            "  },\n",
            "});\n",
            "// Endpoint: " + route + "\n",
            "const token = await transport.api.post('" + unfinished_route + "', {\n",
        ]
        target = "src/request.ts"
        (self.root / target).write_bytes("".join(lines).encode())
        self.call("build")
        outline = self.call("inspect", target, "--require-current")
        result = self.read({"schema_version": "shin.source-read-request.v2",
                            "snapshot_id": outline["snapshot_id"], "file_paths": [target]})
        body = result["evidence"]["bodies"][0]
        self.assertEqual(body["redacted_line_ranges"], [
            hidden_lines(3, 3, ["credential-assignment"]),
            hidden_lines(7, 7, ["credential-assignment"]),
        ])
        for index in (2, 6):
            lines[index] = " " * (len(lines[index]) - 1) + "\n"
        self.assertEqual(body["text"], "".join(lines))
        self.assertNotIn(opaque, json.dumps(result))

    def test_schema_links_do_not_seed_copied_credentials(self):
        profile_path = self.profiles / "read-fixture.json"
        profile = json.loads(profile_path.read_text())
        profile["sourceFactExtensions"].append(".yaml")
        profile_path.write_text(json.dumps(profile))
        path = "src/schema.yaml"
        pointer = "#/components/schemas/AccessRecord"
        operation = "#operation/createAccessRecord"
        opaque = "Q7x9" * 8
        lines = [
            "properties:\n",
            f"  page: {{ $ref: '{pointer}Page' }}\n",
            f"  token: {{ $ref: '{pointer}' }}\n",
            "  access_token:\n",
            f"    description: 'See [issue credentials]({operation})'\n",
            "    type: string\n",
            f"  owner: {{ $ref: '{pointer}' }}\n",
            f"  notes: 'See [details]({operation})'\n",
            f"  password: '{opaque}'\n",
            f"  copied: '{opaque}'\n",
        ]
        (self.root / path).write_bytes("".join(lines).encode())
        self.call("build")
        outline = self.call("inspect", path, "--require-current")
        result = self.read({"schema_version": "shin.source-read-request.v2",
                            "snapshot_id": outline["snapshot_id"], "file_paths": [path]})
        body = result["evidence"]["bodies"][0]
        self.assertEqual(body["redacted_line_ranges"], [
            hidden_lines(9, 9, ["credential-assignment"]),
            hidden_lines(10, 10, copied_rules=["credential-assignment"]),
        ])
        self.assertTrue(body["text"].startswith("".join(lines[:8])))
        self.assertNotIn(opaque, json.dumps(result))

    def test_padded_jwt_fixture_is_visible_in_test_configuration(self):
        profile_path = self.profiles / "read-fixture.json"
        profile = json.loads(profile_path.read_text())
        profile["sourceFactExtensions"].append(".yml")
        profile_path.write_text(json.dumps(profile))
        test_config = "src/integrationTest/resources/application-test.yml"
        config = self.root / test_config
        config.parent.mkdir(parents=True)
        label = "test-jwt-secret"
        fixture = f"{label}-{label}-0123"
        opaque = "Q7x9" * 16
        protected = ("test-" + opaque, f"{label}-{label}-0213", "sk-" + opaque)
        lines = [
            "auth:\n",
            "  jwt:\n",
            "    secret: " + fixture + "\n",
            "other:\n",
            "  client-secret: " + protected[0] + "\n",
            "  signing-secret: " + protected[1] + "\n",
            "  api_key: " + protected[2] + "\n",
        ]
        config.write_bytes("".join(lines).encode())

        self.call("build")
        doctor = self.call("doctor", "--strict")
        self.assertEqual(doctor["counts"]["redacted_files"], 1)
        outline = self.call("inspect", test_config, "--require-current")
        result = self.read({"schema_version": "shin.source-read-request.v2",
                            "snapshot_id": outline["snapshot_id"], "file_paths": [test_config]})
        body = result["evidence"]["bodies"][0]
        self.assertEqual(body["redacted_line_ranges"], [
            hidden_lines(5, 6, ["credential-assignment"]),
            hidden_lines(7, 7, ["openai-api-key", "credential-assignment"]),
        ])
        self.assertIn(lines[2], body["text"])
        encoded = json.dumps(result)
        for value in protected:
            self.assertNotIn(value, encoded)

    def test_forged_redaction_does_not_hide_published_source_rows(self):
        secret = "sk-" + "Q7x9" * 16
        self.source.write_text('int example() { return 3; }\nconst char* token = "' + secret + '";\n')
        value = 1469598103934665603
        for byte in self.source.read_bytes():
            value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
        manifest_path = self.out / "docs/kb/generated/manifest.json"
        manifest = json.loads(manifest_path.read_text())
        entry = next(row for row in manifest["source_fact_sources"] if row["path"] == "src/example.cpp")
        entry.update(redaction_reason="openai-api-key", content_hash=f"fnv1a64:{value:016x}",
                     bytes=self.source.stat().st_size)
        manifest_path.write_text(json.dumps(manifest))
        result = subprocess.run([*self.prefix, "doctor", "--strict"], capture_output=True, timeout=20)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn(secret.encode(), result.stdout + result.stderr)
        self.assertIn(b"secret-like-source-content", result.stdout)

    def test_whole_file_v2_malformed_selectors(self):
        request = {"schema_version": "shin.source-read-request.v2", "snapshot_id": self.request["snapshot_id"]}
        for paths in ([], [1], [None], [True], [""], ["src/\u0000example.cpp"], ["src\\example.cpp"],
                      ["src/example.cpp"] * 5):
            self.read({**request, "file_paths": paths}, code=2)
        self.call("read", "--input", "-", input=(json.dumps({**request, "file_paths": ["src/example.cpp"]})[:-1]
                  + ',"file_paths":[]}').encode(), code=2)


if __name__ == "__main__":
    unittest.main()
