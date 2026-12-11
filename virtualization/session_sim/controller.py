"""Ownership-first handoff state machine. Device effects exist only in the simulator."""
import time
import uuid
from .device import DeviceError
from .store import StateError

PHASES = {
    'preflight', 'stopping-desktop', 'detaching-gpu', 'starting-guest', 'guest-running',
    'recovering', 'stopping-guest', 'attaching-gpu', 'starting-desktop',
    'complete', 'recovered', 'rejected', 'blocked',
}
RESTARTABLE = {'complete', 'recovered', 'rejected'}


class Cancelled(DeviceError):
    pass


def checkpoint(store):
    value = store.read('session.json')
    if value is not None and (value.get('version') != 1 or value.get('backend') != 'simulated' or
            value.get('phase') not in PHASES or not isinstance(value.get('run_id'), str) or
            len(value['run_id']) != 32 or any(c not in '0123456789abcdef' for c in value['run_id']) or
            not isinstance(value.get('cause'), str) or not isinstance(value.get('error'), str)):
        raise StateError('invalid session checkpoint')
    return value


class Controller:
    def __init__(self, store, device, guest_timeout=30, shutdown_timeout=2, poll=0.1,
                 clock=time, interrupted=lambda: False):
        self.store, self.device = store, device
        self.guest_timeout, self.shutdown_timeout, self.poll = guest_timeout, shutdown_timeout, poll
        self.clock, self.interrupted = clock, interrupted
        self.state = checkpoint(store)

    def phase(self, phase, error=''):
        self.state.update(phase=phase, error=error)
        self.store.write('session.json', self.state)
        self.store.event(event='phase', **self.state)

    def stop_requested(self):
        if self.interrupted():
            return True
        try:
            request = self.store.read('stop.json')
        except StateError as error:
            raise DeviceError('invalid-stop-request') from error
        return bool(request and request.get('backend') == 'simulated' and
                    request.get('run_id') == self.state['run_id'])

    def step(self, phase, action, verified):
        if self.stop_requested():
            raise Cancelled('operator-stop')
        self.phase(phase)  # Durable intent BEFORE any effect.
        self.device.perform(action)
        if not verified(self.device.inspect()):
            raise DeviceError('operation-not-verified')

    def run(self):
        if self.state and self.state['phase'] not in RESTARTABLE:
            raise StateError('incomplete handoff; recover before starting another guest')
        self.state = {'version': 1, 'backend': 'simulated', 'run_id': uuid.uuid4().hex,
                      'phase': 'preflight', 'cause': '', 'error': ''}
        self.phase('preflight')
        observation = self.device.inspect()
        if (not observation['iommu'] or observation['busy'] or not observation['desktop'] or
                observation['gpu'] != 'host' or observation['guest'] != 'stopped'):
            self.phase('rejected', 'preflight-not-ready')
            return 1
        try:
            self.step('stopping-desktop', 'stop-desktop', lambda value: not value['desktop'])
            self.step('detaching-gpu', 'detach-gpu', lambda value: value['gpu'] == 'vfio')
            self.step('starting-guest', 'start-guest', lambda value: value['guest'] == 'running')
            self.phase('guest-running')
            deadline = self.clock.monotonic() + self.guest_timeout
            previous = None
            while True:
                if self.stop_requested():
                    raise Cancelled('operator-stop')
                value = self.device.tick()
                if value['guest'] != previous:
                    self.store.event(event='guest-observed', guest=value['guest'])
                    previous = value['guest']
                if value['guest'] == 'stopped':
                    cause = 'guest-crashed' if value['exit_reason'] == 'crashed' else ''
                    return self.recover(cause)
                if value['guest'] == 'unknown':
                    raise DeviceError('guest-state-unknown')
                if self.clock.monotonic() >= deadline:
                    raise TimeoutError('guest-deadline')
                self.clock.sleep(self.poll)
        except Cancelled:
            return self.recover('operator-stop')
        except (DeviceError, TimeoutError) as error:
            return self.recover(str(error))

    def blocked(self, error):
        self.phase('blocked', error)
        return 2

    def recover(self, cause=None):
        if not self.state:
            raise StateError('no checkpoint; cannot infer a previous handoff')
        if cause is not None:
            self.state['cause'] = cause
        elif self.state['phase'] not in RESTARTABLE:
            self.state['cause'] = self.state['cause'] or self.state['error'] or 'controller-interrupted'
        self.phase('recovering')
        value = self.device.inspect()  # Reconcile actual simulated ownership, not the old phase.
        if value['guest'] == 'unknown':
            return self.blocked('guest-state-unknown')
        if value['guest'] in ('running', 'rebooting'):
            self.phase('stopping-guest')
            try:
                self.device.perform('stop-guest')
            except (DeviceError, TimeoutError) as error:
                # A timed-out operation may have taken effect; verify below.
                self.store.event(event='operation-error', action='stop-guest', error=str(error))
            deadline = self.clock.monotonic() + self.shutdown_timeout
            while True:
                value = self.device.inspect()
                if value['guest'] == 'stopped':
                    break
                if value['guest'] == 'unknown':
                    return self.blocked('guest-state-unknown')
                if self.clock.monotonic() >= deadline:
                    return self.blocked('guest-still-active')
                self.clock.sleep(self.poll)
        if value['gpu'] == 'unknown' or (value['gpu'] == 'vfio' and value['desktop']):
            return self.blocked('gpu-ownership-not-verified')
        for phase, action, needed, verified in (
            ('attaching-gpu', 'attach-gpu', lambda v: v['gpu'] == 'vfio', lambda v: v['gpu'] == 'host'),
            ('starting-desktop', 'start-desktop', lambda v: not v['desktop'], lambda v: v['desktop']),
        ):
            if needed(value):
                self.phase(phase)
                try:
                    self.device.perform(action)
                except (DeviceError, TimeoutError) as error:
                    self.store.event(event='operation-error', action=action, error=str(error))
                value = self.device.inspect()
                if not verified(value):
                    return self.blocked(action + '-not-verified')
        if value['guest'] != 'stopped' or value['gpu'] != 'host' or not value['desktop']:
            return self.blocked('host-not-restored')
        failed = self.state['cause'] not in ('', 'operator-stop')
        self.phase('recovered' if failed else 'complete')
        return 1 if failed else 0
