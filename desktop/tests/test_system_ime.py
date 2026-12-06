#!/usr/bin/env python3
"""Validate system/ISO input payloads without touching the desktop or pacman."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument('--repo', type=Path, required=True)
p.add_argument('--build', type=Path, required=True)
p.add_argument('--labwc', required=True)
a = p.parse_args()
repo, build = a.repo.resolve(), a.build.resolve()
installer = repo / 'archiso/airootfs/usr/local/bin/spinel-ime-install'
session = repo / 'archiso/airootfs/usr/local/bin/spinel-ime-session'

def wait_file(path, process):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if path.exists(): return
        assert process.poll() is None, 'session helper exited before readiness: ' + str(process.returncode) + ': ' + ((path.parent / 'state/spinel-ime/session.log').read_text() if (path.parent / 'state/spinel-ime/session.log').exists() else 'no worker log')
        time.sleep(.01)
    raise AssertionError('session readiness timeout')

with tempfile.TemporaryDirectory(prefix='spinel-system-ime-') as tmp:
    root = Path(tmp)
    payload, installed = root / 'payload', root / 'installed'
    installed.mkdir()
    pam = installed / 'etc/pam.d'
    pam.mkdir(parents=True)
    pam_originals = {}
    for name in ('login', 'passwd'):
        text = (repo / 'archiso/airootfs/etc/pam.d' / name).read_text()
        text = text.split('# BEGIN SpinelOS keyring')[0]
        (pam / name).write_text(text)
        pam_originals[name] = text
    getty = installed / 'etc/systemd/system/getty@tty1.service.d/autologin.conf'
    getty.parent.mkdir(parents=True)
    getty.write_text('autologin choice must survive upgrades')
    keys = installed / 'home/user/.local/share/keyrings/Default_Keyring.keyring'
    keys.parent.mkdir(parents=True)
    keys.write_bytes(b'private encrypted fixture, never rewrite')

    subprocess.run(['bash', str(repo / 'scripts/stage-ime.sh'), str(build), str(payload)], check=True)
    # Local upgrades carry every shared desktop binary/helper, including the
    # screenshot editor and entry script; all must pass the runtime allowlist.
    runtime_names = subprocess.check_output(['bash', '-c',
        'source "$1"; printf "%s\\n" "${SPINEL_NATIVE_BINS[@]}" "${SPINEL_HELPER_BINS[@]}"',
        '--', str(repo / 'scripts/manifest.env')], text=True).splitlines()
    for name in runtime_names:
        binary = build / name
        source = binary if binary.is_file() else repo / 'archiso/airootfs/usr/local/bin' / name
        target = payload / 'usr/local/bin' / name
        shutil.copyfile(source, target)
        target.chmod(0o755)
    ui_source = payload / 'usr/local/share/spinel-shell/ui'
    shutil.copytree(repo / 'desktop/ui', ui_source)
    prefix = installed / 'usr/local'
    (prefix / 'bin').mkdir(parents=True)
    stale_ui = prefix / 'share/spinel-shell/ui'
    stale_ui.mkdir(parents=True)
    (stale_ui / 'index.html').write_text('old settings without background controls')
    sibling = stale_ui.parent / 'preserve-adjacent-file'
    sibling.write_text('unrelated data')
    old = prefix / 'bin/spinel-ime'
    old.write_bytes(b'old executing inode')
    units = installed / 'usr/lib/systemd/system'
    units.mkdir(parents=True)
    for name, target in [('systemd-networkd.service', 'multi-user.target'),
                         ('systemd-networkd-varlink.socket', 'sockets.target'),
                         ('iwd.service', 'multi-user.target'), ('NetworkManager.service', 'multi-user.target')]:
        (units / name).write_text('[Unit]\nDescription=Offline migration fixture\n[Install]\nWantedBy=' + target + '\n')
        wants = installed / ('etc/systemd/system/' + target + '.wants')
        wants.mkdir(parents=True, exist_ok=True)
        (wants / name).symlink_to('/usr/lib/systemd/system/' + name)
    words = installed / 'home/user/.local/share/spinel-ime/personal.log'
    words.parent.mkdir(parents=True)
    words.write_bytes(b'preserve personal words')
    choices = installed / 'home/user/.config/mimeapps.list'
    choices.parent.mkdir(parents=True)
    choices.write_bytes(b'[Default Applications]\ninode/directory=user-files.desktop;\nx-scheme-handler/https=user-browser.desktop;\n')
    saved_choices = choices.read_bytes()
    # Open readers keep their inode while a replacement is published atomically.
    with old.open('rb') as reader:
        subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)], check=True)
        assert reader.read() == b'old executing inode'
    assert words.read_bytes() == b'preserve personal words'
    assert os.access(installed / 'usr/local/bin/spinel-ime-speech', os.X_OK)
    assert keys.read_bytes() == b'private encrypted fixture, never rewrite'
    assert getty.read_text() == 'autologin choice must survive upgrades'
    for name in ('login', 'passwd'):
        assert 'pam_gnome_keyring.so' in (pam / name).read_text()
        assert (installed / 'etc/spinelos/login-backup' / name).read_text() == pam_originals[name]
    live_ui = installed / 'usr/share/spinel-shell/ui'
    assert (live_ui / 'index.html').read_bytes() == (ui_source / 'index.html').read_bytes()
    assert (live_ui / 'js/settings_background.js').read_bytes() == (ui_source / 'js/settings_background.js').read_bytes()
    assert not stale_ui.exists(), 'old /usr/local UI still shadows the managed UI'
    assert sibling.read_text() == 'unrelated data'
    assert choices.read_bytes() == saved_choices
    assert (installed / 'etc/xdg/mimeapps.list').read_bytes() == (repo / 'archiso/airootfs/etc/xdg/mimeapps.list').read_bytes()
    assert (installed / 'etc/systemd/user/spinel-session.target').read_bytes() == (repo / 'archiso/airootfs/etc/systemd/user/spinel-session.target').read_bytes()
    assert (installed / 'etc/systemd/user/spinel-session.target').stat().st_mode & 0o777 == 0o644
    assert (installed / 'usr/share/applications/mimeapps.list').read_bytes() == (repo / 'archiso/airootfs/usr/share/applications/mimeapps.list').read_bytes()
    for asset in ['usr/share/mime/packages/spinel-windows.xml', 'usr/share/applications/org.spinelos.WineOpen.desktop']:
        assert (installed / asset).read_bytes() == (repo / 'archiso/airootfs' / asset).read_bytes()
    assert old.read_bytes() == (payload / 'usr/local/bin/spinel-ime').read_bytes()
    assert old.stat().st_mode & 0o777 == 0o755
    english = payload / 'usr/local/share/spinel-ime/english.tsv'
    assert (prefix / 'share/spinel-ime/english.tsv').read_bytes() == english.read_bytes()
    assert (prefix / 'share/spinel-ime/sources/english/LICENSE').is_file()
    reply = subprocess.check_output([str(prefix / 'bin/spinel-ime-query'), '--binary',
        str(prefix / 'share/spinel-ime/system.spindict'), '--english-dictionary',
        str(prefix / 'share/spinel-ime/english.tsv'), '--query', 'token'], text=True)
    assert '\ttoken\t' in reply and '\tenglish' in reply
    for name in runtime_names:
        assert (prefix / 'bin' / name).read_bytes() == (payload / 'usr/local/bin' / name).read_bytes()
        assert (prefix / 'bin' / name).stat().st_mode & 0o777 == 0o755
    assert (prefix / 'bin/spinel-app-launch').stat().st_mode & 0o777 == 0o755
    adapters = prefix / 'share/spinel-app-launch/adapters'
    assert list(adapters.glob('*.json'))
    for adapter in adapters.glob('*.json'):
        assert adapter.read_bytes() == (payload / 'usr/local/share/spinel-app-launch/adapters' / adapter.name).read_bytes()
    assert not (installed / 'etc/systemd/system/multi-user.target.wants/systemd-networkd.service').is_symlink()
    assert not (installed / 'etc/systemd/system/sockets.target.wants/systemd-networkd-varlink.socket').is_symlink()
    assert not (installed / 'etc/systemd/system/multi-user.target.wants/iwd.service').is_symlink()
    assert (installed / 'etc/systemd/system/multi-user.target.wants/NetworkManager.service').is_symlink()
    assert (prefix / 'share/spinel-ime/system.spindict').stat().st_mode & 0o777 == 0o644
    assert (installed / 'etc/xdg/labwc/autostart').read_text().count('/usr/local/bin/spinel-ime-session') == 1
    assert (installed / 'etc/systemd/system-preset/00-spinel-network.preset').read_bytes() == (repo / 'archiso/airootfs/etc/systemd/system-preset/00-spinel-network.preset').read_bytes()
    dependencies = subprocess.check_output(['ldd', str(old)], text=True)
    assert 'libxkbcommon-x11' in dependencies
    assert not any(name in dependencies for name in ['libfcitx', 'librime', 'libyaml-cpp', 'libwebkit', 'libgtk-', 'libQt'])
    # IME-only payloads must not remove an existing fallback desktop UI.
    saved_ui = root / 'saved-ui'
    ui_source.rename(saved_ui)
    stale_ui.mkdir()
    (stale_ui / 'index.html').write_text('fallback desktop UI')
    subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)], check=True)
    assert (stale_ui / 'index.html').read_text() == 'fallback desktop UI'
    saved_ui.rename(ui_source)
    # Retiring an old symlink must never follow it and remove the new UI.
    shutil.rmtree(stale_ui)
    stale_ui.symlink_to('../../../share/spinel-shell/ui')
    subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)], check=True)
    assert not stale_ui.is_symlink()
    assert (live_ui / 'index.html').read_bytes() == (ui_source / 'index.html').read_bytes()
    print('PASS stale desktop UI retirement, IME-only preservation and symlink-safe reapplication')
    # Only an explicit user choice disables autologin; later upgrades keep it off.
    subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed),
                    '--password-login'], check=True)
    assert not getty.exists()
    assert (installed / 'etc/spinelos/login-backup/autologin.conf').read_text() == 'autologin choice must survive upgrades'
    subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)], check=True)
    assert not getty.exists()
    assert keys.read_bytes() == b'private encrypted fixture, never rewrite'
    # Reject incomplete data before touching the installed executable or config.
    license_file = payload / 'usr/local/share/spinel-ime/sources/pinyin-simp/LICENSE'
    saved_license = license_file.read_bytes()
    license_file.unlink()
    before = hashlib.sha256(old.read_bytes()).digest()
    rejected = subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)])
    assert rejected.returncode != 0 and hashlib.sha256(old.read_bytes()).digest() == before
    license_file.write_bytes(saved_license)
    saved_english = english.read_bytes()
    english.write_text('broken\t-1\n')
    rejected = subprocess.run(['bash', str(installer), '--source', str(payload), '--root', str(installed)])
    assert rejected.returncode != 0 and hashlib.sha256(old.read_bytes()).digest() == before
    english.write_bytes(saved_english)

    home, runtime, config = root / 'home', root / 'runtime', root / 'labwc'
    for path in [home, runtime, config]: path.mkdir(mode=0o700, exist_ok=True)
    (config / 'rc.xml').write_text('<labwc_config><keyboard><default/></keyboard></labwc_config>\n')
    for name in ['autostart', 'environment']: (config / name).touch()
    env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(config),
               XDG_CONFIG_DIRS=str(config), XDG_DATA_HOME=str(root / 'user-data'),
               DBUS_SESSION_BUS_ADDRESS='unix:path=/dev/null', WLR_BACKENDS='headless', WLR_RENDERER='pixman')
    for key in ['DISPLAY', 'WAYLAND_DISPLAY', 'SPINEL_IME_TRACE_FLOW', 'SPINEL_IME_TRACE_XIM']:
        env.pop(key, None)
    import shlex
    command = shlex.join([str(old), '--no-control', '--no-learning', '--exit-after-ms', '300'])
    started = subprocess.run([a.labwc, '-C', str(config), '-S', command], env=env, capture_output=True, text=True, timeout=10)
    assert started.returncode == 0 and 'Spinel input service ready' in started.stderr, (started.stdout, started.stderr)
    print('PASS installed ISO layout: runtime, attribution, offline dictionary startup, atomic upgrade, personal-data preservation')

    # Exercise session startup/restart/deduplication with private fake processes.
    fake = root / 'fake-prefix'
    binaries = fake / 'bin'
    binaries.mkdir(parents=True)
    marker, ready = root / 'starts', root / 'ready'
    controls = '''#!/usr/bin/python3
import os, signal, sys
from pathlib import Path
root=Path(os.environ['IME_SESSION_TEST_ROOT'])
if sys.argv[1]=='status': sys.exit(0 if (root/'ready').exists() else 1)
if sys.argv[1]=='stop':
    try: os.kill(int((root/'pid').read_text()), signal.SIGTERM)
    except (FileNotFoundError, ProcessLookupError): pass
    sys.exit(0)
sys.exit(2)
'''
    worker = '''#!/usr/bin/python3
import os, signal, sys, time
from pathlib import Path
root=Path(os.environ['IME_SESSION_TEST_ROOT'])
assert '--supervise' in sys.argv and '--dictionary' in sys.argv
assert '--log-file' in sys.argv and '--notify-failure' in sys.argv
if os.environ.get('DISPLAY'): assert '--xim' in sys.argv
else: assert '--xim' not in sys.argv
assert os.environ.get('XMODIFIERS') == '@im=spinel'
assert not os.environ.get('GTK_IM_MODULE')
assert not os.environ.get('QT_IM_MODULE') and not os.environ.get('GTK_IM_MODULE_FILE')
def stop(*args):
    (root/'ready').unlink(missing_ok=True)
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
(root/'pid').write_text(str(os.getpid()))
with (root/'starts').open('a') as f: f.write('start\\n')
(root/'ready').touch()
while True: time.sleep(.01)
'''
    for name, text in {'spinel-ime': worker, 'spinel-ime-ctl': controls,
                       'id': '#!/bin/sh\necho 1000\n', 'pgrep': '#!/bin/sh\nexit 1\n',
                       'pkill': '#!/bin/sh\nexit 99\n'}.items():
        path = binaries / name
        path.write_text(text)
        path.chmod(0o755)
    env.update(SPINEL_IME_PREFIX=str(fake), IME_SESSION_TEST_ROOT=str(root),
               PATH=str(binaries) + ':/usr/bin:/bin', GTK_IM_MODULE_FILE='/no/such/old-module-cache',
               GTK_IM_MODULE='wayland', QT_IM_MODULE='fcitx', DISPLAY=':99',
               XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'session-config'))
    first = subprocess.Popen(['bash', str(session)], env=env)
    second = None
    try:
        wait_file(ready, first)
        subprocess.run(['bash', str(session)], env=env, check=True, timeout=5)
        assert marker.read_text() == 'start\n'
        second = subprocess.Popen(['bash', str(session), '--restart'], env=env)
        first.wait(timeout=5)
        wait_file(ready, second)
        assert marker.read_text() == 'start\nstart\n'
        for name in ['org.fcitx.Fcitx5.desktop', 'fcitx5.desktop']:
            assert 'Hidden=true' in (root / 'session-config/autostart' / name).read_text()
    finally:
        for process in [second, first]:
            if process and process.poll() is None: process.terminate(); process.wait(timeout=5)
    print('PASS isolated session start, duplicate rejection, clean restart and old module/autostart retirement')

    # Test package transactions with fake pacman/rm, including failure and a
    # yaml-cpp library still needed by an unrelated package. Never run pacman.
    import json
    pacman = binaries / 'pacman'
    pacman.write_text("#!/usr/bin/python3\nimport json, os, sys\nfrom pathlib import Path\nroot=Path(os.environ['IME_SESSION_TEST_ROOT'])\np=root/'packages.json'\ns=json.loads(p.read_text())\nargs=sys.argv[1:]\nif args[0]=='-Qq': sys.exit(0 if args[1] in s['installed'] else 1)\nif args[0]=='-Qtq':\n    if not os.environ.get('IME_TEST_SHARED_YAML'): print('yaml-cpp')\n    sys.exit(0)\nassert args[:2]==['-Rns','--noconfirm'], args\nif os.environ.get('IME_TEST_PACMAN_FAIL'): sys.exit(13)\ns['removed'].append(args[2:])\ns['installed']=[x for x in s['installed'] if x not in args[2:]]\np.write_text(json.dumps(s))\n")
    pacman.chmod(0o755)
    cleanup = binaries / 'rm'
    cleanup.write_text('#!/bin/sh\n: > "$IME_SESSION_TEST_ROOT/cleanup-called"\n')
    cleanup.chmod(0o755)
    initial = ['fcitx5-rime', 'fcitx5-gtk', 'fcitx5', 'yaml-cpp', 'unrelated-app']
    for shared, failure in [(False, False), (True, False), (False, True)]:
        state = root / 'packages.json'
        state.write_text(json.dumps({'installed': initial, 'removed': []}))
        (root / 'cleanup-called').unlink(missing_ok=True)
        case_env = dict(env)
        for key in ['IME_TEST_SHARED_YAML', 'IME_TEST_PACMAN_FAIL']: case_env.pop(key, None)
        if shared: case_env['IME_TEST_SHARED_YAML'] = '1'
        if failure: case_env['IME_TEST_PACMAN_FAIL'] = '1'
        result = subprocess.run(['bash', '-c', 'source "$1"; remove_legacy_packages', '--', str(installer)], env=case_env)
        after = json.loads(state.read_text())
        assert result.returncode == (13 if failure else 0)
        if failure:
            assert after['installed'] == initial and not (root / 'cleanup-called').exists()
        else:
            assert after['removed'][0] == ['fcitx5-rime', 'fcitx5-gtk', 'fcitx5']
            assert 'unrelated-app' in after['installed']
            assert ('yaml-cpp' in after['installed']) == shared
            assert (root / 'cleanup-called').exists()
    print('PASS old-package transaction, failure abort and shared-library preservation')


packages = (repo / 'archiso/packages.custom.x86_64').read_text().splitlines()
assert not any(line.strip().startswith(('fcitx', 'rime-', 'yaml-cpp')) for line in packages)
assert '-Rdd' not in installer.read_text(), 'migration must retain pacman dependency checks'
assert '--supervise' in session.read_text()
for file in ['docker/build-inside-container.sh', 'scripts/dev-deploy.sh', 'scripts/release-ota.sh']:
    assert 'stage-ime.sh' in (repo / file).read_text(), file
print('PASS ISO/default session and deployment consistency')
