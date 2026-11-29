#!/usr/bin/env python3
"""Isolated, offline QEMU ISO acceptance. Only creates/uses its own virtual disk.

Requires QEMU system-x86_64, qemu-img, /dev/kvm, and optionally OVMF firmware.
The ISO must contain qemu-guest-agent. No host block devices or writable shares.
"""
import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import secrets
import socket
import subprocess
import sys
import time

MARKER = 'spinel-iso-acceptance-v1'


class Channel:
    def __init__(self, path, qmp=False):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(20)
        self.socket.connect(str(path))
        self.file = self.socket.makefile('rwb', buffering=0)
        self.sequence = secrets.randbits(53) # QGA can retain replies across reconnects.
        if qmp:
            json.loads(self.file.readline())
            self.call('qmp_capabilities')

    def call(self, name, arguments=None):
        self.sequence += 1
        self.file.write((json.dumps(dict(execute=name, arguments=arguments or {}, id=self.sequence)) + '\n').encode())
        while True:
            line = self.file.readline()
            if not line: raise RuntimeError('VM channel closed')
            reply = json.loads(line)
            if reply.get('id') != self.sequence: continue
            if 'error' in reply: raise RuntimeError(str(reply['error']))
            return reply['return']

    def close(self):
        self.file.close()
        self.socket.close()


def read_state(run):
    if run.stat().st_uid != os.getuid() or run.stat().st_mode & 0o077:
        raise RuntimeError('VM directory must be private and owned by this user')
    state = json.loads((run / 'state.json').read_text())
    if state.get('marker') != MARKER: raise RuntimeError('unrecognized VM directory')
    return state


def write_state(run, state):
    (run / 'state.json').write_text(json.dumps(state, indent=2) + '\n')


def running(state):
    try:
        fields = Path(f"/proc/{state['pid']}/stat").read_text().rsplit(')', 1)[1].split()
        return fields[0] != 'Z' and fields[19] == state['start_ticks']
    except (FileNotFoundError, KeyError):
        return False


