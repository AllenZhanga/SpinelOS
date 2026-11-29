#!/usr/bin/env python3
"""Real shell first-window smoke test with a fresh home and a private Wayland bus."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def stop(process):
    try: os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError: pass
    try: process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--labwc', default='labwc')
    p.add_argument('--inside', type=Path)
    p.add_argument('--previous-css', action='store_true')
    a = p.parse_args()
    if a.inside:
        root = a.inside
        assert str(root).startswith('/tmp/spinel-shell-startup-')
        assert os.environ['XDG_RUNTIME_DIR'] == str(root / 'runtime')
        assert (root / 'config/gtk-4.0/gtk.css').exists() == a.previous_css
        with (root / 'shell.log').open('w') as log:
            shell = subprocess.Popen([a.binary], stdout=log, stderr=log, start_new_session=True)
            # Record identity so an interrupted observer cannot strand a shell.
            (root / 'shell.pid').write_text(str(shell.pid))
            try:
                deadline = time.monotonic() + 12
                while time.monotonic() < deadline:
                    assert shell.poll() is None, (root / 'shell.log').read_text()
                    response = subprocess.run(['gdbus', 'call', '--session', '--dest', 'org.spinelos.shell',
                        '--object-path', '/org/spinelos/shell', '--method', 'org.gtk.Actions.List'],
                        capture_output=True, text=True, timeout=2)
                    if response.returncode == 0 and 'toggle-launcher' in response.stdout: break
                    time.sleep(.1)
                else: raise AssertionError('shell never finished creating its first windows')
                time.sleep(1)
                assert shell.poll() is None, (root / 'shell.log').read_text()
                assert (root / 'config/gtk-4.0/gtk.css').is_file()
                assert 'CRITICAL' not in (root / 'shell.log').read_text(), (root / 'shell.log').read_text()
                print('PASS fresh GTK stylesheet, native desktop realization and action dispatch')
            finally:
                stop(shell)
                (root / 'shell.pid').unlink(missing_ok=True)
        return
    with tempfile.TemporaryDirectory(prefix='spinel-shell-startup-', dir='/tmp') as tmp:
        root = Path(tmp)
        for name in ('config', 'runtime', 'home', 'bin'): (root / name).mkdir(mode=0o700)
        shell_binary = root / 'bin/spinel-shell'
        shutil.copyfile(a.binary, shell_binary)
        shell_binary.chmod(0o700)
        # Prevent system-wide reloads and isolate unrelated application/service
        # launchers. The actual shell, GTK, CSS and Wayland remain under test.
        for name in ('pkill', 'killall', 'makoctl', 'spinel-webui', 'spinel-ime-session', 'systemctl',
                     'dbus-update-activation-environment', 'wpctl', 'pactl', 'nmcli', 'bluetoothctl'):
            command = root / 'bin' / name
            command.write_text('#!/bin/sh\nexit 0\n')
            command.chmod(0o700)
        power = root / 'bin/powerprofilesctl'
        power.write_text('#!/bin/sh\necho balanced\n'); power.chmod(0o700)
        # Use theme fallback icons: path discovery previously requested
        # background SVG loading despite never rendering these paintables.
        applications = root / 'data/applications'
        applications.mkdir(parents=True)
        for icon in ('printer', 'audio-card', 'input-keyboard', 'network-wired'):
            (applications / (icon + '.desktop')).write_text('[Desktop Entry]\nType=Application\nName=Startup ' +
                icon + '\nExec=true\nIcon=' + icon + '\n')
        (root / 'config/rc.xml').write_text('<labwc_config><keyboard><default/></keyboard></labwc_config>')
        for name in ('autostart', 'environment'): (root / 'config' / name).touch()
        if a.previous_css:
            styles = root / 'config/gtk-4.0'
            styles.mkdir()
            (styles / 'gtk.css').write_text('@import url("spinel-window-controls.css");\n')
            (styles / 'spinel-window-controls.css').write_text('/* previous generated revision */\n')
        (root / 'bus.conf').write_text('<busconfig><type>session</type><auth>EXTERNAL</auth><listen>unix:tmpdir=' +
            str(root / 'runtime') + '</listen><policy context="default"><allow send_destination="*"/>'
            '<allow receive_sender="*"/><allow own="*"/></policy></busconfig>')
        command = [sys.executable, str(Path(__file__).resolve()), '--binary', str(shell_binary), '--inside', tmp]
        if a.previous_css: command.append('--previous-css')
        runner = root / 'run.sh'
        runner.write_text('#!/bin/sh\n' + shlex.join(command) + '\nr=$?\necho "$r" > ' +
                          shlex.quote(str(root / 'status')) + '\nexit "$r"\n')
        runner.chmod(0o700)
        env = dict(os.environ, HOME=str(root / 'home'), XDG_RUNTIME_DIR=str(root / 'runtime'),
            XDG_CONFIG_HOME=str(root / 'config'), XDG_CONFIG_DIRS=str(root / 'config'),
            XDG_DATA_HOME=str(root / 'data'), XDG_CACHE_HOME=str(root / 'cache'),
            XDG_STATE_HOME=str(root / 'state'), PATH=str(root / 'bin') + ':' + os.environ['PATH'],
            WLR_BACKENDS='headless', WLR_RENDERER='pixman', GSK_RENDERER='cairo', GDK_BACKEND='wayland',
            GTK_THEME='Adwaita', GTK_A11Y='test', GDK_DEBUG='no-portals', GSETTINGS_BACKEND='memory',
            GIO_USE_VFS='local', SPINEL_TEST_ISOLATED='1', G_DEBUG='fatal-criticals')
        for key in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS', 'LABWC_PID'): env.pop(key, None)
        compositor = subprocess.Popen(['dbus-run-session', '--config-file=' + str(root / 'bus.conf'), '--',
            a.labwc, '-C', str(root / 'config'), '-S', str(runner)], env=env, start_new_session=True)
        try:
            assert compositor.wait(timeout=25) == 0
            assert (root / 'status').read_text().strip() == '0'
        finally:
            stop(compositor)
            marker = root / 'shell.pid'
            if marker.exists():
                # The observer and shell are in the same private session and
                # short-lived directory; still verify the copied executable.
                pid = int(marker.read_text())
                try:
                    if Path(f'/proc/{pid}/exe').resolve() == shell_binary: os.killpg(pid, signal.SIGKILL)
                except ProcessLookupError: pass


if __name__ == '__main__':
    main()
