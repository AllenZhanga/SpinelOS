#!/usr/bin/env python3
"""Run the real ISO wrapper against a recording Docker CLI, with large artifacts."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--repo', type=Path, required=True)
a = p.parse_args()
repo = a.repo.resolve()
with tempfile.TemporaryDirectory(prefix='spinel-iso-context-') as temporary:
    root = Path(temporary)
    checkout = root / 'checkout with spaces'
    for directory in ('scripts', 'docker', 'build', 'out', '.cache', 'bin'):
        (checkout / directory).mkdir(parents=True)
    for file in ('scripts/build-iso.sh', 'scripts/source-version.sh', 'docker/Dockerfile.builder'):
        shutil.copyfile(repo / file, checkout / file)
    for directory in ('build', 'out', '.cache'):
        with (checkout / directory / 'large-artifact').open('wb') as file:
            file.truncate(16 * 1024**3)  # sparse: large contexts, negligible test storage
    docker = checkout / 'bin/docker'
    docker.write_text('''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
record = Path(os.environ['RECORD'])
args = sys.argv[1:]
if args[0] == 'build':
    assert args == ['build', '--platform', 'linux/amd64', '-t', 'spinelos-builder', '-'], args
    contents = sys.stdin.buffer.read(65537)
    assert contents == Path('docker/Dockerfile.builder').read_bytes()
    assert len(contents) < 65536
    record.write_text(json.dumps({'dockerfile_bytes': len(contents), 'build': args}))
elif args[0] == 'run':
    previous = json.loads(record.read_text())
    assert '-e' in args and 'SPINEL_BUILD_VERSION=0.1.42-deadbee' in args
    assert str(Path.cwd()) + ':/workspace' in args
    assert str(Path.cwd() / '.cache/pacman') + ':/var/cache/pacman/pkg' in args
    assert args[-2:] == ['bash', '/workspace/docker/build-inside-container.sh']
    previous['run'] = args
    record.write_text(json.dumps(previous))
else:
    raise AssertionError(args)
''')
    docker.chmod(0o700)
    record = root / 'record.json'
    env = dict(os.environ, PATH=str(docker.parent) + os.pathsep + os.environ['PATH'],
               SPINEL_BUILD_VERSION='0.1.42-deadbee', RECORD=str(record))
    # Default invocation keeps empty stdin context and standard test/compression flags.
    subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh')], cwd=root, env=env, check=True)
    result = json.loads(record.read_text())
    assert 'run' in result, result
    assert 'SPINEL_ISO_SKIP_TESTS=0' in result['run']
    assert 'SPINEL_ISO_FAST=0' in result['run']
    assert 'SPINEL_ISO_CLEAN_BUILD=0' in result['run']
    assert 'SPINEL_ISO_CTEST_JOBS=4' in result['run']
    assert not any(a.startswith('SPINEL_ISO_ZSTD_LEVEL=') for a in result['run'])
    assert (checkout / '.cache/pacman').is_dir()

    # --fast enables fast zstd level default and skips CTest unless --with-tests is supplied.
    subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh'), '--fast'], cwd=root, env=env, check=True)
    fast_res = json.loads(record.read_text())['run']
    assert 'SPINEL_ISO_FAST=1' in fast_res and 'SPINEL_ISO_SKIP_TESTS=1' in fast_res, fast_res

    subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh'), '--fast', '--with-tests'], cwd=root, env=env, check=True)
    fast_test_res = json.loads(record.read_text())['run']
    assert 'SPINEL_ISO_FAST=1' in fast_test_res and 'SPINEL_ISO_SKIP_TESTS=0' in fast_test_res, fast_test_res

    subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh'), '--clean', '--skip-tests', '--zstd-level', '6', '-j', '8'],
                   cwd=root, env=env, check=True)
    custom_res = json.loads(record.read_text())['run']
    assert 'SPINEL_ISO_CLEAN_BUILD=1' in custom_res
    assert 'SPINEL_ISO_SKIP_TESTS=1' in custom_res
    assert 'SPINEL_ISO_ZSTD_LEVEL=6' in custom_res
    assert 'SPINEL_ISO_CTEST_JOBS=8' in custom_res

    # Invalid compression level must fail fast before invoking Docker.
    record.unlink()
    bad = subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh'), '--zstd-level', '99'],
                         cwd=root, env=env, capture_output=True, text=True)
    assert bad.returncode != 0 and not record.exists(), bad

    # --help prints usage and exits 0 without invoking Docker.
    help_res = subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh'), '--help'],
                              cwd=root, env=env, capture_output=True, text=True)
    assert help_res.returncode == 0 and '--fast' in help_res.stdout and not record.exists(), help_res

    print('PASS empty stdin context with 48 GiB sparse artifacts; Dockerfile bytes:', result['dockerfile_bytes'])
