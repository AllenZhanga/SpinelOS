#!/usr/bin/env python3
"""Authenticate a disposable Docker account against the real optional PAM rules."""
import argparse
import ctypes as C
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument('--repo', required=True, type=Path)
args = p.parse_args()
if os.geteuid() != 0 or not Path('/.dockerenv').exists():
    print('SKIP: real PAM test requires a disposable root Docker container')
    raise SystemExit(77)
if not shutil.which('gnome-keyring-daemon'):
    print('SKIP: gnome-keyring test dependency is not installed')
    raise SystemExit(77)

class Message(C.Structure):
    _fields_ = [('style', C.c_int), ('text', C.c_char_p)]
class Response(C.Structure):
    _fields_ = [('text', C.c_void_p), ('code', C.c_int)]
Callback = C.CFUNCTYPE(C.c_int, C.c_int, C.POINTER(C.POINTER(Message)),
                       C.POINTER(C.POINTER(Response)), C.c_void_p)
class Conversation(C.Structure):
    _fields_ = [('callback', Callback), ('data', C.c_void_p)]
libc = C.CDLL(None)
libc.calloc.argtypes = [C.c_size_t, C.c_size_t]
libc.calloc.restype = C.c_void_p
libc.strdup.argtypes = [C.c_char_p]
libc.strdup.restype = C.c_void_p
pam = C.CDLL('libpam.so.0')
pam.pam_start_confdir.argtypes = [C.c_char_p, C.c_char_p, C.POINTER(Conversation), C.c_char_p, C.POINTER(C.c_void_p)]
pam.pam_putenv.argtypes = [C.c_void_p, C.c_char_p]
pam.pam_getenv.argtypes = [C.c_void_p, C.c_char_p]
pam.pam_getenv.restype = C.c_char_p
for name in ('pam_authenticate', 'pam_acct_mgmt', 'pam_open_session', 'pam_close_session', 'pam_end'):
    getattr(pam, name).argtypes = [C.c_void_p, C.c_int]

