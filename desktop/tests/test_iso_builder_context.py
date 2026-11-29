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
    subprocess.run(['bash', str(checkout / 'scripts/build-iso.sh')], cwd=root, env=env, check=True)
    result = json.loads(record.read_text())
    assert 'run' in result, result
    assert (checkout / '.cache/pacman').is_dir()
    print('PASS empty stdin context with 48 GiB sparse artifacts; Dockerfile bytes:', result['dockerfile_bytes'])
