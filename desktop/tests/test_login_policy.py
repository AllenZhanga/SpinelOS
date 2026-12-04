#!/usr/bin/env python3
"""Exercise login configuration against private roots, never the host PAM stack."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--repo', required=True, type=Path)
a = p.parse_args()
helper = a.repo / 'archiso/airootfs/usr/local/bin/spinel-login-setup'
with tempfile.TemporaryDirectory(prefix='spinel-login-policy-') as directory:
    root = Path(directory)
    pam = root / 'etc/pam.d'
    pam.mkdir(parents=True)
    originals = {}
    for name in ('login', 'passwd', 'greetd'):
        text = (a.repo / 'archiso/airootfs/etc/pam.d' / name).read_text()
        text = text.split('# BEGIN SpinelOS keyring')[0] + '# custom administrator rule\n'
        (pam / name).write_text(text)
        originals[name] = text
    greetd_unit = root / 'usr/lib/systemd/system/greetd.service'
    greetd_unit.parent.mkdir(parents=True)
    greetd_unit.write_text('[Unit]\nDescription=Greeter daemon\n[Service]\nExecStart=/usr/bin/greetd\n[Install]\nAlias=display-manager.service\n')
    (greetd_unit.parent / 'graphical.target').write_text('[Unit]\nDescription=Graphical Interface\nWants=display-manager.service\n')
    key = root / 'home/fixture/.local/share/keyrings/Default_Keyring.keyring'
    key.parent.mkdir(parents=True)
    key.write_bytes(b'encrypted fixture, not a real credential')
    getty = root / 'etc/systemd/system/getty@tty1.service.d'
    getty.mkdir(parents=True)
    auto = getty / 'autologin.conf'
    auto.write_text('[Service]\nExecStart=-/sbin/agetty --autologin fixture tty1\n')
    saved_auto = auto.read_bytes()
    def apply(*args, ok=True):
        result = subprocess.run(['bash', str(helper), '--root', str(root), *args], capture_output=True, text=True)
        assert (result.returncode == 0) == ok, result.stdout + result.stderr
    apply('--integrate')
    first = {name: (pam / name).read_bytes() for name in originals}
    for _ in range(2):
        apply('--integrate')
        assert {name: (pam / name).read_bytes() for name in originals} == first
    assert auto.read_bytes() == saved_auto
    backup = root / 'etc/spinelos/login-backup'
    assert backup.stat().st_mode & 0o777 == 0o700
    for name in originals:
        assert (backup / name).read_text() == originals[name]
        assert (pam / name).read_text().startswith(originals[name])
    assert (pam / 'login').read_text().count('auth       optional     pam_gnome_keyring.so\n') == 1
    assert (pam / 'login').read_text().count('session    optional     pam_gnome_keyring.so auto_start\n') == 1
    assert (pam / 'greetd').read_text().count('auth       optional     pam_gnome_keyring.so\n') == 1
    assert (pam / 'greetd').read_text().count('session    optional     pam_gnome_keyring.so auto_start\n') == 1
    assert (pam / 'passwd').read_text().count('password   optional     pam_gnome_keyring.so use_authtok\n') == 1
    apply('--password-login')
    assert not auto.exists() and (backup / 'autologin.conf').read_bytes() == saved_auto
    assert 'ExecStart' not in (getty / 'session-class.conf').read_text()
    if shutil.which('systemctl'):
        dm_link = root / 'etc/systemd/system/display-manager.service'
        assert dm_link.is_symlink() or dm_link.exists(), 'greetd.service (display-manager.service) was not enabled by --password-login'
        default_tgt = root / 'etc/systemd/system/default.target'
        assert default_tgt.is_symlink() and 'graphical.target' in os.readlink(default_tgt), 'default.target was not set to graphical.target'
    apply('--integrate')
    assert not auto.exists(), 'upgrade silently re-enabled autologin'
    assert key.read_bytes() == b'encrypted fixture, not a real credential'
    # Respect custom PAM rules on greetd as well as login during --integrate.
    assert '# custom administrator rule' in (pam / 'greetd').read_text()
    # Respect independently managed rules without duplicate authentication phases.
    (pam / 'login').write_text(originals['login'] + 'auth optional pam_gnome_keyring.so only_if=login\n')
    apply('--integrate')
    assert (pam / 'login').read_text().count('auth optional pam_gnome_keyring.so only_if=login') == 1
    assert 'auth       optional     pam_gnome_keyring.so\n' not in (pam / 'login').read_text()
    # Reject broken managed blocks before disabling autologin or changing any file.
    (pam / 'passwd').write_text('# BEGIN SpinelOS keyring\n')
    before = (pam / 'login').read_bytes()
    auto.write_bytes(saved_auto)
    apply('--password-login', ok=False)
    assert (pam / 'login').read_bytes() == before and auto.read_bytes() == saved_auto
    (pam / 'passwd').write_text(originals['passwd'])
    # Refuse symlink escapes, including symlinked parent directories.
    (pam / 'passwd').unlink()
    (pam / 'passwd').symlink_to(pam / 'login')
    apply('--password-login', ok=False)
    assert auto.exists() and (pam / 'login').read_bytes() == before
    (pam / 'passwd').unlink()
    (pam / 'passwd').write_text(originals['passwd'])
    (getty / 'other.conf').write_text('[Service]\nExecStart=-/sbin/agetty --autologin other tty1\n')
    apply('--password-login', ok=False)
    assert auto.exists()

    (getty / 'other.conf').unlink()
    saved_pam = root / 'saved-pam'
    pam.rename(saved_pam)
    with tempfile.TemporaryDirectory(prefix='spinel-outside-root-') as outside:
        external = Path(outside)
        pam.symlink_to(external, target_is_directory=True)
        apply('--integrate', ok=False)
        assert not list(external.iterdir())
        pam.unlink()
    saved_pam.rename(pam)
    # The real session fragment must invoke fixed arguments and never eval output.
    source = (a.repo / 'archiso/airootfs/usr/local/bin/start-spinel-desktop').read_text()
    fragment = source[source.index('# Finish the daemon'):source.index('# Bridge host <-> VM clipboard')]
    binaries = root / 'bin'
    binaries.mkdir()
    daemon = binaries / 'gnome-keyring-daemon'
    daemon.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$FIXTURE/daemon-args"\nprintf "touch $FIXTURE/must-not-execute\\n"\n')
    daemon.chmod(0o755)
    subprocess.run(['bash', '-c', fragment], check=True,
        env=dict(os.environ, FIXTURE=str(root), PATH=str(binaries) + ':/usr/bin:/bin'))
    assert (root / 'daemon-args').read_text().splitlines() == ['--start', '--components=pkcs11,secrets']
    assert not (root / 'must-not-execute').exists()

    # Switching back to --autologin writes getty drop-in and autostart script, and rejects unsafe usernames.
    apply('--autologin', 'root', ok=False)
    apply('--autologin', '../evil', ok=False)
    apply('--autologin', 'alice', '--password-login', ok=False)
    apply('--autologin', 'alice')
    assert auto.is_file() and '--autologin alice' in auto.read_text()
    assert not (getty / 'session-class.conf').exists()
    autostart_sh = root / 'etc/profile.d/spinel-autostart.sh'
    assert autostart_sh.is_file() and 'start-spinel-desktop' in autostart_sh.read_text() and 'alice' in autostart_sh.read_text()

html = (a.repo / 'desktop/ui/index.html').read_text()
assert 'id="inst-autologin" checked' not in html
assert 'id="sw-perms-autologin"' in html
assert 'id="sw-perms-sshd"' in html
assert '图形登录' in html
assert 'greetd' in html
assert 'AUTOLOGIN="false"' in (a.repo / 'archiso/airootfs/usr/local/bin/spinel-install').read_text()
assert 'std::string autologin = "false";' in (a.repo / 'desktop/src/installer.cpp').read_text()
print('PASS PAM preservation/idempotence, backups, login-mode selection, autologin toggle, invalid policies and credential preservation')
