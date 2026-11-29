#!/usr/bin/env python3
"""Measure the production supervisor/worker on a private headless Wayland seat.

No root, global cache eviction, real desktop input, or installed config changes.
A fresh process is not a cold boot: ELF/libraries/fonts can remain cached.
"""
import argparse
import ctypes
import hashlib
import json
import mmap
import os
from pathlib import Path
import select
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time


def stop(process):
    if process is None:
        return
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=4)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def remember(root, process):
    fields = Path(f'/proc/{process.pid}/stat').read_text().rsplit(')', 1)[1].split()
    (root / f'process-{process.pid}').write_text(fields[19])


def cleanup_orphans(root):
    # Startup commands have their own groups. If the observer was terminated,
    # reclaim only groups whose PID and creation time we recorded ourselves.
    for marker in root.glob('process-*'):
        pid = int(marker.name.split('-')[1])
        try:
            fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
            if fields[19] == marker.read_text(): os.killpg(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except FileNotFoundError:
            pass


def processes(parent):
    children = Path(f'/proc/{parent}/task/{parent}/children').read_text().split()
    return [parent] + [int(pid) for pid in children]


def snapshot(pids):
    result = []
    for pid in pids:
        directory = Path(f'/proc/{pid}')
        fields = (directory / 'stat').read_text().rsplit(')', 1)[1].split()
        memory = {}
        for line in (directory / 'smaps_rollup').read_text().splitlines():
            key, _, value = line.partition(':')
            if key in ('Rss', 'Pss', 'Private_Clean', 'Private_Dirty'):
                memory[key] = int(value.split()[0])
        result.append(dict(pid=pid, ticks=int(fields[11]) + int(fields[12]),
                           start_ticks=int(fields[19]), rss_kib=memory['Rss'], pss_kib=memory['Pss'],
                           uss_kib=memory['Private_Clean'] + memory['Private_Dirty']))
    return result


def checkpoint(process, name):
    if not select.select([process.stdout], [], [], 15)[0]:
        raise RuntimeError('editor checkpoint timed out: ' + name)
    if process.stdout.readline().strip() != name:
        raise RuntimeError('editor checkpoint failed: ' + name)


def resident_pages(path):
    # Map without reading: mincore reports residency without warming the file.
    with path.open('rb') as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_COPY) as mapping:
        count = (len(mapping) + mmap.PAGESIZE - 1) // mmap.PAGESIZE
        flags = (ctypes.c_ubyte * count)()
        anchor = ctypes.c_char.from_buffer(mapping)
        library = ctypes.CDLL(None, use_errno=True)
        result = library.mincore(ctypes.c_void_p(ctypes.addressof(anchor)), ctypes.c_size_t(len(mapping)), flags)
        del anchor
        if result != 0: raise OSError(ctypes.get_errno(), 'mincore failed')
        return dict(resident=sum(value & 1 for value in flags), total=count)


