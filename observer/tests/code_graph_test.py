"""Exercise the same graph channel as Monitor against a disposable service."""
import subprocess
import sys
from pathlib import Path

probe = Path(sys.argv.pop(1)).resolve()
from local_service_test import LocalServiceTests

service = LocalServiceTests()
try:
    service.setUp()
    (service.root / "folder").mkdir()
    for name in ("one", "two"):
        (service.root / "folder" / f"{name}.ts").write_text("export const value = 1;\n", encoding="utf-8")
    for i in range(30):
        (service.root / f"z{i}.ts").write_text("export const id = 1;\n", encoding="utf-8")
    (service.root / "zLast.ts").write_text("export function total() { return 42; }\n", encoding="utf-8")
    (service.root / "aFirst.ts").write_text(
        "import { total } from './zLast';\nexport function cart() { return total(); }\n", encoding="utf-8")
    for name in ("basket", "checkout", "shipping"):
        (service.root / f"{name}.ts").write_text(
            "import { readLimit } from './limits.js';\n"
            f"export function {name}() {{ return readLimit() + 1; }}\n", encoding="utf-8")
    deep = service.root / "nested" / "engine" / "core"
    deep.mkdir(parents=True)
    for i in range(24):
        (deep / f"alone{i}.ts").write_text("export const value = 1;\n", encoding="utf-8")
    (deep / "left.ts").write_text(
        "import { run } from './right';\nexport function load(){return run()}\n", encoding="utf-8")
    (deep / "right.ts").write_text("export function run(){return 1}\n", encoding="utf-8")
    service.init()
    service.start()
    snapshot = service.raw("status")["result"]["snapshot_id"]
    for fields in ({"folder": "../outside"}, {"offset": -1}, {"offset": "0"}, {"query": "unused"}):
        map_view = {"view": "project-map", "folder": "", "offset": 0, **fields}
        denied = service.raw("inspect", snapshot=snapshot, diagnostic=True, analysis=map_view)
        assert not denied["ok"] and "result" not in denied
    overview = {"view": "project-map", "folder": "", "offset": 0}
    for kwargs in ({}, {"diagnostic": True, "symbol": "readLimit"}, {"diagnostic": True, "path": "limits.js"}):
        denied = service.raw("inspect", snapshot=snapshot, analysis=overview, **kwargs)
        assert not denied["ok"] and "result" not in denied
    subprocess.run([probe, service.home, service.root], check=True, timeout=45)
finally:
    service.doCleanups()
