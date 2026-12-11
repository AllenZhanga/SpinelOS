#!/usr/bin/env python3
"""Cross-process file clipboard regression in a private Wayland session."""
import argparse
import os
from pathlib import Path
import shlex
import signal
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--driver', required=True)
parser.add_argument('--files', required=True)
parser.add_argument('--labwc', required=True)
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='spinel-files-clipboard-', dir='/tmp') as temporary:
    root = Path(temporary)
    for name in ('home', 'runtime', 'config', 'data', 'cache', 'state'):
        (root/name).mkdir(mode=0o700)
    (root/'config/rc.xml').write_text('<labwc_config/>')
    for name in ('autostart', 'environment'):
        (root/'config'/name).touch()
    bus = root/'bus.conf'
    bus.write_text('<busconfig><type>session</type><auth>EXTERNAL</auth><listen>unix:tmpdir='+str(root/'runtime')+
        '</listen><policy context="default"><allow send_destination="*"/><allow receive_sender="*"/>'
        '<allow own="*"/></policy></busconfig>')
    status, runner = root/'status', root/'run.sh'
    runner.write_text('#!/bin/sh\nexec 0</dev/null\n'+shlex.join([str(Path(args.driver).resolve()), str(Path(args.files).resolve()), str(root)])+
        '\nresult=$?\nprintf "%s" "$result" > '+shlex.quote(str(status))+'\nexit "$result"\n')
    runner.chmod(0o700)
    env = dict(os.environ, HOME=str(root/'home'), XDG_RUNTIME_DIR=str(root/'runtime'),
        XDG_CONFIG_HOME=str(root/'config'), XDG_CONFIG_DIRS=str(root/'config'), XDG_DATA_HOME=str(root/'data'),
        XDG_CACHE_HOME=str(root/'cache'), XDG_STATE_HOME=str(root/'state'),
        WLR_BACKENDS='headless', WLR_HEADLESS_OUTPUTS='1', WLR_RENDERER='pixman',
        GDK_BACKEND='wayland', GSK_RENDERER='cairo', GTK_A11Y='test', GDK_DEBUG='no-portals',
        GSETTINGS_BACKEND='memory', GIO_USE_VFS='local', G_DEBUG='fatal-warnings')
    for name in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS', 'GTK_IM_MODULE', 'GTK_IM_MODULE_FILE'):
        env.pop(name, None)
    process = subprocess.Popen(['dbus-run-session', '--config-file='+str(bus), '--', args.labwc,
        '-C', str(root/'config'), '-S', str(runner)], env=env, start_new_session=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        output, _ = process.communicate(timeout=30)
    finally:
        try: os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError: pass
    if not status.exists() or status.read_text() != '0':
        for log in root.rglob('apps.log'):
            output += '\n' + log.read_text()
        raise AssertionError(output)
    print(output)
