"""A file-backed fictional GPU, desktop and guest. Never executes host commands."""
import os
from .store import StateError

SCENARIOS = (
    'normal', 'hold', 'iommu-missing', 'busy', 'busy-after-desktop-stop',
    'desktop-stop-fails', 'detach-timeout', 'guest-start-fails',
    'guest-start-timeout', 'guest-crash', 'guest-reboot', 'guest-unknown',
    'guest-stop-timeout', 'attach-fails', 'desktop-start-fails',
    'controller-crash-after-detach',
)


class DeviceError(RuntimeError):
    pass


class SimulatedDevice:
    def __init__(self, store):
        self.store = store

    def initialize(self, scenario):
        if self.store.read('devices.json') is not None:
            raise StateError('devices already initialized')
        if scenario not in SCENARIOS:
            raise StateError('unknown simulated scenario')
        self.save({'version': 1, 'backend': 'simulated', 'scenario': scenario,
                   'desktop': True, 'gpu': 'host', 'guest': 'stopped',
                   'iommu': scenario != 'iommu-missing', 'busy': scenario == 'busy',
                   'polls': 0, 'used': [], 'exit_reason': ''})

    def inspect(self):
        value = self.store.read('devices.json')
        if (not value or value.get('version') != 1 or value.get('backend') != 'simulated' or
                value.get('scenario') not in SCENARIOS or value.get('gpu') not in ('host', 'vfio', 'unknown') or
                value.get('guest') not in ('running', 'stopped', 'rebooting', 'unknown') or
                any(type(value.get(key)) is not bool for key in ('desktop', 'iommu', 'busy')) or
                type(value.get('polls')) is not int or not 0 <= value['polls'] <= 10 or
                not isinstance(value.get('used'), list) or len(value['used']) > 10 or
                any(item not in SCENARIOS for item in value['used']) or
                value.get('exit_reason') not in ('', 'normal', 'crashed', 'requested')):
            raise StateError('invalid simulated device state; refusing to infer ownership')
        return value

    def save(self, value):
        self.store.write('devices.json', value)

    def perform(self, action):
        value = self.inspect()
        scenario = value['scenario']
        self.store.event(action=action, event='simulated-operation')
        fault = scenario not in value['used']
        if action == 'stop-desktop':
            if fault and scenario == 'desktop-stop-fails':
                value['used'].append(scenario)
                self.save(value)
                raise DeviceError('desktop-stop-failed')
            value['desktop'] = False
            if scenario == 'busy-after-desktop-stop':
                value['busy'] = True
        elif action == 'detach-gpu':
            if value['desktop'] or value['busy'] or value['guest'] != 'stopped' or value['gpu'] != 'host':
                raise DeviceError('gpu-not-idle')
            value['gpu'] = 'vfio'
        elif action == 'start-guest':
            if value['desktop'] or value['gpu'] != 'vfio' or value['guest'] != 'stopped':
                raise DeviceError('invalid-guest-start')
            if fault and scenario == 'guest-start-fails':
                value['used'].append(scenario)
                self.save(value)
                raise DeviceError('guest-start-failed')
            value['guest'] = 'unknown' if scenario == 'guest-unknown' else 'running'
            value['polls'] = 0
            value['exit_reason'] = ''
        elif action == 'stop-guest':
            if value['guest'] not in ('running', 'rebooting'):
                raise DeviceError('guest-stop-state-unknown')
            if scenario != 'guest-stop-timeout':
                value['guest'] = 'stopped'
                value['exit_reason'] = 'requested'
        elif action == 'attach-gpu':
            if value['guest'] != 'stopped' or value['desktop'] or value['gpu'] != 'vfio':
                raise DeviceError('unsafe-gpu-return')
            if fault and scenario == 'attach-fails':
                value['used'].append(scenario)
                self.save(value)
                raise DeviceError('gpu-attach-failed')
            value['gpu'] = 'host'
        elif action == 'start-desktop':
            if value['guest'] != 'stopped' or value['gpu'] != 'host':
                raise DeviceError('unsafe-desktop-start')
            if fault and scenario == 'desktop-start-fails':
                value['used'].append(scenario)
                self.save(value)
                raise DeviceError('desktop-start-failed')
            value['desktop'] = True
        else:
            raise DeviceError('unsupported-operation')
        timeout = fault and ((scenario == 'detach-timeout' and action == 'detach-gpu') or
                             (scenario == 'guest-start-timeout' and action == 'start-guest'))
        crash = fault and scenario == 'controller-crash-after-detach' and action == 'detach-gpu'
        if timeout or crash:
            value['used'].append(scenario)
        self.save(value)
        if crash:
            # Explicit simulation fault: terminate only this controller process.
            os._exit(70)
        if timeout:
            raise TimeoutError('simulated-operation-timeout-after-effect')

    def tick(self):
        value = self.inspect()
        if value['guest'] not in ('running', 'rebooting') or value['scenario'] in ('hold', 'guest-stop-timeout'):
            return value
        value['polls'] = min(10, value['polls'] + 1)
        if value['scenario'] == 'guest-reboot' and value['polls'] == 1:
            value['guest'] = 'rebooting'
        elif value['scenario'] == 'guest-reboot' and value['polls'] == 2:
            value['guest'] = 'running'
        elif value['polls'] >= (4 if value['scenario'] == 'guest-reboot' else 2):
            value['guest'] = 'stopped'
            value['exit_reason'] = 'crashed' if value['scenario'] == 'guest-crash' else 'normal'
        self.save(value)
        return value
