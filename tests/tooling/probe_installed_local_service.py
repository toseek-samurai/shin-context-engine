#!/usr/bin/env python3
"""Read-only installed-kit proof; no inference, enrollment or source-body report."""
import argparse
import json
import math
import os
from pathlib import Path
import select
import statistics
import subprocess
import threading
import time


def locator(value):
    lines = value['source_context'].splitlines()
    source = next((line for line in lines if line.startswith('SOURCE ')), None)
    if source:
        columns = json.loads(next(line[5:] for line in lines if line.startswith('SHIN ')))['locator_columns']
        record = json.loads(source.split(' ', 2)[2])
        return record[columns.index('path')], 'source'
    for record in value.get('document_context', {}).get('evidence', []):
        if record.get('path'):
            return record['path'], 'document'
    raise RuntimeError('query-returned-no-source-or-document-locator')


def distribution(values):
    ordered = sorted(values)
    return {'p50': round(statistics.median(ordered), 3),
            'p95': round(ordered[math.ceil(0.95 * len(ordered)) - 1], 3)}


def sample_timing(reply, snapshot, elapsed, project=None):
    if reply.get('isError'):
        raise RuntimeError('mcp-sample-refused')
    value = json.loads(reply['content'][0]['text'])
    if not (snapshot and value.get('ok') and value.get('local_ready') and value.get('snapshot_id') == snapshot):
        raise RuntimeError('mcp-warm-snapshot-unavailable')
    if project and (value.get('mcp_project') != project or value.get('mcp_snapshot') != project + '/' + snapshot):
        raise RuntimeError('mcp-sample-scope-mismatch')
    phases = value['phase_ms']
    row = {'wall': elapsed, 'transport': value['transport_duration_ms'], 'admission': phases['admission'],
           'retrieval': phases['retrieval'], 'final_verification': phases['final_verification']}
    parts = value.get('adapter_phase_ms')
    if not isinstance(parts, dict) or set(parts) != {'queue', 'dispatch', 'prepare', 'bridge', 'complete'}:
        raise RuntimeError('mcp-sample-invalid-timing')
    row.update({'adapter_' + key: val for key, val in parts.items()})
    if any(type(t) not in (int, float) or not math.isfinite(t) or t < 0 for t in row.values()):
        raise RuntimeError('mcp-sample-invalid-timing')
    # The bridge includes transport. Do not subtract the RPC twice.
    if parts['bridge'] < row['transport'] or sum(parts.values()) > elapsed:
        raise RuntimeError('mcp-sample-invalid-timing')
    row['outside_transport'] = elapsed - row['transport']
    row['outside_adapter'] = elapsed - sum(parts.values())
    return row


def summarize(rows):
    return {key: distribution(row[key] for row in rows) for key in rows[0]}


def measure_mcp(rpc, query, snapshot, count, project=None):
    """Sample the same connection after warmup. Retain no query or body."""
    args = {'query': query, 'diagnostic': True}
    if project:
        args['project'] = project
    samples = []
    for _ in range(count):
        start = time.monotonic_ns()
        reply = rpc('tools/call', {'name': 'shin_query', 'arguments': args})
        samples.append(sample_timing(reply, snapshot, (time.monotonic_ns() - start) / 1e6, project))
    return {'samples': count, 'project_index': 0, 'ms': summarize(samples)}


