#!/usr/bin/env python3
"""Run real uninstall functions with command substitutes, never real containers."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

p=argparse.ArgumentParser()
p.add_argument('--helper',required=True,type=Path)
args=p.parse_args()
class Uninstall(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(prefix='spinel-uninstall-')
        self.root=Path(self.temp.name)
        for name in ('bin','home','data/spinelos/linux-pkgs','data/applications'):
            (self.root/name).mkdir(parents=True)
        self.meta=self.root/'data/spinelos/linux-pkgs/ubuntu--fixture.meta'
        self.meta.write_text('distro=ubuntu\npkg=fixture\ndesktops=fixture,fixture-settings\n')
        for name in ('spinel-ubuntu-fixture.desktop','spinel-ubuntu-fixture-settings.desktop','fixture.desktop','unrelated.desktop'):
            (self.root/'data/applications'/name).write_text('launcher')
        (self.root/'home/personal-data').write_text('preserve')
        for name in ('podman','distrobox','update-desktop-database'):
            path=self.root/'bin'/name
            path.write_text('''#!/usr/bin/python3
import json,os,sys
from pathlib import Path
root=Path(os.environ['FIXTURE'])
with (root/'calls').open('a') as f:f.write(json.dumps(sys.argv)+'\\n')
if Path(sys.argv[0]).name=='podman':sys.exit(1 if (root/'missing').exists() else 0)
if Path(sys.argv[0]).name=='distrobox':
    assert sys.argv[1:4]==['enter','--yes','--no-tty']
    if sys.argv[4]=='spinel-ubuntu':
        assert sys.argv[5:]==['--','sudo','DEBIAN_FRONTEND=noninteractive','dpkg','--remove','--','fixture']
    else:
        assert sys.argv[4]=='spinel-fedora'
        assert sys.argv[5:]==['--','sudo','rpm','--erase','--','fixture']
    sys.exit(7 if (root/'fail').exists() else 0)
''')
            path.chmod(0o755)
    def tearDown(self):self.temp.cleanup()
    def run_uninstall(self,pkg='fixture',ok=True,distro='ubuntu'):
        env=dict(os.environ,HOME=str(self.root/'home'),XDG_DATA_HOME=str(self.root/'data'),
                 PATH=str(self.root/'bin')+':/usr/bin:/bin',FIXTURE=str(self.root))
        result=subprocess.run(['bash','-c','source "$1"; check_runtime_deps() { :; }; cmd_uninstall "$3" "$2"',
            '--',str(args.helper.resolve()),pkg,distro],env=env,capture_output=True,text=True)
        self.assertEqual(result.returncode==0,ok,result.stdout+result.stderr)
    def test_success_keeps_data_and_unrelated_launchers(self):
        self.run_uninstall()
        self.assertFalse(self.meta.exists())
        self.assertFalse((self.root/'data/applications/spinel-ubuntu-fixture.desktop').exists())
        self.assertTrue((self.root/'data/applications/fixture.desktop').exists())
        self.assertEqual((self.root/'home/personal-data').read_text(),'preserve')
    def test_fedora_removes_only_its_own_exports(self):
        record=self.root/'data/spinelos/linux-pkgs/fedora--fixture.meta'
        record.write_text('distro=fedora\npkg=fixture\ndesktops=fixture\n')
        exported=self.root/'data/applications/spinel-fedora-fixture.desktop'
        exported.write_text('launcher')
        self.run_uninstall(distro='fedora')
        self.assertFalse(record.exists())
        self.assertFalse(exported.exists())
        self.assertTrue(self.meta.exists())
        self.assertTrue((self.root/'data/applications/spinel-ubuntu-fixture.desktop').exists())
    def test_failed_remove_keeps_registry_and_every_launcher(self):
        (self.root/'fail').touch()
        self.run_uninstall(ok=False)
        self.assertTrue(self.meta.exists())
        self.assertEqual(len(list((self.root/'data/applications').iterdir())),4)
        self.assertNotIn('distrobox-export',(self.root/'calls').read_text())
    def test_missing_container_is_not_success(self):
        (self.root/'missing').touch()
        self.run_uninstall(ok=False)
        self.assertTrue(self.meta.exists())
        self.assertTrue((self.root/'data/applications/spinel-ubuntu-fixture.desktop').exists())
    def test_invalid_targets_never_call_a_package_manager(self):
        for pkg in ('--all','../../file','fixture;touch bad','', 'x'*161):
            self.run_uninstall(pkg,ok=False)
        self.assertFalse((self.root/'calls').exists())
    def test_corrupt_registry_is_not_trusted(self):
        self.meta.write_text('distro=fedora\npkg=fixture\ndesktops=fixture\n')
        self.run_uninstall(ok=False)
        self.meta.write_text('distro=ubuntu\npkg=fixture\ndesktops=../../unrelated\n')
        self.run_uninstall(ok=False)
        self.assertFalse((self.root/'calls').exists())
unittest.main(argv=['package-uninstall'])