def measure(args, root):
    samples = []
    dictionary = Path(args.private_dictionary)
    # fsync before the optional eviction; only this private copy is affected.
    with dictionary.open('rb') as file:
        os.fsync(file.fileno())
    for attempt in range(args.runs):
        service = driver = None
        ready_read, ready_write = os.pipe()
        attempt_dir = root / str(attempt)
        attempt_dir.mkdir()
        env = dict(os.environ)
        for key, suffix in [('XDG_DATA_HOME', 'data'), ('XDG_STATE_HOME', 'state'), ('XDG_CACHE_HOME', 'cache')]:
            env[key] = str(attempt_dir / suffix)
        if args.evict_dictionary:
            with dictionary.open('rb') as file:
                os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        cached = resident_pages(dictionary)
        try:
            with (attempt_dir / 'service.log').open('w') as log:
                started = time.perf_counter()
                service = subprocess.Popen([args.service, '--supervise', '--dictionary', str(dictionary),
                    '--ready-fd', str(ready_write), '--log-file', str(attempt_dir / 'worker.log')],
                    env=env, pass_fds=(ready_write,), stdout=log, stderr=log, start_new_session=True)
                remember(root, service)
                os.close(ready_write)
                ready_write = -1
                if not select.select([ready_read], [], [], 15)[0] or os.read(ready_read, 1) != b'R':
                    raise RuntimeError('input service did not become ready')
                readiness = (time.perf_counter() - started) * 1000
                pids = processes(service.pid)
                if len(pids) != 2:
                    raise RuntimeError('expected exactly supervisor + worker: ' + str(pids))
                sample = dict(readiness_ms=readiness, dictionary_pages_before_exec=cached, ready=snapshot(pids))
                driver = subprocess.Popen([args.driver, args.editor, str(root / f'editor-{attempt}.sock')], env=env,
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, start_new_session=True)
                remember(root, driver)
                checkpoint(driver, 'preedit')
                sample['preedit'] = snapshot(pids)
                driver.stdin.write('x'); driver.stdin.flush()
                checkpoint(driver, 'idle')
                # Allow commit/personal dictionary debounce to finish before idle.
                time.sleep(1)
                before = snapshot(pids)
                start_idle = time.perf_counter()
                time.sleep(args.idle_seconds if attempt == args.runs - 1 else 0.25)
                after = snapshot(pids)
                elapsed = time.perf_counter() - start_idle
                if [p['start_ticks'] for p in before] != [p['start_ticks'] for p in after]:
                    raise RuntimeError('input service restarted during measurement')
                sample.update(idle=after, idle_seconds=elapsed,
                    idle_cpu_one_core_percent=100 * sum(b['ticks'] - a['ticks'] for a, b in zip(before, after)) /
                        os.sysconf('SC_CLK_TCK') / elapsed)
                driver.stdin.write('x'); driver.stdin.flush()
                if driver.wait(timeout=8):
                    raise RuntimeError('editor did not exit cleanly')
                samples.append(sample)
                print(f"run {attempt + 1}: ready {readiness:.2f} ms, idle {sample['idle_cpu_one_core_percent']:.3f}%", flush=True)
        finally:
            os.close(ready_read)
            if ready_write >= 0: os.close(ready_write)
            stop(driver)
            stop(service)
    result = dict(version=subprocess.check_output([args.service, '--version'], text=True).strip(),
        kernel=os.uname().release, machine=os.uname().machine,
        cpu_model=next((line.split(':', 1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines()
                        if line.startswith('model name')), 'unknown'),
        service_sha256=hashlib.sha256(Path(args.service).read_bytes()).hexdigest(),
        dictionary_sha256=hashlib.sha256(Path(args.dictionary).read_bytes()).hexdigest(),
        dictionary_bytes=Path(args.dictionary).stat().st_size, ticks_per_second=os.sysconf('SC_CLK_TCK'),
        cache_mode='private dictionary POSIX_FADV_DONTNEED requested' if args.evict_dictionary else 'OS page cache retained',
        scope='process-cold supervisor + worker; compositor ready; GTK editor excluded; ELF/library/font caches uncontrolled',
        readiness_median_ms=statistics.median(sample['readiness_ms'] for sample in samples), samples=samples)
    Path(args.output).write_text(json.dumps(result, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('service', 'driver', 'editor', 'dictionary', 'output'):
        parser.add_argument('--' + name, required=True)
    parser.add_argument('--labwc', default='labwc')
    parser.add_argument('--runs', type=int, default=5)
    parser.add_argument('--idle-seconds', type=float, default=20)
    parser.add_argument('--evict-dictionary', action='store_true')
    parser.add_argument('--cache-directory', type=Path, help='writable directory on a disk filesystem for the private dictionary copy')
    parser.add_argument('--private-dictionary', help=argparse.SUPPRESS)
    parser.add_argument('--inner', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.runs <= 20 or not 1 <= args.idle_seconds <= 60:
        parser.error('runs must be 1..20 and idle-seconds 1..60')
    if args.inner:
        if not args.inner.startswith('/tmp/spinel-ime-perf-') or os.environ.get('XDG_RUNTIME_DIR') != args.inner + '/runtime':
            parser.error('private performance session is required')
        measure(args, Path(args.inner))
        return
    for name in ('service', 'driver', 'editor', 'dictionary', 'output'):
        setattr(args, name, str(Path(getattr(args, name)).resolve()))
    cache_directory = args.cache_directory or Path(args.output).parent
    cache_directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='spinel-ime-perf-', dir='/tmp') as temporary, \
         tempfile.TemporaryDirectory(prefix='.spinel-ime-dictionary-', dir=cache_directory.resolve()) as cachedir:
        root = Path(temporary)
        private_dictionary = Path(cachedir) / 'system.spindict'
        shutil.copyfile(args.dictionary, private_dictionary)
        for name in ('runtime', 'config', 'home'):
            (root / name).mkdir(mode=0o700)
        (root / 'config/rc.xml').write_text('<labwc_config><keyboard><default/></keyboard></labwc_config>')
        for name in ('autostart', 'environment'): (root / 'config' / name).touch()
        bus_config = root / 'bus.conf'
        bus_config.write_text('<busconfig><type>session</type><auth>EXTERNAL</auth><listen>unix:tmpdir=' +
            str(root / 'runtime') + '</listen><policy context="default"><allow send_destination="*"/>'
            '<allow receive_sender="*"/><allow own="*"/></policy></busconfig>')
        status = root / 'status'
        command = [sys.executable, str(Path(__file__).resolve())]
        for key in ('service', 'driver', 'editor', 'dictionary', 'output', 'runs', 'idle_seconds'):
            command += ['--' + key.replace('_', '-'), str(getattr(args, key))]
        if args.evict_dictionary: command.append('--evict-dictionary')
        command += ['--inner', temporary, '--private-dictionary', str(private_dictionary)]
        runner = root / 'run.sh'
        runner.write_text('#!/bin/sh\n' + shlex.join(command) + '\nresult=$?\necho "$result" > ' +
                          shlex.quote(str(status)) + '\nexit "$result"\n')
        runner.chmod(0o700)
        env = dict(os.environ, HOME=str(root / 'home'), XDG_RUNTIME_DIR=str(root / 'runtime'),
            XDG_CONFIG_HOME=str(root / 'config'), XDG_CONFIG_DIRS=str(root / 'config'),
            XDG_DATA_HOME=str(root / 'data'), XDG_CACHE_HOME=str(root / 'cache'),
            WLR_BACKENDS='headless', WLR_RENDERER='pixman', GSETTINGS_BACKEND='memory',
            GTK_IM_MODULE='wayland', GDK_BACKEND='wayland', GSK_RENDERER='cairo',
            NO_AT_BRIDGE='1', GTK_A11Y='test', GDK_DEBUG='no-portals', GIO_USE_VFS='local')
        for key in ('WAYLAND_DISPLAY', 'DISPLAY', 'DBUS_SESSION_BUS_ADDRESS'): env.pop(key, None)
        compositor = subprocess.Popen(['dbus-run-session', '--config-file=' + str(bus_config), '--',
            args.labwc, '-C', str(root / 'config'), '-S', str(runner)], env=env, start_new_session=True)
        try:
            code = compositor.wait(timeout=args.runs * 40 + args.idle_seconds + 20)
            if code or not status.exists() or status.read_text().strip() != '0':
                raise RuntimeError('isolated performance session failed')
        finally:
            stop(compositor)
            cleanup_orphans(root)


if __name__ == '__main__':
    main()