def launch(args):
    run = args.run
    if args.boot == 'live':
        run.mkdir(mode=0o700, parents=False, exist_ok=False)
        iso = args.iso.resolve(strict=True)
        if not iso.is_file(): raise RuntimeError('ISO must be a regular file')
        state = dict(marker=MARKER, iso=str(iso), mode=args.mode)
        if ',' in str(run) or ',' in str(iso): raise RuntimeError('QEMU paths must not contain commas')
        subprocess.run([args.qemu_img, 'create', '-f', 'qcow2', str(run / 'disk.qcow2'), '32G'], check=True)
        if args.mode == 'uefi':
            if not args.firmware_code or not args.firmware_vars:
                raise RuntimeError('UEFI needs --firmware-code and --firmware-vars')
            state['firmware_code'] = str(args.firmware_code.resolve(strict=True))
            shutil.copyfile(args.firmware_vars, run / 'vars.fd')
        write_state(run, state)
    else:
        state = read_state(run)
        if running(state): raise RuntimeError('stop the live VM before booting its installed disk')
    command = [args.qemu, '-machine', 'q35,accel=kvm', '-cpu', 'host', '-smp', '2', '-m', '3072',
        '-drive', f"if=none,id=target,file={run}/disk.qcow2,format=qcow2",
        '-device', 'virtio-blk-pci,drive=target,serial=SPINEL_ISO_TEST_DISK',
        '-nic', 'none', '-display', 'none', '-serial', 'file:' + str(run / 'serial.log'),
        '-qmp', f'unix:{run}/qmp.sock,server=on,wait=off', '-device', 'virtio-rng-pci',
        '-device', 'virtio-serial-pci,id=vserial0',
        '-chardev', f'socket,path={run}/qga.sock,server=on,wait=off,id=qga',
        '-device', 'virtserialport,chardev=qga,name=org.qemu.guest_agent.0']
    if state['mode'] == 'uefi':
        command += ['-drive', 'if=pflash,format=raw,readonly=on,file=' + state['firmware_code'],
                    '-drive', 'if=pflash,format=raw,file=' + str(run / 'vars.fd')]
    if args.boot == 'live':
        command += ['-drive', 'file=' + state['iso'] + ',media=cdrom,readonly=on', '-boot', 'd']
    else:
        command += ['-boot', 'c']
    if args.qemu_data: command += ['-L', str(args.qemu_data)]
    if args.vga_rom: command += ['-vga', 'none', '-device', 'VGA,romfile=' + str(args.vga_rom)]
    if args.bios: command += ['-bios', str(args.bios)]
    if args.share:
        share = args.share.resolve(strict=True)
        if not share.is_dir() or ',' in str(share): raise RuntimeError('invalid read-only share')
        command += ['-fsdev', f'local,id=share,path={share},security_model=none,readonly=on',
                    '-device', 'virtio-9p-pci,fsdev=share,mount_tag=SPINEL_TEST']
    for name in ('qmp.sock', 'qga.sock'): (run / name).unlink(missing_ok=True)
    with (run / ('qemu-' + args.boot + '.log')).open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, start_new_session=True)
    state.update(pid=process.pid, start_ticks=Path(f'/proc/{process.pid}/stat').read_text().rsplit(')', 1)[1].split()[19],
                 command=command, boot=args.boot)
    write_state(run, state)
    time.sleep(0.5)
    if process.poll() is not None: raise RuntimeError('QEMU failed; see ' + str(run / ('qemu-' + args.boot + '.log')))
    print('Started isolated VM:', run)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run', type=Path, required=True)
    sub = p.add_subparsers(dest='action', required=True)
    start = sub.add_parser('start')
    start.add_argument('--boot', choices=['live', 'installed'], default='live')
    start.add_argument('--mode', choices=['uefi', 'bios'], default='uefi')
    start.add_argument('--iso', type=Path)
    start.add_argument('--qemu', default='qemu-system-x86_64')
    start.add_argument('--qemu-img', default='qemu-img')
    for name in ('firmware-code', 'firmware-vars', 'qemu-data', 'vga-rom', 'bios', 'share'):
        start.add_argument('--' + name, type=Path)
    sub.add_parser('status')
    sub.add_parser('stop')
    sub.add_parser('screenshot')
    execute = sub.add_parser('exec')
    execute.add_argument('--script', type=Path, required=True, help='shell script executed inside the test guest as root')
    execute.add_argument('--timeout', type=float, default=60)
    args = p.parse_args()
    args.run = args.run.resolve()
    if ',' in str(args.run): p.error('VM paths must not contain commas')
    if args.action == 'start':
        if args.boot == 'live' and args.iso is None: p.error('live boot needs --iso')
        launch(args)
        return
    state = read_state(args.run)
    if not running(state): raise RuntimeError('this test VM is not running')
    channel = Channel(args.run / ('qga.sock' if args.action == 'exec' else 'qmp.sock'), args.action != 'exec')
    try:
        if args.action == 'exec':
            pid = channel.call('guest-exec', dict(path='/bin/bash', arg=['-euo', 'pipefail', '-c', args.script.read_text()],
                                                **{'capture-output': True}))['pid']
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                reply = channel.call('guest-exec-status', dict(pid=pid))
                if reply['exited']:
                    for key, stream in [('out-data', sys.stdout), ('err-data', sys.stderr)]:
                        if key in reply: stream.write(base64.b64decode(reply[key]).decode(errors='replace'))
                    if reply.get('out-truncated') or reply.get('err-truncated'): print('Guest output truncated', file=sys.stderr)
                    raise SystemExit(reply.get('exitcode', 1))
                time.sleep(0.5)
            raise RuntimeError(f'guest command timed out (guest PID {pid} may still be running)')
        if args.action == 'stop':
            channel.call('quit')
            deadline = time.monotonic() + 10
            while running(state) and time.monotonic() < deadline: time.sleep(0.1)
            if running(state): raise RuntimeError('QEMU did not stop; disk must not be reopened')
        elif args.action == 'screenshot':
            channel.call('screendump', dict(filename=str(args.run / ('screen-' + state['boot'] + '.ppm'))))
        else: print(json.dumps(channel.call('query-status')))
    finally:
        channel.close()


if __name__ == '__main__':
    main()
