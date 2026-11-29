#!/usr/bin/env python3
"""Check ISO/local-upgrade provenance on isolated Git checkouts and worktrees."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--script', type=Path, required=True)
a = p.parse_args()
script = a.script.resolve()
env = dict(os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1')
env.pop('SPINEL_BUILD_VERSION', None)
with tempfile.TemporaryDirectory(prefix='spinel-source-version-') as temporary:
    root = Path(temporary)
    repo = root / 'checkout with spaces'
    repo.mkdir()
    def git(*args):
        return subprocess.check_output(['git', '-C', str(repo), *args], env=env, text=True).strip()
    def version(path=repo, override=None, success=True):
        result = subprocess.run(['bash', str(script), str(path)], env=env if override is None else
                                dict(env, SPINEL_BUILD_VERSION=override), capture_output=True, text=True)
        assert (result.returncode == 0) == success, result
        return result.stdout.strip()
    git('init', '-q')
    git('config', 'user.name', 'Provenance test')
    git('config', 'user.email', 'test@example.invalid')
    file = repo / 'source.txt'
    file.write_text('source\n')
    git('add', 'source.txt')
    git('commit', '-qm', 'initial')
    expected = '0.1.1-' + git('rev-parse', '--short=7', 'HEAD')
    assert version() == expected
    file.write_text('changed\n')
    assert version() == expected + '-dirty'
    git('checkout', '--', 'source.txt')
    extra = repo / 'untracked.txt'
    extra.touch()
    assert version() == expected + '-dirty'
    extra.unlink()
    linked = root / 'linked checkout'
    git('worktree', 'add', '-qb', 'linked-test', str(linked))
    assert (linked / '.git').is_file() and version(linked) == expected
    git('commit', '--allow-empty', '-qm', 'second revision')
    shallow = root / 'shallow checkout'
    subprocess.run(['git', 'clone', '-q', '--depth=1', 'file://' + str(repo), str(shallow)], env=env, check=True)
    version(shallow, success=False)
    assert version(shallow, override='0.1.2-deadbee') == '0.1.2-deadbee'
    archive = root / 'archive'
    archive.mkdir()
    version(archive, success=False)
    assert version(archive, override='0.1.42-deadbee') == '0.1.42-deadbee'
    for invalid in ['rolling', '0.1.0-rolling', '0.1.1-deadbee\nevil', '0.1.1-deadbee;false']:
        version(archive, override=invalid, success=False)
print('PASS checkout/worktree identity, dirty state, explicit metadata and missing Git rejection')