with tempfile.TemporaryDirectory(prefix='spinel-real-pam-') as directory:
    root = Path(directory)
    username = 'spnpam' + str(os.getpid())
    password = 'disposable-test-password'
    # Account mutation is confined to this disposable container's account DB.
    subprocess.run(['useradd', '-r', '-M', '-d', str(root / 'home'), '-s', '/bin/sh', username], check=True)
    uid = pwd.getpwnam(username).pw_uid
    gid = pwd.getpwnam(username).pw_gid
    bus = None
    try:
        subprocess.run(['chpasswd'], input=username + ':' + password + '\n', text=True, check=True)
        os.chown(root, uid, gid)
        for name in ('home', 'runtime'):
            (root / name).mkdir(mode=0o700)
            os.chown(root / name, uid, gid)
        config = root / 'pam'
        shutil.copytree('/etc/pam.d', config)
        for name in ('login', 'passwd', 'greetd'):
            shutil.copyfile(args.repo / 'archiso/airootfs/etc/pam.d' / name, config / name)
        bus_config = root / 'bus.conf'
        bus_config.write_text('<busconfig><type>session</type><auth>EXTERNAL</auth><listen>unix:tmpdir='
            + str(root / 'runtime') + '</listen><policy context="default"><allow user="*"/><allow own="*"/>'
            '<allow send_destination="*"/><allow receive_sender="*"/></policy></busconfig>')
        bus = subprocess.Popen(['dbus-daemon', '--nofork', '--config-file=' + str(bus_config), '--print-address=1'],
                               stdout=subprocess.PIPE, text=True)
        address = bus.stdout.readline().strip()
        assert address.startswith('unix:'), 'private session bus failed'
        env = dict(os.environ, HOME=str(root / 'home'), XDG_RUNTIME_DIR=str(root / 'runtime'),
                   DBUS_SESSION_BUS_ADDRESS=address)

        def authenticate(secret, expected_locked=None, service=b'login'):
            @Callback
            def converse(count, messages, responses, _):
                data = C.cast(libc.calloc(count, C.sizeof(Response)), C.POINTER(Response))
                for i in range(count):
                    style = messages[i].contents.style
                    if style in (1, 2):
                        data[i].text = libc.strdup((secret if style == 1 else username).encode())
                    elif style not in (3, 4):
                        return 19  # PAM_CONV_ERR
                responses[0] = data
                return 0
            conversation = Conversation(converse, None)
            handle = C.c_void_p()
            assert pam.pam_start_confdir(service, username.encode(), C.byref(conversation),
                                         str(config).encode(), C.byref(handle)) == 0
            opened = False
            try:
                for key in ('HOME', 'XDG_RUNTIME_DIR', 'DBUS_SESSION_BUS_ADDRESS'):
                    assert pam.pam_putenv(handle, (key + '=' + env[key]).encode()) == 0
                code = pam.pam_authenticate(handle, 0)
                if expected_locked is None:
                    assert code != 0, 'wrong account password was accepted'
                    return
                assert code == 0, 'optional keyring module broke account authentication: ' + str(code)
                assert pam.pam_acct_mgmt(handle, 0) == 0
                code = pam.pam_open_session(handle, 0)
                assert code == 0, 'session open failed: ' + str(code)
                opened = True
                control = pam.pam_getenv(handle, b'GNOME_KEYRING_CONTROL')
                session_env = dict(env)
                if control:
                    session_env['GNOME_KEYRING_CONTROL'] = control.decode()
                command = ['runuser', '-u', username, '--', 'env']
                command += [key + '=' + value for key, value in session_env.items()
                            if key in ('HOME', 'XDG_RUNTIME_DIR', 'DBUS_SESSION_BUS_ADDRESS', 'GNOME_KEYRING_CONTROL')]
                subprocess.run(command + ['gnome-keyring-daemon', '--start', '--components=pkcs11,secrets'],
                               check=True, timeout=5, capture_output=True)
                result = None
                for _ in range(50):
                    result = subprocess.run(command + ['busctl', '--address=' + address, 'get-property',
                        'org.freedesktop.secrets', '/org/freedesktop/secrets/collection/login',
                        'org.freedesktop.Secret.Collection', 'Locked'],
                        capture_output=True, text=True, timeout=2)
                    if result.returncode == 0:
                        break
                    time.sleep(.05)
                assert result.returncode == 0, result.stderr
                assert result.stdout.strip() == ('b true' if expected_locked else 'b false'), result.stdout
            finally:
                if opened:
                    pam.pam_close_session(handle, 0)
                pam.pam_end(handle, 0)

        authenticate('wrong-fixture-password', service=b'greetd')
        authenticate(password, expected_locked=False, service=b'greetd')
        assert (root / 'home/.local/share/keyrings/login.keyring').is_file()
        subprocess.run(['pkill', '-TERM', '-u', str(uid)], check=False)
        time.sleep(.2)
        authenticate(password, expected_locked=False, service=b'login')
        # A root password reset lacks the old keyring password. Authentication
        # must still work while the old encrypted keyring remains locked.
        subprocess.run(['pkill', '-TERM', '-u', str(uid)], check=False)
        time.sleep(.2)
        new_password = 'changed-account-test-password'
        subprocess.run(['chpasswd'], input=username + ':' + new_password + '\n', text=True, check=True)
        authenticate(new_password, expected_locked=True, service=b'greetd')
        print('PASS real PAM (greetd + login): wrong password rejected; login keyring unlocked; mismatch permits login without erasing credentials')
    finally:
        subprocess.run(['pkill', '-KILL', '-u', str(uid)], check=False)
        if bus:
            bus.terminate()
            bus.wait(timeout=5)
        subprocess.run(['userdel', '--force', username], check=True)
