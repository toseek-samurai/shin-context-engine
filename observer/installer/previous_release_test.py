#!/usr/bin/env python3
"""Exercise the exact macOS archive with managed projects and older profile enrollments."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from pinned_archive import download_pinned_archive


def extract(cmake, archive, destination):
    destination.mkdir()
    subprocess.run([cmake, '-E', 'tar', 'xf', str(archive.resolve())],
                   cwd=destination, check=True, timeout=90)
    manifests = list(destination.glob('*/shin-kit.json'))
    assert len(manifests) == 1, f'Expected one kit in {archive.name}'
    return manifests[0].parent, json.loads(manifests[0].read_text())


def qualify(args, folder, candidate, target, baseline, *, managed):
    fixtures = Path(__file__).resolve().parents[2] / '.github/fixtures'
    pin = json.loads((fixtures / f'macos-{baseline}.json').read_text())
    archive = download_pinned_archive(pin, folder / pin['archive'])
    previous, prior = extract(args.cmake, archive, folder / baseline)
    assert 'v' + prior['version'] == pin['tag'], 'Unexpected previous Observer version'
    assert prior['core_version'] == pin['core_version'], 'Unexpected previous Core version'
    assert prior['version'] != target['version'], 'The previous kit cannot be the candidate'

    def run(script, case, *options, timeout=300):
        subprocess.run([sys.executable, '-B', str(Path(__file__).with_name(script)),
                        '--previous-kit', str(previous), '--candidate-kit', str(candidate),
                        '--report', str(args.proof / f'{baseline}-{case}.json'), *options],
                       check=True, timeout=timeout)

    # All new kits rebuild managed indexes, even across an Observer-only release.
    if not managed and prior['core_version'] == target['core_version']:
        run('same_core_update_test.py', 'update')
    else:
        for scenario in ('forward', 'rollback-resume'):
            options = ['--managed'] if managed else ['--with-marker']
            if managed and scenario == 'forward':
                options.append('--fresh-updater')
            run('format_transition_test.py', scenario, '--scenario', scenario, *options)
    run('mcp_handoff_test.py', 'mcp-handoff', *(['--managed'] if managed else []))
    if managed:
        run('update_recovery_test.py', 'recovery', '--helper', str(args.helper.resolve()),
            '--archive', str(args.candidate_archive.resolve()), timeout=600)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cmake', required=True)
    parser.add_argument('--candidate-archive', type=Path, required=True)
    parser.add_argument('--proof', type=Path, required=True)
    parser.add_argument('--helper', type=Path, required=True)
    args = parser.parse_args()
    args.proof.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='shin-previous-release-') as temporary:
        folder = Path(temporary)
        candidate, target = extract(args.cmake, args.candidate_archive, folder / 'new')
        qualify(args, folder, candidate, target, 'previous-release', managed=True)
        qualify(args, folder, candidate, target, 'profile-release', managed=False)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
