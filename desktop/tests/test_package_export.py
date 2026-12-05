#!/usr/bin/env python3
"""Exercise the real export/repair shell with private package-manager substitutes."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--helper', type=Path, required=True)
args = parser.parse_args()
HELPER = args.helper.resolve()

FAKE = '''#!/usr/bin/python3
import json, os, pathlib, subprocess, sys
root = pathlib.Path(os.environ['FIXTURE'])
name = pathlib.Path(sys.argv[0]).name
with (root/'calls').open('a') as log:
    log.write(json.dumps([name, *sys.argv[1:]])+'\\n')
if name == 'podman':
    sys.exit(1 if (root/'missing').exists() else 0)
if name == 'distrobox':
    cmd = sys.argv[sys.argv.index('--')+1:]
    sys.exit(subprocess.run(cmd, input=sys.stdin.read(), text=True).returncode)
if name == 'dpkg-query':
    print('not installed' if (root/'not-installed').exists() else 'install ok installed')
    sys.exit(0)
if name in ('dpkg', 'rpm'):
    print((root/'owned').read_text(), end='')
    sys.exit(0)
if name == 'distrobox-export':
    source = pathlib.Path(sys.argv[2])
    owned = (root/'owned').read_text().splitlines()
    if sys.argv[1] != '--app' or not source.is_absolute() or str(source) not in owned:
        sys.exit(9)
    if (root/'fail').exists() or source.stem == 'broken':
        sys.exit(8)
    if not (root/'no-host-entry').exists():
        destination = pathlib.Path(os.environ['XDG_DATA_HOME'])/'applications'/('spinel-'+os.environ['DISTRO']+'-'+source.name)
        destination.write_text(source.read_text())
    sys.exit(0)
sys.exit(0)
'''

class PackageExportTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.env = dict(os.environ, FIXTURE=str(self.root), DISTRO='ubuntu',
                        HOME=str(self.root/'home'), XDG_DATA_HOME=str(self.root/'data'),
                        XDG_CACHE_HOME=str(self.root/'cache'), PATH=str(self.root/'bin')+':/usr/bin:/bin')
        for directory in ('home', 'bin', 'data/applications', 'data/spinelos/linux-pkgs', 'container/share/applications'):
            (self.root/directory).mkdir(parents=True, exist_ok=True)
        for name in ('podman', 'distrobox', 'dpkg-query', 'dpkg', 'rpm', 'distrobox-export', 'update-desktop-database'):
            path = self.root/'bin'/name
            path.write_text(FAKE)
            path.chmod(0o755)
        self.desktop = self.entry('org.vendor.App')
        self.entry('unrelated')  # Physically present, but not owned by this package.
        self.own(self.desktop)
        self.meta = self.record()

    def entry(self, stem, extra=''):
        path = self.root/'container/share/applications'/(stem+'.desktop')
        path.write_text('[Desktop Entry]\nType=Application\nName=Friendly Name\nExec=different-command %U\n'+extra)
        return path

    def own(self, *entries):
        (self.root/'owned').write_text(''.join(str(p)+'\n' for p in entries))

    def record(self, distro='ubuntu', desktops=''):
        path = self.root/'data/spinelos/linux-pkgs'/(distro+'--fixture.meta')
        path.write_text(f'distro={distro}\npkg=fixture\ndesktops={desktops}\nsource=original.deb\ninstalled_at=2026-01-02 03:04:05\n')
        return path

    def repair(self, ok=True, distro='ubuntu', package='fixture'):
        result = subprocess.run(['bash', '-c', 'source "$1"; check_runtime_deps() { :; }; cmd_export "$2" "$3"',
                                 'test', str(HELPER), distro, package], env=self.env, text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode == 0, ok, result.stdout+result.stderr)
        return result

    def calls(self, name):
        path = self.root/'calls'
        return [c for c in map(json.loads, path.read_text().splitlines()) if c[0] == name] if path.exists() else []

    def test_full_filename_export_is_idempotent_and_preserves_install_facts(self):
        self.repair()
        self.repair()
        self.assertEqual(self.calls('distrobox-export'), [['distrobox-export', '--app', str(self.desktop)]]*2)
        metadata = self.meta.read_text()
        self.assertIn('desktops=org.vendor.App\n', metadata)
        self.assertIn('source=original.deb\n', metadata)
        self.assertIn('installed_at=2026-01-02 03:04:05\n', metadata)
        self.assertEqual(len(list((self.root/'data/applications').iterdir())), 1)

    def test_rpm_uses_same_exact_path_export(self):
        self.env['DISTRO'] = 'fedora'
        record = self.record('fedora')
        self.repair(distro='fedora')
        self.assertEqual(self.calls('rpm'), [['rpm', '-ql', 'fixture']])
        self.assertIn('desktops=org.vendor.App\n', record.read_text())
        self.assertTrue((self.root/'data/applications/spinel-fedora-org.vendor.App.desktop').exists())
        self.assertIn('desktops=\n', self.meta.read_text())

    def test_hidden_and_dependency_entries_are_not_exported(self):
        hidden = self.entry('hidden', 'Hidden=true\n')
        no_display = self.entry('helper', 'NoDisplay=true\n')
        self.own(hidden, no_display, self.desktop)
        self.repair()
        self.assertEqual(self.calls('distrobox-export'), [['distrobox-export', '--app', str(self.desktop)]])

    def test_partial_success_preserves_previous_entry_ownership(self):
        broken = self.entry('broken')
        self.own(self.desktop, broken)
        self.record(desktops='old-entry')
        result = self.repair()
        self.assertIn('[WARN]', result.stderr)
        self.assertIn('desktops=old-entry,org.vendor.App\n', self.meta.read_text())

    def test_failures_keep_registry_unchanged(self):
        before = self.meta.read_bytes()
        for flag in ('fail', 'no-host-entry', 'not-installed'):
            with self.subTest(flag=flag):
                (self.root/flag).touch()
                self.repair(ok=False)
                self.assertEqual(self.meta.read_bytes(), before)
                (self.root/flag).unlink()
        self.own()
        self.repair(ok=False)
        self.assertEqual(self.meta.read_bytes(), before)

    def test_missing_container_does_not_create_or_enter(self):
        (self.root/'missing').touch()
        self.repair(ok=False)
        self.assertEqual(self.calls('distrobox'), [])
        self.assertEqual(self.calls('podman'), [['podman', 'container', 'exists', 'spinel-ubuntu']])

    def test_invalid_target_and_corrupt_metadata_do_not_enter_container(self):
        for package in ('--all', '../../file', 'fixture;touch bad', '', 'x'*161):
            self.repair(ok=False, package=package)
        for content in ('distro=fedora\npkg=fixture\n', 'distro=ubuntu\npkg=fixture\npkg=other\n',
                        'distro=ubuntu\npkg=fixture\ndesktops=../../escape\n',
                        'distro=ubuntu\npkg=fixture\ninvalid[key]=bad\n'):
            self.meta.write_text(content)
            self.repair(ok=False)
        self.assertEqual(self.calls('distrobox'), [])
        self.assertEqual(self.calls('podman'), [])

unittest.main(argv=['package-export'])
