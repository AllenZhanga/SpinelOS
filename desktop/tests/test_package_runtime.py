#!/usr/bin/env python3
"""Exercise client dependency repair with private package/config fixtures."""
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
SOURCE = args.helper.resolve()
PACKAGES = ['libpipewire-0.3-0t64', 'libspa-0.2-modules', 'pipewire-bin']

FAKE = '''#!/usr/bin/python3
import json, os, pathlib, subprocess, sys
root = pathlib.Path(os.environ['FIXTURE'])
name = pathlib.Path(sys.argv[0]).name
args = sys.argv[1:]
with (root/'calls').open('a') as log:
    log.write(json.dumps([name, *args])+'\\n')
if name == 'podman':
    sys.exit(1 if (root/'missing-container').exists() else 0)
if name == 'distrobox':
    sys.exit(subprocess.run(args[args.index('--')+1:], input=sys.stdin.read(), text=True).returncode)
if name == 'dpkg-query':
    print('install ok installed' if (root/'installed').exists() else 'unknown ok not-installed')
    sys.exit(0)
if name == 'sudo':
    # Preserve argv as argv; no shell evaluation of proxy settings.
    args = args[1:]
    if args[0].startswith('DEBIAN_FRONTEND='):
        args = args[1:]
    sys.exit(subprocess.run(args).returncode)
if name == 'apt-get':
    verb = 'update' if 'update' in args else 'install'
    if (root/('fail-'+verb)).exists():
        sys.exit(17)
    if verb == 'install':
        (root/'installed').touch()
        if not (root/'omit-config').exists():
            for filename in ('client.conf', 'client-rt.conf'):
                (root/'config'/filename).write_text('context.properties = {}\\n')
    sys.exit(0)
'''


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        for directory in ('bin', 'config', 'home'):
            (self.root/directory).mkdir()
        self.helper = self.root/'spinel-pkg'
        # Redirect fixed system config paths in the test copy only; production
        # does not accept an override that could bypass dependency validation.
        self.helper.write_text(SOURCE.read_text().replace('/usr/share/pipewire/', str(self.root/'config')+'/'))
        for name in ('podman', 'distrobox', 'dpkg-query', 'sudo', 'apt-get'):
            path = self.root/'bin'/name
            path.write_text(FAKE)
            path.chmod(0o755)
        self.env = dict(os.environ, FIXTURE=str(self.root), HOME=str(self.root/'home'),
                        PATH=str(self.root/'bin')+':/usr/bin:/bin',
                        http_proxy='http://proxy.invalid:7890', https_proxy='http://proxy.invalid:7890')

    def run_repair(self, ok=True, target='ubuntu'):
        result = subprocess.run(['bash', '-c', 'source "$1"; check_runtime_deps() { :; }; cmd_repair "$2"',
                                 'fixture', str(self.helper), target], env=self.env, text=True,
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode == 0, ok, result.stdout+result.stderr)
        return result

    def calls(self, name):
        path = self.root/'calls'
        return [c for c in map(json.loads, path.read_text().splitlines()) if c[0] == name] if path.exists() else []

    def test_installs_client_packages_and_repeated_repair_is_offline(self):
        self.run_repair()
        installs = [c for c in self.calls('apt-get') if 'install' in c]
        self.assertEqual(len(installs), 1)
        self.assertEqual(installs[0][-3:], PACKAGES)
        self.assertIn('--no-install-recommends', installs[0])
        self.assertIn('Acquire::http::Proxy=http://proxy.invalid:7890', installs[0])
        before = self.calls('apt-get')
        self.run_repair()
        self.assertEqual(self.calls('apt-get'), before)

    def test_missing_config_is_reinstalled_even_when_packages_are_installed(self):
        (self.root/'installed').touch()
        self.run_repair()
        self.assertIn('--reinstall', self.calls('apt-get')[-1])
        self.assertTrue((self.root/'config/client.conf').is_file())

    def test_update_install_and_postcondition_failures_are_visible(self):
        for flag in ('fail-update', 'fail-install', 'omit-config'):
            with self.subTest(flag=flag):
                (self.root/flag).touch()
                reply = self.run_repair(ok=False)
                self.assertNotIn('依赖已就绪', reply.stdout)
                (self.root/flag).unlink()

    def test_missing_container_and_invalid_target_do_not_install_or_create(self):
        self.run_repair(ok=False, target='../../unsafe')
        self.assertEqual(self.calls('podman'), [])
        (self.root/'missing-container').touch()
        self.run_repair(ok=False)
        self.assertEqual(self.calls('distrobox'), [])
        self.assertEqual(self.calls('apt-get'), [])
        self.assertEqual(self.calls('podman'), [['podman', 'container', 'exists', 'spinel-ubuntu']])


unittest.main(argv=['package-runtime'])
