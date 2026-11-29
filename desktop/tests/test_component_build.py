#!/usr/bin/env python3
"""Verify Files configuration without the other components' build dependencies."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--cmake', required=True)
parser.add_argument('--source', type=Path, required=True)
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='spinel-component-') as temporary:
    root = Path(temporary)
    tool = shutil.which('pkg-config')
    assert tool
    wrapper = root / 'pkg-config'
    wrapper.write_text('#!' + sys.executable + '\n' +
        'import os,sys\n' +
        'for arg in sys.argv[1:]:\n' +
        ' if arg.startswith(("webkit", "vte-", "gtk4-layer-shell", "xcb", "wayland", "xkbcommon", "pangocairo", "fontconfig")): sys.exit(91)\n' +
        'os.execv(' + repr(tool) + ', [' + repr(tool) + ', *sys.argv[1:]])\n')
    wrapper.chmod(0o700)
    presets = json.loads((args.source / 'CMakePresets.json').read_text())
    values = next(p['cacheVariables'] for p in presets['configurePresets'] if p['name'] == 'files-only')
    command = [args.cmake, '-S', str(args.source), '-B', str(root / 'build'),
               '-DPKG_CONFIG_EXECUTABLE=' + str(wrapper)]
    command += ['-D' + key + '=' + ('ON' if value else 'OFF') for key, value in values.items()]
    configured = subprocess.run(command, capture_output=True, text=True)
    assert configured.returncode == 0, configured.stdout + configured.stderr
    targets = subprocess.check_output([args.cmake, '--build', str(root / 'build'), '--target', 'help'], text=True)
    assert 'spinel-files' in targets
    for absent in ['spinel-shell', 'spinel-webui', 'spinel-terminal', 'spinel-ime', 'spinel-tests', 'spinel-process-task-tests']:
        assert absent not in targets, absent
    cache = (root / 'build/CMakeCache.txt').read_text()
    assert 'OPENSSL_CRYPTO_LIBRARY' not in cache
print('PASS component-only dependency configuration and disabled test targets')
