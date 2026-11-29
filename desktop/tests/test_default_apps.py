#!/usr/bin/env python3
"""Exercise real GIO associations and .desktop launches on private XDG trees."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument('--probe', type=Path, required=True)
p.add_argument('--repo', type=Path, required=True)
a = p.parse_args()
probe = a.probe.resolve()
repo = a.repo.resolve()
with tempfile.TemporaryDirectory(prefix='spinel-default-apps-') as temporary:
    root = Path(temporary)
    data, config, system = root / 'data', root / 'config', root / 'system'
    apps = data / 'applications'
    for directory in (apps, config, system / 'applications', root / 'runtime'):
        directory.mkdir(parents=True, exist_ok=True)
    # Build the actual distribution MIME rules in a private database. A plain
    # text BAT must be distinguished from ordinary documents outside Spinel Files.
    packages = system / 'mime/packages'
    packages.mkdir(parents=True)
    for source in Path('/usr/share/mime/packages').iterdir():
        # The host may already have Spinel's rules installed. Never copy
        # through that symlink and try to overwrite the real system file.
        if source.name == 'spinel-windows.xml':
            continue
        (packages / source.name).symlink_to(source)
    shutil.copy2(repo / 'archiso/airootfs/usr/share/mime/packages/spinel-windows.xml', packages)
    subprocess.run(['update-mime-database', str(system / 'mime')], check=True, capture_output=True)
    log = root / 'launch.jsonl'
    logger = root / 'logger with spaces.py'
    logger.write_text('import json,os,sys\nwith open(os.environ["DEFAULT_TEST_LOG"],"a") as f: f.write(json.dumps({"args":sys.argv[1:],"cwd":os.getcwd()})+"\\n")\n')
    env = dict(os.environ, HOME=str(root), XDG_CONFIG_HOME=str(config), XDG_CONFIG_DIRS=str(system),
        XDG_DATA_HOME=str(data), XDG_DATA_DIRS=str(system), XDG_CURRENT_DESKTOP='SpinelOS:GNOME',
        XDG_RUNTIME_DIR=str(root / 'runtime'), GIO_USE_VFS='local', GSETTINGS_BACKEND='memory',
        DBUS_SESSION_BUS_ADDRESS='unix:path=/dev/null', DEFAULT_TEST_LOG=str(log), LC_ALL='C')
    env.pop('DISPLAY', None); env.pop('WAYLAND_DISPLAY', None)
    def call(*args, ok=True):
        result = subprocess.run([str(probe), *args], env=env, capture_output=True, text=True, timeout=8)
        assert (result.returncode == 0) == ok, result
        return result.stdout.splitlines()
    def quote(value):
        return '"' + str(value).replace('\\', '\\\\').replace('"', '\\"') + '"'
    mime_cache = {}
    def desktop(name, mime, tag=None, hidden=False):
        (apps / name).write_text('[Desktop Entry]\nType=Application\nName=' + name + '\nExec=' +
            quote(sys.executable) + ' ' + quote(logger) + ' ' + (tag or name) + ' %U\nPath=' + str(root) +
            '\nMimeType=' + mime + ';\n' + ('Hidden=true\n' if hidden else ''))
        if not hidden:
            for content_type in mime.split(';'):
                mime_cache.setdefault(content_type, []).append(name)
    browser_types = 'x-scheme-handler/http;x-scheme-handler/https;text/html'
    desktop('google-chrome.desktop', browser_types)
    desktop('firefox.desktop', browser_types)
    desktop('editor.desktop', 'text/plain;text/markdown')
    desktop('pdf.desktop', 'application/pdf')
    desktop('files.desktop', 'inode/directory')
    desktop('org.spinelos.WineOpen.desktop', 'application/x-bat;application/x-msi;application/x-ms-shortcut')
    desktop('hidden.desktop', browser_types, hidden=True)
    # Include the standard MIME cache published by desktop-file-utils hooks,
    # without requiring a package-management tool in the test environment.
    (apps / 'mimeinfo.cache').write_text('[MIME Cache]\n' + ''.join(
        key + '=' + ';'.join(value) + ';\n' for key, value in mime_cache.items()))
    # System defaults are ordinary fallbacks; selecting a user default never rewrites them.
    stock = (repo / 'archiso/airootfs/usr/share/applications/mimeapps.list').read_text()
    (system / 'mimeapps.list').write_bytes((repo / 'archiso/airootfs/etc/xdg/mimeapps.list').read_bytes())
    stock_file = system / 'applications/mimeapps.list'
    stock_file.write_text(stock)
    assert call('get', 'browser')[0] == 'google-chrome.desktop'
    # New distribution fallbacks must also stay below deprecated user-data
    # associations, not only modern XDG_CONFIG_HOME preferences.
    legacy = apps / 'mimeapps.list'
    legacy.write_text('[Default Applications]\nx-scheme-handler/http=firefox.desktop;\nx-scheme-handler/https=firefox.desktop;\n')
    assert call('get', 'browser')[0] == 'firefox.desktop'
    stock_file.write_text(stock)
    assert call('get', 'browser')[0] == 'firefox.desktop'
    legacy.unlink()
    assert 'hidden.desktop' not in call('get', 'browser')
    call('set', 'browser', 'firefox.desktop')
    assert call('get', 'browser')[:2] == ['firefox.desktop', '0']
    # An independently selected HTML editor must not be overwritten by the role.
    subprocess.run(['gio', 'mime', 'text/html', 'editor.desktop'], env=env, check=True, capture_output=True)
    call('set', 'browser', 'firefox.desktop')
    assert call('get', 'html')[0] == 'editor.desktop'
    settings = config / 'mimeapps.list'
    saved = settings.read_bytes()
    assert b'firefox.desktop' in saved and stock_file.read_text() == stock
    for role, app in [('bogus', 'firefox.desktop'), ('browser', '../firefox.desktop'),
                      ('browser', 'missing.desktop'), ('pdf', 'editor.desktop'), ('browser', 'hidden.desktop')]:
        call('set', role, app, ok=False)
        assert settings.read_bytes() == saved
    def launched(*args):
        before = len(log.read_text().splitlines()) if log.exists() else 0
        call(*args)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            rows = log.read_text().splitlines() if log.exists() else []
            if len(rows) > before: return json.loads(rows[-1])
            time.sleep(.02)
        raise AssertionError('selected default was not launched')
    assert launched('browser')['args'] == ['firefox.desktop']
    url = "https://example.invalid/a?value=%22quoted%22&x=$(touch%20SHOULD_NOT_EXIST)"
    assert launched('open', url)['args'] == ['firefox.desktop', url]
    assert not (root / 'SHOULD_NOT_EXIST').exists()
    assert launched('open', 'http://example.invalid/')['args'][0] == 'firefox.desktop'
    call('set', 'text', 'editor.desktop')
    call('set', 'pdf', 'pdf.desktop')
    call('set', 'folder', 'files.desktop')
    file = root / '文档 with quotes ".txt'
    file.write_text('hello')
    assert launched('open', file.as_uri())['args'][0] == 'editor.desktop'
    for suffix, mime in [('.BAT', 'application/x-bat'), ('.cmd', 'application/x-bat'),
                         ('.msi', 'application/x-msi'), ('.LNK', 'application/x-ms-shortcut')]:
        target = root / ('启动 with spaces' + suffix)
        target.write_text('a text-only fixture\n')
        information = subprocess.check_output(['gio', 'info', '-a', 'standard::content-type', str(target)], env=env, text=True)
        assert 'standard::content-type: ' + mime in information, information
        opened = launched('open', target.as_uri())
        assert opened['args'] == ['org.spinelos.WineOpen.desktop', str(target)], (suffix, mime, opened)
    assert call('get', 'text')[0] == 'editor.desktop'
    assert launched('open', root.as_uri())['args'][0] == 'files.desktop'
    assert launched('open', root.as_uri())['cwd'] == str(root)
    call('open', 'not a URI', ok=False)
    # Interoperate with an external Linux tool, in both directions.
    gio = shutil.which('gio')
    assert gio, 'GIO CLI is required'
    assert 'firefox.desktop' in subprocess.check_output([gio, 'mime', 'x-scheme-handler/https'], env=env, text=True)
    subprocess.run([gio, 'mime', 'text/plain', 'pdf.desktop'], env=env, check=True, capture_output=True)
    assert call('get', 'text')[0] == 'pdf.desktop'
    # Desktop-specific overrides have priority. Report failure, never success
    # for a generic write that cannot take effect, and preserve the other file.
    override = config / 'gnome-mimeapps.list'
    override.write_text('[Default Applications]\ntext/plain=editor.desktop;\n')
    assert call('get', 'text')[0] == 'editor.desktop'
    override_bytes = override.read_bytes()
    call('set', 'text', 'pdf.desktop', ok=False)
    assert override.read_bytes() == override_bytes
    override.unlink()
    assert call('get', 'text')[0] == 'pdf.desktop'
    # A later system update cannot override a user's choice.
    stock_file.write_text(stock + 'text/plain=editor.desktop;\n')
    assert call('get', 'text')[0] == 'pdf.desktop'
    # A removed default falls back to the next valid registered application.
    (apps / 'firefox.desktop').unlink()
    assert call('get', 'browser')[0] == 'google-chrome.desktop'
    assert launched('browser')['args'] == ['google-chrome.desktop']
    # OTA's actual user-session restart fragment must not reassign directory defaults.
    update = (repo / 'archiso/airootfs/usr/local/bin/spinel-update').read_text()
    restart = update.split("bash -s <<'RESTART_EOF'", 1)[1].split('\nRESTART_EOF', 1)[0]
    marker = root / 'unexpected-default-reset'
    tools = root / 'bin'; tools.mkdir()
    fake_mime = tools / 'xdg-mime'
    fake_mime.write_text('#!/bin/sh\n: > "$DEFAULT_RESET_MARKER"\n'); fake_mime.chmod(0o700)
    subprocess.run(['bash', '-c', restart], env=dict(env, PATH=str(tools) + ':' + env['PATH'],
        DEFAULT_RESET_MARKER=str(marker)), capture_output=True, check=True, timeout=8)
    assert not marker.exists()
print('PASS Linux default selection, launch, quoted URI/path, external changes, uninstall fallback and OTA preservation')
