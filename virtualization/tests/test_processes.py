"""Real controller-process death/recovery on fictional devices, without a desktop."""
import json
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT/'spinel-vm-session-sim.py'


class ProcessTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='spinel-sim-process-')
        self.root = Path(self.temporary.name)
        self.state = self.root/'state'
        self.base = [sys.executable, '-B', str(CLI), '--backend', 'simulated', '--state-dir', str(self.state)]
        self.children = []

    def tearDown(self):
        for child in self.children:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait(timeout=3)
            if child.stdout:
                child.stdout.close()
        self.temporary.cleanup()

    def cli(self, *arguments):
        return subprocess.run(self.base + list(arguments), capture_output=True, text=True, timeout=6)

    def start(self, *arguments):
        child = subprocess.Popen(self.base + list(arguments), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                 start_new_session=True)
        self.children.append(child)
        return child

    def state_file(self, name):
        try:
            return json.loads((self.state/name).read_text())
        except FileNotFoundError:
            return {}

    def wait_phase(self, phase):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if self.state_file('session.json').get('phase') == phase:
                return
            time.sleep(0.02)
        self.fail('controller did not reach ' + phase)

    def assert_host(self):
        value = self.state_file('devices.json')
        self.assertEqual((value['gpu'], value['guest'], value['desktop']), ('host', 'stopped', True))

    def test_no_implicit_or_real_backend(self):
        for arguments in ([sys.executable, str(CLI), '--state-dir', str(self.state), 'run'],
                          [sys.executable, str(CLI), '--backend', 'vfio', '--state-dir', str(self.state), 'run']):
            result = subprocess.run(arguments, capture_output=True, timeout=3)
            self.assertEqual(result.returncode, 2)
            self.assertFalse(self.state.exists())

    def test_crash_between_device_effect_and_checkpoint_completion(self):
        result = self.cli('run', '--scenario', 'controller-crash-after-detach')
        self.assertEqual(result.returncode, 70, result.stderr)
        self.assertEqual(self.state_file('session.json')['phase'], 'detaching-gpu')
        self.assertEqual(self.state_file('devices.json')['gpu'], 'vfio')
        result = self.cli('run', '--recover-incomplete')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_host()
        self.assertEqual(self.state_file('session.json')['phase'], 'recovered')
        events = (self.state/'events.jsonl').read_text()
        self.assertNotIn('start-guest', events)

    def test_sigkill_running_controller_then_reconcile_guest_before_gpu(self):
        worker = self.start('run', '--scenario', 'hold')
        self.wait_phase('guest-running')
        worker.kill()
        worker.wait(timeout=3)
        self.assertEqual(self.state_file('devices.json')['guest'], 'running')
        result = self.cli('run', '--recover-incomplete')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_host()
        actions = [event.get('action') for event in map(json.loads, (self.state/'events.jsonl').read_text().splitlines())
                   if event['event'] == 'simulated-operation']
        self.assertEqual(actions.count('start-guest'), 1)
        self.assertLess(actions.index('stop-guest'), actions.index('attach-gpu'))

    def test_external_status_stop_and_exclusive_recovery(self):
        worker = self.start('run', '--scenario', 'hold')
        self.wait_phase('guest-running')
        self.assertEqual(self.cli('recover').returncode, 3)
        result = self.cli('status')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['devices']['guest'], 'running')
        self.assertTrue(json.loads(self.cli('request-stop').stdout)['accepted'])
        self.assertEqual(worker.wait(timeout=3), 0)
        self.assert_host()

    def test_sigterm_recovers_instead_of_abandoning_ownership(self):
        worker = self.start('run', '--scenario', 'hold')
        self.wait_phase('guest-running')
        worker.terminate()
        self.assertEqual(worker.wait(timeout=3), 0)
        self.assert_host()

    def test_real_deadline_does_not_report_false_recovery(self):
        result = self.cli('run', '--scenario', 'guest-stop-timeout', '--guest-timeout', '0.01', '--shutdown-timeout', '0.01')
        self.assertEqual(result.returncode, 2, result.stderr)
        value = json.loads(result.stdout)
        self.assertEqual(value['session']['phase'], 'blocked')
        self.assertEqual(value['devices']['gpu'], 'vfio')
        self.assertFalse(value['devices']['desktop'])

    def test_timeout_validation(self):
        for value in ('nan', 'inf', '-1', '0', '3601'):
            self.assertEqual(self.cli('run', '--guest-timeout', value).returncode, 2)
        self.assertFalse(self.state.exists())

    def test_missing_observation_is_not_reinitialized(self):
        self.assertEqual(self.cli('run').returncode, 0)
        (self.state/'devices.json').unlink()
        result = self.cli('run', '--recover-incomplete')
        self.assertEqual(result.returncode, 2)
        self.assertFalse((self.state/'devices.json').exists())

    @unittest.skipUnless(hasattr(os, 'pidfd_open') and hasattr(signal, 'pidfd_send_signal'), 'Linux pidfd required')
    def test_controller_survives_launcher_exit_and_remains_controllable(self):
        launcher_code = '''import subprocess,sys,signal
child=subprocess.Popen(sys.argv[1:],start_new_session=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
print(child.pid,flush=True)
signal.pause()
'''
        launcher = subprocess.Popen([sys.executable, '-c', launcher_code, *self.base, 'run', '--scenario', 'hold'],
                                    stdout=subprocess.PIPE, text=True, start_new_session=True)
        self.children.append(launcher)
        readable, _, _ = select.select([launcher.stdout], [], [], 3)
        self.assertTrue(readable, 'launcher did not publish child identity')
        pid = int(launcher.stdout.readline())
        pidfd = os.pidfd_open(pid)
        try:
            self.wait_phase('guest-running')
            launcher.terminate()
            launcher.wait(timeout=3)
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            self.assertEqual(poller.poll(0), [], 'controller died with launcher')
            self.assertEqual(self.cli('status').returncode, 0)
            self.assertEqual(self.cli('request-stop').returncode, 0)
            self.assertTrue(poller.poll(3000), 'detached controller failed to stop')
            self.assert_host()
        finally:
            # pidfd cannot accidentally address a reused or unrelated process ID.
            try:
                signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.close(pidfd)

    @unittest.skipUnless(shutil.which('systemd-analyze'), 'systemd analyzer unavailable')
    def test_service_template_syntax_and_hardware_isolation(self):
        text = (ROOT/'systemd/spinel-vm-session-sim.service.in').read_text().replace('@SIMULATOR@', str(CLI))
        unit = self.root/'spinel-vm-session-sim.service'
        unit.write_text(text)
        result = subprocess.run(['systemd-analyze', 'verify', '--man=no', '--generators=no', str(unit)],
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        for setting in ('PrivateDevices=yes', 'DevicePolicy=closed', 'ProtectSystem=strict',
                        'RestartPreventExitStatus=1 2 3', '--recover-incomplete'):
            self.assertIn(setting, text)
        self.assertNotIn('WantedBy=', text)  # No boot-time activation is provided.


if __name__ == '__main__':
    unittest.main()
