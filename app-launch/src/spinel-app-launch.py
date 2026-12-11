#!/usr/bin/env python3
"""Optional, standalone application-launch adapters; Python stdlib only."""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys

SCRIPT = Path(__file__).resolve()
POLICIES = SCRIPT.parent.parent / 'share/spinel-app-launch/adapters'
if not POLICIES.is_dir():
    POLICIES = SCRIPT.parent.parent / 'adapters'  # standalone source checkout


def policy(name):
    if not re.fullmatch(r'[a-z0-9][a-z0-9_-]{0,63}', name):
        raise ValueError('invalid adapter identifier')
    with (POLICIES / (name + '.json')).open() as source:
        text = source.read(65537)
    if len(text) > 65536:
        raise ValueError('adapter is too large')
    value = json.loads(text)
    if not isinstance(value, dict) or value.get('schema') != 1:
        raise ValueError('unsupported adapter schema')
    for key in ('executables', 'arguments', 'handoff_exit_codes'):
        if not isinstance(value.get(key), list) or len(value[key]) > 64:
            raise ValueError('invalid adapter field: ' + key)
    for key in ('executables', 'arguments'):
        if not all(isinstance(item, str) and item and '\x00' not in item for item in value[key]):
            raise ValueError('invalid adapter field: ' + key)
    if not value['executables'] or any('/' in item for item in value['executables']):
        raise ValueError('invalid executable names')
    if not all(type(item) is int and 1 <= item <= 125 for item in value['handoff_exit_codes']):
        raise ValueError('invalid handoff exit codes')
    for key in ('profile', 'instance_executable'):
        item = value.get(key)
        if not isinstance(item, str) or not re.fullmatch(r'[a-zA-Z0-9_.-]+', item) or item in ('.', '..'):
            raise ValueError('invalid adapter field: ' + key)
    unset = value.get('environment_unset', [])
    if (not isinstance(unset, list) or len(unset) > 32 or
            any(not isinstance(item, str) or not re.fullmatch(r'[A-Z_][A-Z0-9_]{0,63}', item) or
                item in ('HOME', 'XDG_CONFIG_HOME') for item in unset)):
        raise ValueError('invalid adapter field: environment_unset')
    return value


def application_index(command):
    """Recognize supported argv wrappers without executing a shell/parser."""
    index = 0
    for _ in range(4):
        if index >= len(command):
            return None
        name = Path(command[index]).name
        if name == 'distrobox-enter':
            index += 1
            while index < len(command) and command[index] != '--':
                if command[index] in ('-n', '--name') and index + 1 < len(command):
                    index += 2
                elif command[index].startswith('--name='):
                    index += 1
                else:
                    return None
            if index == len(command):
                return None
            index += 1
        elif name == 'env':
            index += 1
            while index < len(command):
                arg = command[index]
                if arg in ('-u', '--unset'):
                    if index + 1 == len(command) or command[index + 1] in ('HOME', 'XDG_CONFIG_HOME'):
                        return None
                    index += 2
                elif arg.startswith('--unset='):
                    if arg.partition('=')[2] in ('HOME', 'XDG_CONFIG_HOME'):
                        return None
                    index += 1
                elif arg == '--':
                    index += 1
                    break
                elif '=' in arg and not arg.startswith('-'):
                    if arg.partition('=')[0] not in ('GDK_BACKEND', 'GTK_IM_MODULE'):
                        return None
                    index += 1
                else:
                    break
        else:
            return index
    return None


def matches(command, value):
    index = application_index(command)
    return (index is not None and Path(command[index]).name in value['executables'] and
            all(arg in value['arguments'] for arg in command[index + 1:]))


def instance(value):
    """Same-account default-profile evidence, with PID-reuse protection."""
    try:
        profile = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / value['profile']
        lock = os.readlink(profile / 'SingletonLock')
        cookie = os.readlink(profile / 'SingletonCookie')
        host, _, number = lock.rpartition('-')
        if host != socket.gethostname() or not re.fullmatch(r'[0-9]+', number) or not cookie:
            return None
        pid = int(number)
        if pid <= 1:
            return None
        process = Path('/proc') / str(pid)
        if process.stat().st_uid != os.getuid():
            return None
        executable = os.readlink(process / 'exe')
        if Path(executable).name != value['instance_executable']:
            return None
        fields = (process / 'stat').read_text().rpartition(')')[2].split()
        if fields[0] in ('Z', 'X'):
            return None
        return lock, cookie, executable, fields[19]
    except (OSError, ValueError, IndexError):
        return None


def select(command, adapter=None):
    names = [adapter] if adapter else sorted(path.stem for path in POLICIES.glob('*.json'))
    for name in names[:64]:
        try:
            value = policy(name)
        except (OSError, ValueError) as error:
            if adapter:
                raise
            print('spinel-app-launch: skipping invalid adapter ' + name + ': ' + str(error), file=sys.stderr)
            continue
        index = application_index(command)
        if index is None or Path(command[index]).name not in value['executables']:
            continue
        # Environment adaptation also applies to cold starts and URI launches.
        # Handoff conversion remains restricted to the exact known argv/profile.
        before = instance(value) if matches(command, value) else None
        selected = (value, before) if before is not None else None
        unset = value.get('environment_unset', [])
        if unset:
            # Apply inside Distrobox and after existing env assignments. Clearing
            # only our own environment would let either wrapper reintroduce them.
            clean = ['/usr/bin/env']
            for name in unset:
                clean.extend(('-u', name))
            command = command[:index] + clean + command[index:]
        return command, selected
    return command, None


def relay_signal(signum):
    if signum not in (signal.SIGKILL, signal.SIGSTOP):
        signal.signal(signum, signal.SIG_DFL)
    os.kill(os.getpid(), signum)
    return 128 + signum


def launch(command, selected):
    if selected is None:
        # No adapter/evidence: replace ourselves. No Python process remains,
        # and the parent receives the original program's exit/signal directly.
        os.execvp(command[0], command)
    value, before = selected
    process = None
    received = []
    previous = {}
    def forward(signum, _frame):
        received.append(signum)
        if process is not None:
            try:
                process.send_signal(signum)
            except ProcessLookupError:
                pass
    try:
        for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            previous[signum] = signal.signal(signum, forward)
        process = subprocess.Popen(command)
        if received:
            forward(received[-1], None)
        code = process.wait()
    finally:
        for signum, handler in previous.items():
            signal.signal(signum, handler)
    if received:
        return relay_signal(received[-1])
    if code < 0:
        return relay_signal(-code)
    if code in value['handoff_exit_codes'] and instance(value) == before:
        print('spinel-app-launch: confirmed single-instance handoff (exit ' + str(code) + ')', file=sys.stderr)
        return 0
    return code


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--auto', action='store_true')
    mode.add_argument('--adapter', metavar='ID')
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    if not command:
        parser.error('a command after -- is required')
    try:
        command, selected = select(command, args.adapter)
        return launch(command, selected)
    except FileNotFoundError as error:
        print('spinel-app-launch: ' + str(error), file=sys.stderr)
        return 127
    except PermissionError as error:
        print('spinel-app-launch: ' + str(error), file=sys.stderr)
        return 126
    except (OSError, ValueError) as error:
        print('spinel-app-launch: ' + str(error), file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
