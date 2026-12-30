"""Check service concurrency and surface reports from otherwise silent workers."""
import os
from pathlib import Path
import re
import subprocess
import sys


CASES = (
    'test_search_admitted_while_same_project_session_is_running',
    'test_shared_generation_preserves_requests_and_releases_both_slots',
    'test_shared_generation_has_independent_query_cursors',
    'test_shared_generation_does_not_rebind_a_retired_snapshot',
    'test_session_refresh_preserves_active_search',
    'test_queued_selection_keeps_original_preparation_wait',
    'test_publication_wait_is_not_execution_contention',
    'test_unchanged_policy_event_retains_one_query_and_snapshot',
    'test_unchanged_sources_during_automatic_refresh',
    'test_edited_definition_is_partial_and_cannot_survive_a_policy_change',
    'test_scoped_definition_does_not_spend_its_budget_on_a_sibling',
    'test_scoped_definition_survives_large_edits_and_membership_changes',
    'test_refresh_batch_checks_existing_sources_before_edited_files',
    'test_verified_reads_progress_while_earlier_requests_need_the_new_generation',
    'test_inflight_query_retains_deadline_when_publication_retires_its_reader',
    'test_queued_read_never_bypasses_snapshot_freshness',
    'test_superseded_refresh_parks_reader_until_a_new_stale_observation',
    'test_superseded_refresh_drains_a_dispatched_query_before_reselecting',
    'test_startup_reader_can_qualify_while_another_publication_is_locked',
    'test_reset_clients_cannot_stop_shared_service',
)


def reports(build):
    return {p: p.stat().st_mtime_ns for p in build.glob('tsan-report.*')}


def check_report_writer(build, tool):
    # Match the worker environment. A help listing does not establish that
    # the runtime can actually write to the directory we monitor.
    before = reports(build)
    probe = subprocess.run([tool, '--version'], text=True, capture_output=True,
                           env={'LC_ALL': 'C', 'SHIN_TSAN_PROBE': '1'}, timeout=30)
    created = [path for path, stamp in reports(build).items() if before.get(path) != stamp]
    if probe.returncode or len(created) != 1:
        print(probe.stderr[-2000:], file=sys.stderr)
        raise SystemExit(f'Expected an instrumented shin-ce to write one probe report in {build} '
                         f'(exit {probe.returncode}, reports {len(created)})')
    path = created[0]
    stack = path.read_text(errors='replace')
    if not re.search(r'^\s*#0\s', stack, re.M) or 'ThreadSanitizer:' in stack:
        print(stack[:2000], file=sys.stderr)
        raise SystemExit(f'Unexpected sanitizer output during the probe: {path}')
    if path not in before:
        path.unlink()


def check(build, tool, *native_tests):
    check_report_writer(build, tool)
    env = dict(os.environ, TSAN_OPTIONS='halt_on_error=1')
    env.pop('SHIN_TSAN_PROBE', None)
    before = reports(build)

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
