#!/usr/bin/env python3
"""Explicit simulation-only CLI. No real backend, privileged command or device access."""
import argparse
import json
import math
import signal
import sys
from session_sim.controller import Controller, RESTARTABLE, checkpoint
from session_sim.device import SCENARIOS, SimulatedDevice
from session_sim.store import Busy, StateError, Store


def bounded_seconds(value):
    seconds = float(value)
    if not math.isfinite(seconds) or not 0.01 <= seconds <= 3600:
        raise argparse.ArgumentTypeError('timeout must be finite and between 0.01 and 3600 seconds')
    return seconds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--backend', required=True, choices=['simulated'])
    parser.add_argument('--state-dir', required=True)
    commands = parser.add_subparsers(dest='command', required=True)
    run = commands.add_parser('run')
    run.add_argument('--scenario', choices=SCENARIOS)
    run.add_argument('--recover-incomplete', action='store_true')
    for command in (run, commands.add_parser('recover')):
        command.add_argument('--guest-timeout', type=bounded_seconds, default=30)
        command.add_argument('--shutdown-timeout', type=bounded_seconds, default=2)
    commands.add_parser('status')
    commands.add_parser('request-stop')
    args = parser.parse_args()
    store = None
    try:
        store = Store(args.state_dir, create=args.command == 'run')
        device = SimulatedDevice(store)
        if args.command == 'status':
            print(json.dumps({'session': checkpoint(store), 'devices': device.inspect()}, sort_keys=True))
            return 0
        if args.command == 'request-stop':
            state = checkpoint(store)
            accepted = bool(state and state['phase'] not in RESTARTABLE | {'blocked'})
            if accepted:
                store.write('stop.json', {'backend': 'simulated', 'run_id': state['run_id']})
            print(json.dumps({'accepted': accepted}))
            return 0
        interrupted = [False]
        for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            signal.signal(number, lambda *_: interrupted.__setitem__(0, True))
        with store.lock():
            if args.command == 'run' and store.read('devices.json') is None:
                if checkpoint(store) is not None:
                    raise StateError('device observation missing; refusing to initialize over a checkpoint')
                device.initialize(args.scenario or 'normal')
            observation = device.inspect()
            if args.command == 'run' and args.scenario and observation['scenario'] != args.scenario:
                raise StateError('scenario is immutable; use a fresh private state directory')
            controller = Controller(store, device, args.guest_timeout, args.shutdown_timeout,
                                    interrupted=lambda: interrupted[0])
            incomplete = controller.state and controller.state['phase'] not in RESTARTABLE
            if args.command == 'recover' or (args.recover_incomplete and incomplete):
                code = controller.recover()
                code = 2 if code == 2 else 0  # Recovery never launches a guest.
            else:
                code = controller.run()
            print(json.dumps({'session': controller.state, 'devices': device.inspect()}, sort_keys=True))
            return code
    except Busy as error:
        print(str(error), file=sys.stderr)
        return 3
    except (StateError, OSError) as error:
        print(str(error), file=sys.stderr)
        return 2
    finally:
        if store:
            store.close()


if __name__ == '__main__':
    sys.exit(main())
