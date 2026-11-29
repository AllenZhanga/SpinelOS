#!/usr/bin/env python3
"""Exercise tray ownership in a private X server; never use the desktop DISPLAY."""
import argparse
import os
from pathlib import Path
import select
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--server', required=True)
p.add_argument('--binary', required=True)
a = p.parse_args()
with tempfile.TemporaryDirectory(prefix='spinel-xembed-') as temporary:
    root = Path(temporary)
    read_fd, write_fd = os.pipe()
    with (root / 'xserver.log').open('w') as log:
        server = subprocess.Popen([a.server, '-displayfd', str(write_fd), '-screen', '0', '800x600x24',
                                   '-nolisten', 'tcp', '-noreset'], pass_fds=(write_fd,), stdout=log, stderr=log)
        os.close(write_fd)
        try:
            assert select.select([read_fd], [], [], 8)[0], (root / 'xserver.log').read_text()
            number = os.read(read_fd, 128).decode().strip()
            assert number.isdecimal(), (root / 'xserver.log').read_text()
            env = dict(os.environ, DISPLAY=':' + number, SPINEL_XEMBED_TEST_PRIVATE=str(root))
            subprocess.run([a.binary], env=env, check=True, timeout=25)
        finally:
            os.close(read_fd)
            server.terminate()
            try:
                server.wait(timeout=3)
            except subprocess.TimeoutExpired:
                server.kill(); server.wait()