def measure_parallel(batch, projects, count):
    """Rotate input positions and match each out-of-order result to its own snapshot."""
    positions = [[] for _ in projects]
    first, last = [], []
    for index in range(count):
        offset = index % len(projects)
        order = projects[offset:] + projects[:offset]
        calls = [('tools/call', {'name': 'shin_query', 'arguments': {
            'project': project, 'query': query, 'diagnostic': True}}) for project, query, _ in order]
        replies = batch(calls)
        if sorted(pos for pos, _, _ in replies) != list(range(len(order))):
            raise RuntimeError('mcp-sample-incomplete')
        for pos, reply, elapsed in replies:
            project, _, snapshot = order[pos]
            positions[pos].append(sample_timing(reply, snapshot, elapsed, project))
        first.append(min(t for _, _, t in replies))
        last.append(max(t for _, _, t in replies))
    return {'waves': count, 'first_ms': distribution(first), 'last_ms': distribution(last),
            'position_ms': [summarize(rows) for rows in positions]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ce', type=Path, required=True)
    parser.add_argument('--mcp', type=Path, required=True)
    parser.add_argument('--home', type=Path, required=True)
    parser.add_argument('--project', nargs=2, action='append', metavar=('ROOT', 'QUERY'), required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--repeats', type=int, default=1)
    parser.add_argument('--mcp-samples', type=int, default=0,
                        help='Additional warm diagnostic queries for the first project on one MCP connection (0..100)')
    parser.add_argument('--mcp-parallel-samples', type=int, default=0,
                        help='Rotate 2 to 4 distinct projects on one MCP connection (0..100 rounds)')
    args = parser.parse_args()
    ce = str(args.ce.resolve())
    home = str(args.home.resolve())
    if not 1 <= args.repeats <= 100:
        parser.error('--repeats must be in 1..100')
    if not 0 <= args.mcp_samples <= 100:
        parser.error('--mcp-samples must be in 0..100')
    roots = [root for root, _ in args.project]
    if not 0 <= args.mcp_parallel_samples <= 100:
        parser.error('--mcp-parallel-samples must be in 0..100')
    if args.mcp_parallel_samples and (not 2 <= len(roots) <= 4 or len(set(roots)) != len(roots)):
        parser.error('--mcp-parallel-samples requires 2..4 distinct projects and 1..100 rounds')
    done = threading.Event()
    samples, sample_errors, cases = [], [], []

    def sample():
        while not done.is_set():
            try:
                rows = subprocess.run(['/bin/ps', '-axo', 'pid=,ppid=,rss=,command='],
                    capture_output=True, text=True, timeout=3, check=True).stdout.splitlines()
                rows = [row.split(None, 3) for row in rows if len(row.split(None, 3)) == 4]
                supervisors = {int(row[0]) for row in rows if row[3] == f'{ce} _serve-supervised --home {home}'}
                owned = [row for row in rows if int(row[0]) in supervisors or
                    (int(row[1]) in supervisors and row[3] in
                     (f'{ce} _refresh-worker', f'{ce} _service-worker', f'{ce} _resident-worker'))]
                if supervisors:
                    samples.append({'rss_bytes': sum(int(row[2]) * 1024 for row in owned),
                                    'processes': len(owned)})
            except (OSError, subprocess.SubprocessError, ValueError):
                sample_errors.append('sampling-unavailable')
            done.wait(.2)

    def call(root, command):
        start = time.monotonic()
        run = subprocess.run([ce, *command, '--root', root, '--home', home, '--service'],
            capture_output=True, text=True, timeout=45)
        value = json.loads(run.stdout or run.stderr)
        if run.returncode or not value.get('ok'):
            raise RuntimeError(f"{root}: {command[0]}: " + value.get('error', {}).get('code', 'native-result-not-ok'))
        return value, round((time.monotonic() - start) * 1000, 2)

    sampler = threading.Thread(target=sample, daemon=True)
    sampler.start()
    adapter = None
    try:
        for root, query in args.project * args.repeats:
            value, query_ms = call(root, ['query', query])
            assert value['root'] == root
            snapshot = value['snapshot_id']
            path, evidence_kind = locator(value)
            inspected, read, inspect_ms, read_ms = {}, {}, None, None
            if evidence_kind == 'source':
                inspected, inspect_ms = call(root, ['inspect', path, '--snapshot', snapshot])
                read, read_ms = call(root, ['read', path, '--snapshot', snapshot])
                assert inspected['snapshot_id'] == snapshot == read['snapshot_id']
            else:
                # Native source-read accepts source-fact locators, not every document.
                document = (Path(root) / path).resolve(strict=True)
                assert document.is_relative_to(Path(root).resolve())
                with document.open('rb') as stream:
                    assert stream.read(65536), 'empty document evidence'
            cases.append({'root': root, 'version': value['version'], 'core_version': value['core_version'],
                'followup': 'native-inspect-read' if evidence_kind == 'source' else 'direct-document-read',
                'snapshot_id': snapshot, 'path': path, 'query_ms': query_ms, 'inspect_ms': inspect_ms,
                'read_ms': read_ms, 'native_read_complete': read.get('native_read_complete'), 'ok': True,
                'document_records': len(value['document_context']['evidence']),
                'transport_ms': {key: result.get('transport_duration_ms') for key, result in
                    [('query', value), ('inspect', inspected), ('read', read)]},
                'freshness_contract': value.get('freshness_contract'),
                'work_performed': {key: result.get('work_performed') for key, result in
                    [('query', value), ('inspect', inspected), ('read', read)]},
                'phase_ms': {key: result.get('phase_ms') for key, result in
                    [('query', value), ('inspect', inspected), ('read', read)]}})
        root, query = args.project[0]
        argv = [str(args.mcp.resolve()), '--home', home]
        for selected in (roots if args.mcp_parallel_samples else [root]):
            argv += ['--root', selected]
        adapter = subprocess.Popen(argv,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        sequence, pending = 0, b''

        def batch(calls):
            nonlocal sequence, pending
            expected, replies = {}, []
            start = time.monotonic_ns()
            for position, (method, params) in enumerate(calls):
                sequence += 1
                expected[sequence] = position
                adapter.stdin.write((json.dumps({'jsonrpc': '2.0', 'id': sequence,
                    'method': method, 'params': params}) + '\n').encode())
            adapter.stdin.flush()
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline:
                while b'\n' in pending:
                    line, pending = pending.split(b'\n', 1)
                    value = json.loads(line)
                    if 'id' not in value:
                        continue
                    if value['id'] not in expected or 'error' in value:
                        raise RuntimeError('native-mcp-unexpected-reply')
                    replies.append((expected.pop(value['id']), value['result'], (time.monotonic_ns() - start) / 1e6))
                    if not expected:
                        return replies
                if select.select([adapter.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                    chunk = os.read(adapter.stdout.fileno(), 8192)
                    assert chunk, 'native MCP EOF'
                    pending += chunk
                    assert len(pending) <= 1024 * 1024
            raise RuntimeError('native-mcp-timeout')

        def rpc(method, params):
            return batch([(method, params)])[0][1]

        initialized = rpc('initialize', {'protocolVersion': '2025-11-25', 'capabilities': {},
            'clientInfo': {'name': 'shin-installed-qualification', 'version': '1'}})
        assert initialized['serverInfo']['name'] == 'shin'
        adapter.stdin.write(b'{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
        adapter.stdin.flush()
        catalog = rpc('tools/list', {})['tools']
        tools = {'shin_status', 'shin_query', 'shin_inspect', 'shin_read', 'shin_help', 'shin_checkpoint', 'shin_resume'}
        if args.mcp_parallel_samples:
            tools.add('shin_projects')
        assert {tool['name'] for tool in catalog} == tools
        assert all(tool['annotations']['readOnlyHint'] == (tool['name'] != 'shin_checkpoint') for tool in catalog)
        scope = {}
        if args.mcp_parallel_samples:
            reply = rpc('tools/call', {'name': 'shin_projects', 'arguments': {}})
            entries = json.loads(reply['content'][0]['text'])['projects']
            handles = {row['root']: row['project'] for row in entries if row['binding_active']}
            if set(handles) != set(roots) or len(set(handles.values())) != len(roots):
                raise RuntimeError('native-mcp-catalog-mismatch')
            scope['project'] = handles[root]
        for name, arguments in [('shin_status', {}), ('shin_query', {'query': query})]:
            result = rpc('tools/call', {'name': name, 'arguments': {**scope, **arguments}})
            assert not result.get('isError')
            value = json.loads(result['content'][0]['text'])
            assert value['ok']
        if args.mcp_samples:
            timings = measure_mcp(rpc, query, value.get('snapshot_id'), args.mcp_samples, scope.get('project'))
        if args.mcp_parallel_samples:
            snapshots = {case['root']: case['snapshot_id'] for case in cases}
            selected = [(handles[r], q, snapshots[r]) for r, q in args.project]
            parallel = measure_parallel(batch, selected, args.mcp_parallel_samples)
        adapter.stdin.close()
        adapter.stdin = None
        adapter.wait(timeout=10)
        assert adapter.returncode == 0
    finally:
        if adapter and adapter.poll() is None:
            adapter.kill()
            adapter.communicate(timeout=5)
        done.set()
        sampler.join(timeout=4)
    report = {'schema_version': 'shin.installed-local-probe.v1', 'ok': True, 'cases': cases,
        'native_mcp': 'catalog-status-query-eof-passed', 'model_called': False,
        'resource_scope': 'sampled-sum-supervisor-and-direct-native-workers-not-capacity-gate',
        'sample_interval_ms': 200, 'samples': len(samples), 'sampling_errors': len(sample_errors),
        'sampled_peak_rss_bytes': max((row['rss_bytes'] for row in samples), default=None),
        'max_sampled_processes': max((row['processes'] for row in samples), default=None)}
    if args.mcp_samples:
        report['warm_mcp'] = timings
    if args.mcp_parallel_samples:
        report['parallel_mcp'] = parallel
    args.report.parent.mkdir(parents=True, exist_ok=True)
    with args.report.open('x') as output:
        json.dump(report, output, indent=2)
        output.write('\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
