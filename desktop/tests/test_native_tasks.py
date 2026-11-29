#!/usr/bin/env python3
"""Exercise GTK task lifetimes on a private Wayland display and session bus."""
import argparse
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--binary', type=Path, required=True)
p.add_argument('--labwc', required=True)
a = p.parse_args()
with tempfile.TemporaryDirectory(prefix='spinel-native-tasks-', dir='/tmp') as temporary:
    root = Path(temporary)
    for name in ('home', 'runtime', 'config', 'data', 'cache', 'state', 'bin'):
        (root / name).mkdir(mode=0o700)
    (root / 'config/rc.xml').write_text('<labwc_config/>')
    for name in ('autostart', 'environment'):
        (root / 'config' / name).touch()
    helper = root / 'bin/spinel-windows'
    helper.write_text('#!' + sys.executable + '''
from pathlib import Path
import os,sys,time
root=Path(os.environ['TASK_TEST_ROOT'])
mode=(root/'mode').read_text()
(root/'query.pid').write_text(str(os.getpid()))
if sys.argv[1]=='list' and mode=='badlist':print('invalid INI reply');sys.exit(0)
if sys.argv[1]=='prepare':
    (root/'prepare-started').write_text(str(os.getpid()))
    time.sleep(.2)
    for i in range(160):
        print('progress:'+'x'*4096,flush=True)
        print('stderr:'+'y'*1024,file=sys.stderr,flush=True)
    (root/'prepare-done').write_text('done')
    sys.exit(7 if mode=='prepare-fail' else 0)
if sys.argv[1]!='status':
    (root/'unexpected-operation').write_text(sys.argv[1]);sys.exit(9)
if mode=='slow':time.sleep(30)
if mode=='delay':time.sleep(.35)
if mode=='error':print('fixture query error',file=sys.stderr);sys.exit(2)
print('fixture profile warning',file=sys.stderr)
print('[Runtime]\\nid=fixture\\nname=fixture\\nengine=ge\\nversion=test-1\\nready=true\\n')
''')
    helper.chmod(0o700)
    bus = root / 'bus.conf'
    bus.write_text('<busconfig><type>session</type><auth>EXTERNAL</auth><listen>unix:tmpdir=' +
        str(root / 'runtime') + '</listen><policy context="default"><allow send_destination="*"/>'
        '<allow receive_sender="*"/><allow own="*"/></policy></busconfig>')
    status = root / 'status'
    runner = root / 'run.sh'
    runner.write_text('#!/bin/sh\n' + shlex.join([str(a.binary.resolve()), str(root)]) +
        '\nresult=$?\nprintf "%s" "$result" > ' + shlex.quote(str(status)) + '\nexit "$result"\n')
    runner.chmod(0o700)
    env = dict(os.environ, HOME=str(root / 'home'), XDG_RUNTIME_DIR=str(root / 'runtime'),
        XDG_CONFIG_HOME=str(root / 'config'), XDG_CONFIG_DIRS=str(root / 'config'), XDG_DATA_HOME=str(root / 'data'),
        XDG_CACHE_HOME=str(root / 'cache'), XDG_STATE_HOME=str(root / 'state'),
        PATH=str(root / 'bin') + ':' + os.environ['PATH'], TASK_TEST_ROOT=str(root),
        WLR_BACKENDS='headless', WLR_RENDERER='pixman', GDK_BACKEND='wayland', GSK_RENDERER='cairo',
        GTK_A11Y='test', GDK_DEBUG='no-portals', GSETTINGS_BACKEND='memory', GIO_USE_VFS='local',
        SPINEL_TEST_ISOLATED='1', G_DEBUG='fatal-warnings')
    for name in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS', 'GTK_IM_MODULE', 'GTK_IM_MODULE_FILE'):
        env.pop(name, None)
    with (root / 'output.log').open('w') as log:
        process = subprocess.Popen(['dbus-run-session', '--config-file=' + str(bus), '--', a.labwc,
            '-C', str(root / 'config'), '-S', str(runner)], env=env, stdout=log, stderr=log, start_new_session=True)
        try:
            process.wait(timeout=30)
            assert status.exists() and status.read_text() == '0', (root / 'output.log').read_text()
            assert not (root / 'unexpected-operation').exists(), 'retry started a prepare/install operation'
        finally:
            try: os.killpg(process.pid, signal.SIGTERM)
            except ProcessLookupError: pass
            if process.poll() is None:
                try: process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL); process.wait()
print('PASS isolated GTK task lifetimes, asynchronous queries, deadline/cancel and profile retry')
