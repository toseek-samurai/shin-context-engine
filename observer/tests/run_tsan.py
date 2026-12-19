"""Check service concurrency and surface reports from otherwise silent workers."""
import os
from pathlib import Path
import subprocess
import sys


CASES = (
    'test_unchanged_policy_event_retains_one_query_and_snapshot',
    'test_unchanged_sources_during_automatic_refresh',
    'test_queued_read_never_bypasses_snapshot_freshness',
    'test_superseded_refresh_parks_reader_until_a_new_stale_observation',
    'test_startup_reader_can_qualify_while_another_publication_is_locked',
    'test_reset_clients_cannot_stop_shared_service',
)


def reports(build):
    return {p: p.stat().st_mtime_ns for p in build.glob('tsan-report.*')}


def check(build, tool, *native_tests):
    # Never inherit developer suppressions or a custom exit status. The service
    # executable must have its own working defaults even without TSAN_OPTIONS.
    env = dict(os.environ, TSAN_OPTIONS='halt_on_error=1')
    before = reports(build)
    probe = subprocess.run([tool, '--version'], text=True, capture_output=True,
                           env=dict(env, TSAN_OPTIONS='help=1'), timeout=30)
    if probe.returncode or str(build / 'tsan-report') not in probe.stderr + probe.stdout:
        print(probe.stderr[-1500:], file=sys.stderr)
        raise SystemExit('Expected an instrumented shin-ce with worker reporting enabled')

    tests = Path(__file__).resolve().parent
    service = [sys.executable, '-B', tests / 'local_service_test.py', tool,
               tests.parents[1] / 'profiles', *('LocalServiceTests.' + name for name in CASES)]
    for command in [[exe] for exe in native_tests] + [service]:
        print('ThreadSanitizer checking', 'service' if command is service else Path(command[0]).name, flush=True)
        result = subprocess.run(command, env=env)
        new = [path for path, stamp in reports(build).items() if before.get(path) != stamp]
        for path in new:
            print(path, file=sys.stderr)
            with path.open(errors='replace') as report:
                print(report.read(32768), file=sys.stderr)
        if new:
            raise SystemExit('ThreadSanitizer produced a report')
        if result.returncode:
            raise SystemExit(f'ThreadSanitizer test exited with status {result.returncode}')


if __name__ == '__main__':
    check(Path(sys.argv[1]), *sys.argv[2:])
