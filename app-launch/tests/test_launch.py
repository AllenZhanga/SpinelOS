#!/usr/bin/env python3
"""Private profiles/processes only: independent adapters and packaging."""
import importlib.util
import json
import os
from pathlib import Path
import resource
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'src/spinel-app-launch.py'
spec = importlib.util.spec_from_file_location('launch_adapter', SCRIPT)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def no_core():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def under_rosetta():
    if Path('/run/rosetta/rosetta').exists():
        return True
    for probe in ('/proc/1/exe', '/proc/self/exe'):
        try:
            exe = os.readlink(probe)
            if Path(exe).name == 'rosetta' or exe.startswith('/run/rosetta/'):
                return True
        except OSError:
            pass
    return False


class LaunchTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='spinel-app-launch-')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.env = dict(os.environ, HOME=str(self.root), XDG_CONFIG_HOME=str(self.root / 'config'))
        self.environment = patch.dict(os.environ, self.env)
        self.environment.start(); self.addCleanup(self.environment.stop)
        self.value = {'schema': 1, 'executables': ['fixture-launcher'], 'arguments': [],
            'profile': 'FixtureProfile', 'instance_executable': 'fixture-app', 'handoff_exit_codes': [34]}
        self.policies = self.root / 'share/spinel-app-launch/adapters'; self.policies.mkdir(parents=True)
        self.policy = self.policies / 'fixture.json'; self.policy.write_text(json.dumps(self.value))
        self.runner = self.root / 'bin/spinel-app-launch'; self.runner.parent.mkdir()
        shutil.copyfile(SCRIPT, self.runner); self.runner.chmod(0o755)
        self.profile = self.root / 'config/FixtureProfile'; self.profile.mkdir(parents=True)
        executable = self.root / 'fixture-app'; shutil.copyfile('/bin/sleep', executable); executable.chmod(0o700)
        self.worker = subprocess.Popen([str(executable), '30'], start_new_session=True)
        self.addCleanup(self.stop_worker)
        deadline = time.monotonic() + 3
        expected_cmd = str(executable).encode() + b'\x00'
        while time.monotonic() < deadline:
            try:
                proc = Path('/proc') / str(self.worker.pid)
                if under_rosetta():
                    if (proc / 'cmdline').read_bytes().startswith(expected_cmd):
                        break
                elif Path(os.readlink(proc / 'exe')) == executable:
                    break
            except OSError: pass
            time.sleep(.005)
        else: self.fail('fixture process did not exec')
        (self.profile / 'SingletonLock').symlink_to(socket.gethostname() + '-' + str(self.worker.pid))
        (self.profile / 'SingletonCookie').symlink_to('fixture-cookie')
        self.command = self.root / 'fixture-launcher'
        self.script('exit 34')

    def stop_worker(self):
        if self.worker.poll() is None: self.worker.terminate()
        self.worker.wait(timeout=3)

    def script(self, body):
        self.command.write_text('#!/bin/sh\n' + body + '\n'); self.command.chmod(0o700)

    def run_command(self, command=None, mode='--auto'):
        return subprocess.run([str(self.runner), mode, '--'] + (command or [str(self.command)]),
            env=self.env, capture_output=True, text=True, timeout=4, preexec_fn=no_core)

    def test_scoped_handoff_and_other_exit_codes(self):
        if under_rosetta():
            self.skipTest('Rosetta user-mode emulation masks /proc/<pid>/exe')
        reply = self.run_command(); self.assertEqual(reply.returncode, 0, reply.stderr)
        self.assertIn('handoff', reply.stderr)
        self.script('exit 42'); self.assertEqual(self.run_command().returncode, 42)
        self.script('exit 0'); self.assertEqual(self.run_command().returncode, 0)

    def test_cold_start_stale_lock_and_replaced_cookie_are_not_success(self):
        if under_rosetta():
            self.skipTest('Rosetta user-mode emulation masks /proc/<pid>/exe')
        (self.profile / 'SingletonCookie').unlink()
        self.assertEqual(self.run_command().returncode, 34)
        (self.profile / 'SingletonCookie').symlink_to('before')
        self.script('rm "$XDG_CONFIG_HOME/FixtureProfile/SingletonCookie"\nln -s after "$XDG_CONFIG_HOME/FixtureProfile/SingletonCookie"\nexit 34')
        self.assertEqual(self.run_command().returncode, 34)
        self.stop_worker(); self.assertEqual(self.run_command().returncode, 34)

    def test_exited_instance_is_not_success(self):
        if under_rosetta():
            self.skipTest('Rosetta user-mode emulation masks /proc/<pid>/exe')
        self.script('kill -TERM ' + str(self.worker.pid) + '\nexit 34')
        self.assertEqual(self.run_command().returncode, 34)

    def test_generic_exit_34_and_argv_are_untouched(self):
        self.assertEqual(self.run_command(['/bin/sh', '-c', 'exit 34']).returncode, 34)
        values = ['a b', ';touch ignored', '$(false)', '"quoted"', 'line\nbreak']
        reply = self.run_command([sys.executable, '-c', 'import json,sys;print(json.dumps(sys.argv[1:]))'] + values)
        self.assertEqual(json.loads(reply.stdout), values)
        self.assertEqual(reply.returncode, 0)

    def test_missing_executable(self):
        self.assertEqual(self.run_command([str(self.root / 'missing')]).returncode, 127)

    def test_environment_cleanup_on_cold_start_and_uri_without_hiding_failure(self):
        self.value['environment_unset'] = ['GDK_BACKEND', 'GTK_IM_MODULE']
        self.policy.write_text(json.dumps(self.value))
        self.env.update(GDK_BACKEND='wayland', GTK_IM_MODULE='wayland')
        (self.profile / 'SingletonCookie').unlink()  # No handoff evidence.
        self.script('test -z "${GDK_BACKEND+x}" && test -z "${GTK_IM_MODULE+x}" || exit 99\nprintf "%s" "$1"\nexit 34')
        uri = 'fixture://join?text=a b;$(false)'
        reply = self.run_command([str(self.command), uri])
        self.assertEqual(reply.returncode, 34)
        self.assertEqual(reply.stdout, uri)
        # A policy must not alter the environment of an unrelated application.
        reply = self.run_command(['/bin/sh', '-c', 'printf "%s" "$GTK_IM_MODULE"'])
        self.assertEqual(reply.stdout, 'wayland')

    def test_cleanup_runs_inside_container_after_explicit_env_assignment(self):
        self.value['environment_unset'] = ['GDK_BACKEND', 'GTK_IM_MODULE']
        self.policy.write_text(json.dumps(self.value))
        wrapper = self.root / 'bin/distrobox-enter'
        wrapper.write_text('#!/bin/sh\nwhile [ "$1" != -- ]; do shift; done\nshift\nexport GTK_IM_MODULE=container-default\nexec "$@"\n')
        wrapper.chmod(0o700)
        self.script('test -z "${GTK_IM_MODULE+x}" && test -z "${GDK_BACKEND+x}" || exit 99\nexit 34')
        command = [str(wrapper), '-n', 'fixture', '--', '/usr/bin/env',
                   'GDK_BACKEND=wayland', 'GTK_IM_MODULE=wayland', str(self.command)]
        reply = self.run_command(command)
        self.assertEqual(reply.returncode, 34 if under_rosetta() else 0, reply.stderr)
        if not under_rosetta():
            self.assertIn('handoff', reply.stderr)

    def test_unmatched_launch_replaces_the_adapter_process(self):
        process = subprocess.Popen([str(self.runner), '--auto', '--', sys.executable, '-c', 'import os;print(os.getpid())'],
            env=self.env, stdout=subprocess.PIPE, text=True)
        output, _ = process.communicate(timeout=3)
        self.assertEqual(process.returncode, 0)
        self.assertEqual(int(output), process.pid)

    def test_fatal_signals_are_not_converted_to_exit_codes(self):
        self.script('kill -SEGV $$'); self.assertEqual(self.run_command().returncode, -signal.SIGSEGV)
        self.script('kill -KILL $$'); self.assertEqual(self.run_command().returncode, -signal.SIGKILL)
        self.assertEqual(self.run_command(['/bin/sh', '-c', 'kill -SEGV $$']).returncode, -signal.SIGSEGV)

    def test_termination_is_forwarded(self):
        marker = self.root / 'pid'
        tmp_marker = self.root / 'pid.tmp'
        self.script('echo $$ > "' + str(tmp_marker) + '" && mv "' + str(tmp_marker) + '" "' + str(marker) + '"\nexec sleep 30')
        runner = subprocess.Popen([str(self.runner), '--auto', '--', str(self.command)], env=self.env, start_new_session=True)
        try:
            deadline = time.monotonic() + 3
            pid_text = ''
            while time.monotonic() < deadline:
                if marker.exists():
                    pid_text = marker.read_text().strip()
                    if pid_text.isdigit():
                        break
                time.sleep(.005)
            self.assertTrue(pid_text.isdigit(), f'expected child pid in marker, got {pid_text!r}')
            child = int(pid_text)
            runner.terminate(); self.assertEqual(runner.wait(timeout=3), -signal.SIGTERM)
            with self.assertRaises(ProcessLookupError): os.kill(child, 0)
        finally:
            if runner.poll() is None: os.killpg(runner.pid, signal.SIGKILL); runner.wait()

    def test_invalid_policy_does_not_break_other_applications(self):
        self.policy.write_text('{broken')
        reply = self.run_command(['/bin/true'])
        self.assertEqual(reply.returncode, 0); self.assertIn('skipping invalid adapter', reply.stderr)
        self.assertNotEqual(self.run_command(mode='--adapter=fixture').returncode, 0)

    def test_recognized_wrappers_and_profile_overrides(self):
        actual = module.policy('feishu')
        self.assertTrue(module.matches(['distrobox-enter', '-n', 'fixture', '--', 'env', '-u', 'XMODIFIERS',
            'GTK_IM_MODULE=wayland', 'bytedance-feishu-stable', '--enable-wayland-ime'], actual))
        for command in (['echo', 'feishu'], ['env', 'HOME=/elsewhere', 'feishu'], ['env', '-u', 'HOME', 'feishu'],
                        ['feishu', '--user-data-dir=/elsewhere'], ['feishu', 'https://example.invalid/'],
                        ['distrobox-enter', '--additional-flags', '--env=HOME=/elsewhere', '--', 'feishu']):
            self.assertFalse(module.matches(command, actual), command)

    def test_policy_validation_and_wrong_host(self):
        with patch.object(module, 'POLICIES', self.policies):
            self.assertEqual(module.policy('fixture'), self.value)
            for key, invalid in [('profile', '../escape'), ('instance_executable', '/bin/anything'),
                                 ('handoff_exit_codes', [True]), ('executables', ['/bin/anything']),
                                 ('environment_unset', 'GTK_IM_MODULE'), ('environment_unset', ['HOME']),
                                 ('environment_unset', ['XDG_CONFIG_HOME']), ('environment_unset', ['bad=value']),
                                 ('environment_unset', [True])]:
                changed = dict(self.value, **{key: invalid}); self.policy.write_text(json.dumps(changed))
                with self.assertRaises(ValueError): module.policy('fixture')
            with self.assertRaises(ValueError): module.policy('../fixture')
        (self.profile / 'SingletonLock').unlink(); (self.profile / 'SingletonLock').symlink_to('another-host-' + str(self.worker.pid))
        self.assertIsNone(module.instance(self.value))

    def test_standalone_install_and_core_boundary(self):
        build, prefix = self.root / 'build', self.root / 'installed'
        subprocess.run(['cmake', '-S', str(ROOT), '-B', str(build), '-DBUILD_TESTING=OFF'], check=True, capture_output=True)
        subprocess.run(['cmake', '--install', str(build), '--prefix', str(prefix), '--component', 'Runtime'], check=True, capture_output=True)
        binary = prefix / 'bin/spinel-app-launch'
        self.assertTrue(os.access(binary, os.X_OK))
        self.assertTrue((prefix / 'share/spinel-app-launch/adapters/feishu.json').is_file())
        self.assertTrue((prefix / 'share/licenses/spinel-app-launch/LICENSE').is_file())
        reply = subprocess.run([str(binary), '--auto', '--', '/bin/true'], env=self.env, timeout=3)
        self.assertEqual(reply.returncode, 0)

    def test_core_has_no_application_specific_launch_rules(self):
        if not (ROOT.parent / 'desktop/src').is_dir():
            self.skipTest('standalone checkout has no desktop core')
        for source in ('common.cpp', 'common.hpp', 'desktop_apps.cpp'):
            text = (ROOT.parent / 'desktop/src' / source).read_text()
            for forbidden in ('feishu', 'LarkShell', 'capture_app_handoff', 'SpawnExitCheck'):
                self.assertNotIn(forbidden, text)
        self.assertNotIn('app_launch_outcome', (ROOT.parent / 'desktop/CMakeLists.txt').read_text())


if __name__ == '__main__':
    unittest.main()
