"""Fictional ownership tests: temporary files only, no GPU/desktop commands."""
import json
import ast
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from session_sim.controller import Controller, checkpoint
from session_sim.device import DeviceError, SimulatedDevice
from session_sim.store import Busy, StateError, Store


class Clock:
    def __init__(self):
        self.now = 0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class SessionTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='spinel-sim-unit-')
        self.root = Path(self.temporary.name)
        self.store = Store(self.root)
        self.device = SimulatedDevice(self.store)

    def tearDown(self):
        self.store.close()
        self.temporary.cleanup()

    def engine(self, scenario):
        self.device.initialize(scenario)
        return Controller(self.store, self.device, guest_timeout=0.2, shutdown_timeout=0.2,
                          poll=0.05, clock=Clock())

    def events(self):
        return [json.loads(line) for line in (self.root/'events.jsonl').read_text().splitlines()]

    def actions(self):
        return [event['action'] for event in self.events() if event['event'] == 'simulated-operation']

    def assert_host(self):
        value = self.device.inspect()
        self.assertEqual((value['gpu'], value['guest'], value['desktop']), ('host', 'stopped', True))

    def test_normal_and_repeat(self):
        engine = self.engine('normal')
        self.assertEqual(engine.run(), 0)
        self.assert_host()
        self.assertEqual(self.actions(), ['stop-desktop', 'detach-gpu', 'start-guest', 'attach-gpu', 'start-desktop'])
        self.assertEqual(engine.run(), 0)
        self.assert_host()

    def test_preflight_rejects_busy_without_touching_desktop(self):
        engine = self.engine('busy')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertEqual(self.actions(), [])

    def test_preflight_requires_simulated_iommu(self):
        engine = self.engine('iommu-missing')
        self.assertEqual(engine.run(), 1)
        self.assertEqual(self.actions(), [])

    def test_busy_client_appearing_after_desktop_stop(self):
        engine = self.engine('busy-after-desktop-stop')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertNotIn('start-guest', self.actions())
        self.assertTrue(self.device.inspect()['busy'])

    def test_failure_before_desktop_stop(self):
        engine = self.engine('desktop-stop-fails')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertEqual(self.actions(), ['stop-desktop'])

    def test_timeout_after_detach_uses_actual_ownership(self):
        engine = self.engine('detach-timeout')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertNotIn('start-guest', self.actions())
        self.assertIn('attach-gpu', self.actions())

    def test_guest_start_failure(self):
        engine = self.engine('guest-start-fails')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertNotIn('stop-guest', self.actions())

    def test_guest_start_timeout_after_guest_started(self):
        engine = self.engine('guest-start-timeout')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertLess(self.actions().index('stop-guest'), self.actions().index('attach-gpu'))

    def test_guest_crash_is_recovered_but_reported(self):
        engine = self.engine('guest-crash')
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertEqual(engine.state['phase'], 'recovered')
        self.assertEqual(engine.state['cause'], 'guest-crashed')

    def test_guest_reboot_does_not_return_gpu(self):
        engine = self.engine('guest-reboot')
        self.assertEqual(engine.run(), 0)
        events = self.events()
        reboot = next(i for i, event in enumerate(events) if event.get('guest') == 'rebooting')
        stopped = next(i for i, event in enumerate(events) if event.get('guest') == 'stopped')
        attach = next(i for i, event in enumerate(events) if event.get('action') == 'attach-gpu')
        self.assertLess(reboot, stopped)
        self.assertLess(stopped, attach)

    def test_unknown_guest_never_returns_gpu(self):
        engine = self.engine('guest-unknown')
        self.assertEqual(engine.run(), 2)
        self.assertEqual(engine.state['phase'], 'blocked')
        self.assertEqual(self.device.inspect()['gpu'], 'vfio')
        self.assertNotIn('attach-gpu', self.actions())
        self.assertNotIn('start-desktop', self.actions())

    def test_shutdown_deadline_leaves_ownership_with_guest(self):
        engine = self.engine('guest-stop-timeout')
        self.assertEqual(engine.run(), 2)
        self.assertEqual(engine.state['error'], 'guest-still-active')
        self.assertEqual(self.device.inspect()['guest'], 'running')
        self.assertNotIn('attach-gpu', self.actions())

    def test_attach_failure_requires_manual_retry(self):
        engine = self.engine('attach-fails')
        self.assertEqual(engine.run(), 2)
        self.assertNotIn('start-desktop', self.actions())
        self.assertTrue(any(event.get('error') == 'gpu-attach-failed' for event in self.events()))
        self.assertEqual(engine.recover(), 1)
        self.assert_host()

    def test_desktop_failure_retry_skips_already_returned_gpu(self):
        engine = self.engine('desktop-start-fails')
        self.assertEqual(engine.run(), 2)
        self.assertEqual(self.device.inspect()['gpu'], 'host')
        self.assertEqual(engine.recover(), 1)
        self.assert_host()
        self.assertEqual(self.actions().count('attach-gpu'), 1)

    def test_stale_stop_request_does_not_cancel_new_session(self):
        engine = self.engine('normal')
        self.store.write('stop.json', {'backend': 'simulated', 'run_id': 'a'*32})
        self.assertEqual(engine.run(), 0)

    def test_signal_before_any_effect_is_clean(self):
        engine = self.engine('normal')
        engine.interrupted = lambda: True
        self.assertEqual(engine.run(), 0)
        self.assert_host()
        self.assertEqual(self.actions(), [])

    def test_missing_checkpoint_cannot_claim_recovery(self):
        self.device.initialize('normal')
        with self.assertRaises(StateError):
            Controller(self.store, self.device).recover()

    def test_corrupt_checkpoint_and_device_observation_fail_closed(self):
        engine = self.engine('normal')
        self.store.write('session.json', {'phase': 'complete'})
        with self.assertRaises(StateError):
            checkpoint(self.store)
        self.store.write('devices.json', {'gpu': 'host'})
        with self.assertRaises(StateError):
            engine.run()

    def test_mock_rejects_gpu_attach_while_guest_running(self):
        self.device.initialize('normal')
        value = self.device.inspect()
        value.update(gpu='vfio', desktop=False, guest='running')
        self.device.save(value)
        with self.assertRaises(DeviceError):
            self.device.perform('attach-gpu')
        self.assertEqual(self.device.inspect()['gpu'], 'vfio')

    def test_controller_exclusion(self):
        second = Store(self.root)
        try:
            with self.store.lock(), self.assertRaises(Busy):
                with second.lock():
                    self.fail('second controller acquired a held lock')
        finally:
            second.close()

    def test_private_permissions_and_symlink_protection(self):
        self.store.write('session.json', {'test': True})
        self.assertEqual((self.root/'session.json').stat().st_mode & 0o777, 0o600)
        outside = self.root/'outside'
        outside.write_text('do not modify')
        (self.root/'devices.json').symlink_to(outside)
        with self.assertRaises(OSError):
            self.device.inspect()
        self.assertEqual(outside.read_text(), 'do not modify')

    def test_directory_symlink_and_public_state_refused(self):
        link = self.root/'link'
        link.symlink_to(self.root)
        with self.assertRaises(StateError):
            Store(link)
        public = self.root/'public'
        public.mkdir(mode=0o755)
        public.chmod(0o755)
        with self.assertRaises(StateError):
            Store(public)

    def test_log_rotation_is_bounded_and_parseable(self):
        for index in range(160):
            self.store.event(event='test', index=index, detail='x'*1000)
        logs = list(self.root.glob('events.jsonl*'))
        self.assertEqual(len(logs), 3)
        for log in logs:
            self.assertLessEqual(log.stat().st_size, 65536)
            for line in log.read_text().splitlines():
                self.assertEqual(json.loads(line)['event'], 'test')

    def test_log_reopen_failure_preserves_original_error(self):
        self.store.event(event='test', detail='x'*65000)
        original = self.store._open
        def fail_reopen(name, flags):
            if name == 'events.jsonl' and not (self.root/name).exists():
                raise OSError('simulated-full-storage')
            return original(name, flags)
        with patch.object(self.store, '_open', side_effect=fail_reopen):
            with self.assertRaisesRegex(OSError, 'simulated-full-storage'):
                self.store.event(event='test', detail='x'*1000)

    def test_interruption_before_and_after_every_device_action(self):
        class PowerLoss(BaseException):
            pass
        for action in ('stop-desktop', 'detach-gpu', 'start-guest', 'stop-guest', 'attach-gpu', 'start-desktop'):
            for after in (False, True):
                with self.subTest(action=action, after=after), tempfile.TemporaryDirectory(prefix='spinel-sim-cut-') as directory:
                    store = Store(directory)
                    try:
                        device = SimulatedDevice(store)
                        device.initialize('hold')
                        original = device.perform
                        def interrupted(operation):
                            if operation == action and not after:
                                raise PowerLoss()
                            original(operation)
                            if operation == action and after:
                                raise PowerLoss()
                        device.perform = interrupted
                        engine = Controller(store, device, guest_timeout=0.1, clock=Clock())
                        with self.assertRaises(PowerLoss):
                            engine.run()
                        restarted = Controller(store, SimulatedDevice(store), clock=Clock())
                        self.assertIn(restarted.recover(), (0, 1))
                        value = restarted.device.inspect()
                        self.assertEqual((value['guest'], value['gpu'], value['desktop']), ('stopped', 'host', True))
                    finally:
                        store.close()

    def test_corrupt_stop_request_recovers_instead_of_ignoring_it(self):
        engine = self.engine('normal')
        (self.root/'stop.json').write_text('not json')
        (self.root/'stop.json').chmod(0o600)
        self.assertEqual(engine.run(), 1)
        self.assert_host()
        self.assertEqual(engine.state['cause'], 'invalid-stop-request')

    def test_simulation_package_has_no_host_command_or_hardware_backend(self):
        root = Path(__file__).resolve().parents[1]
        for path in [root/'spinel-vm-session-sim.py', *(root/'session_sim').glob('*.py')]:
            tree = ast.parse(path.read_text())
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    self.assertFalse({alias.name.split('.')[0] for alias in node.names} & {'subprocess', 'ctypes', 'socket'})
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
                    self.assertNotIn(node.func.attr, ('system', 'popen', 'execv', 'execve', 'execl', 'spawnv'))


if __name__ == '__main__':
    unittest.main()
