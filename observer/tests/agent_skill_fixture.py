"""Seed a private, previously approved instruction bundle in an installer fixture."""

import hashlib
import json


def previous_instructions(call, client, directory, version='2.0.5-dev.0'):
    command = (f'{client}-skill', '--config', directory / 'config.toml') if client == 'codex' else (
        'claude-skill', '--config-dir', directory)
    plan = call(*command)
    assert plan['state'] == 'not-installed' and not plan['managed'], plan
    assert call(*command, '--revision', plan['revision'])['managed']
    target = directory / 'skills/shin-context'
    entry = target / 'SKILL.md'
    receipt = directory / '.shin-agent-skills/shin-context/state.json'
    # Keep the real directory identities and ownership. Model a release with
    # one older entry and a retired page, including the original content hashes.
    entry.write_bytes(b'# Previous guidance\n')
    retired = target / 'retired.md'
    retired.write_bytes(b'# Retired guidance\n')
    retired.chmod(0o600)
    saved = json.loads(receipt.read_bytes())
    saved['version'] = version
    for page in (entry, retired):
        saved['files'][page.name] = hashlib.sha256(page.read_bytes()).hexdigest()
    inventory = json.dumps(saved['files'], sort_keys=True, separators=(',', ':')).encode()
    saved['bundle_revision'] = hashlib.sha256(inventory).hexdigest()
    receipt.write_text(json.dumps(saved), encoding='utf-8')
    return entry, receipt
