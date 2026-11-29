#!/usr/bin/env python3
"""Exercise both expansion stages of the installer's real account template."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--installer', type=Path, required=True)
args = parser.parse_args()
source = args.installer.read_text()
# Extract the actual chroot invocation, including its heredoc delimiter: running
# only the inner text would miss premature expansion by the outer installer.
start = source.index('arch-chroot /mnt /bin/bash -euo pipefail')
end = source.index('\nEOF', start) + len('\nEOF')
fragment = source[start:end] + '\n'
with tempfile.TemporaryDirectory(prefix='spinel-installer-account-') as directory:
    root = Path(directory)
    capture = root / 'chroot.sh'
    command = '''set -euo pipefail
arch-chroot() {
    [[ $1 == /mnt && $2 == /bin/bash ]] || exit 90
    shift 2
    printf '%s\\n' "$@" > "$CAPTURE.args"
    cat > "$CAPTURE"
}
''' + fragment
    subprocess.run(['bash', '-c', command], check=True,
        env=dict(os.environ, TIMEZONE='Asia/Shanghai', USERNAME='iso-test', CAPTURE=str(capture)))
    arguments = (root / 'chroot.sh.args').read_text().splitlines()
    assert arguments == ['-euo', 'pipefail', '-s', '--', 'Asia/Shanghai', 'iso-test'], arguments
    inner = capture.read_text().replace('/etc/subuid', str(root / 'subuid')).replace('/etc/subgid', str(root / 'subgid'))
    for file in ('subuid', 'subgid'):
        (root / file).write_text('gamer:100000:65536\nother:200000:65536\n')
    # Only the account map files are real; system/account operations are stubs.
    stubs = '''
ln() { :; }; hwclock() { :; }; locale-gen() { :; }; systemctl() { :; }
id() { return 1; }
useradd() { printf '%s\\n' "$@" > "$ACCOUNT_CALL"; }
usermod() { exit 91; }
'''
    env = dict(os.environ, ACCOUNT_CALL=str(root / 'account-call'))
    for _ in range(2):
        subprocess.run(['bash', '-euo', 'pipefail', '-s', '--', 'Asia/Shanghai', 'iso-test'],
                       input=stubs + inner, text=True, check=True, env=env)
    for file in ('subuid', 'subgid'):
        assert (root / file).read_text() == 'other:200000:65536\niso-test:100000:65536\n'
    assert (root / 'account-call').read_text().splitlines()[-1] == 'iso-test'
print('PASS actual installer heredoc expansion, account arguments and idempotent subordinate maps')
