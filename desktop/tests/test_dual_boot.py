"""Synthetic efivarfs and ESP fixtures. No firmware, reboot or block device access."""
import importlib.machinery
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import uuid

REPO = Path(__file__).resolve().parents[2]
source = REPO / 'archiso/airootfs/usr/local/bin/spinel-dual-boot'
loader = importlib.machinery.SourceFileLoader('dual_boot', str(source))
boot = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
loader.exec_module(boot)

LOCAL, OTHER = str(uuid.uuid4()), str(uuid.uuid4())
WIN = r'\EFI\Microsoft\Boot\bootmgfw.efi'
SET = ['/usr/bin/efibootmgr', '-n', '00AF']
CLEAR = ['/usr/bin/efibootmgr', '-N']
RESTART = ['/usr/bin/systemctl', '--check-inhibitors=yes', 'reboot']


def entry(part=OTHER, path=WIN, flags=1, label='Windows Boot Manager', extra=b''):
    hd = struct.pack('<BBHIQQ16sBB', 4, 1, 42, 1, 2048, 102400, uuid.UUID(part).bytes_le, 2, 2)
    encoded = (path + '\0').encode('utf-16-le')
    nodes = hd + struct.pack('<BBH', 4, 4, 4+len(encoded)) + encoded + b'\x7f\xff\x04\x00'
    return struct.pack('<IH', flags, len(nodes)) + (label+'\0').encode('utf-16-le') + nodes + extra


class RebootPolicy(unittest.TestCase):
    def test_drop_only_reboot_child_to_desktop_user(self):
        account = SimpleNamespace(pw_uid=1234, pw_gid=5678)
        for env in ({'PKEXEC_UID': '1234', 'SUDO_UID': '7'}, {'SUDO_UID': '1234'}):
            with self.subTest(env=env), patch.dict(boot.os.environ, env, clear=True), \
                 patch.object(boot.os, 'geteuid', return_value=0), \
                 patch.object(boot.pwd, 'getpwuid', return_value=account) as lookup, \
                 patch.object(subprocess, 'run') as process:
                for args in (RESTART, [RESTART[0], RESTART[1], '--dry-run', 'reboot']):
                    boot.run(args)
                    lookup.assert_called_with(1234)
                    kwargs = process.call_args.kwargs
                    self.assertEqual((kwargs['user'], kwargs['group'], kwargs['extra_groups']), (1234, 5678, []))
                    self.assertNotIn('PKEXEC_UID', kwargs['env'])
                for args in (SET, CLEAR):
                    boot.run(args)
                    self.assertTrue({'user', 'group', 'extra_groups'}.isdisjoint(process.call_args.kwargs))

    def test_invalid_requester_never_falls_back_to_root(self):
        with patch.object(boot.os, 'geteuid', return_value=0), patch.object(subprocess, 'run') as process, \
             patch.object(boot.pwd, 'getpwuid', side_effect=KeyError):
            for uid in ('', '-1', 'unknown', '2345', '42949672950'):
                with patch.dict(boot.os.environ, PKEXEC_UID=uid):
                    self.assertRaises(boot.Unavailable, boot.run, RESTART)
            process.assert_not_called()

    def test_require_firmware_restart_and_honor_inhibitors(self):
        with patch.object(subprocess, 'run') as process:
            boot.run(boot.REBOOT)
        self.assertEqual(process.call_args.args, (RESTART,))
        env = process.call_args.kwargs['env']
        self.assertEqual(env['SYSTEMCTL_SKIP_AUTO_KEXEC'], '1')
        self.assertEqual(env['SYSTEMCTL_SKIP_AUTO_SOFT_REBOOT'], '1')


class DualBoot(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.enterContext(patch.object(boot, 'VARS', Path(tmp.name)))
        self.enterContext(patch.object(Path, 'is_mount', return_value=True))
        self.enterContext(patch.object(boot.os, 'access', return_value=True))
        self.enterContext(patch.object(boot, 'run', side_effect=self.command))
        self.writes = []
        self.devices = [
            dict(partuuid=LOCAL, parttype=boot.ESP, mountpoints=['/boot/efi']),
            dict(partuuid=OTHER, parttype=boot.ESP, mountpoints=[])]
        self.put('BootCurrent', b'\1\0')
        self.put('BootOrder', b'\1\0\xaf\0')
        self.put('Boot0001', entry(LOCAL, r'\EFI\BOOT\BOOTX64.EFI', label='UEFI OS'))
        self.put('Boot00AF', entry(label='本地化名称', extra=b'WINDOWS\x00'))
        self.pending = boot.VARS / ('BootNext-' + boot.GLOBAL)

    def put(self, name, data):
        (boot.VARS / f'{name}-{boot.GLOBAL}').write_bytes(b'\7\0\0\0'+data)

    def command(self, args):
        if args[0] == '/usr/bin/lsblk':
            return json.dumps({'blockdevices': self.devices}).encode()
        self.writes.append(args)
        if args == SET:
            self.put('BootNext', b'\xaf\0')
        elif args == CLEAR:
            self.pending.unlink()
        else:
            self.assertEqual(args, RESTART)

    def test_detection_read_only_and_one_shot(self):
        self.assertEqual(boot.target(), 175)
        self.assertEqual(self.writes, [])
        boot.switch()
        self.assertEqual(self.writes, [SET, RESTART])
        self.assertEqual(boot.next_boot(), 175)
        self.assertEqual(boot.variable('BootOrder'), b'\1\0\xaf\0')

    def test_dry_run_does_not_arm_firmware_or_restart(self):
        dry = ['/usr/bin/systemctl', '--check-inhibitors=yes', '--dry-run', 'reboot']
        with patch.object(boot, 'run', side_effect=lambda args: None if args == dry else self.command(args)) as run:
            boot.main(['--check-reboot'])
            run.assert_called_with(dry)
        self.assertEqual(self.writes, [])
        self.assertIsNone(boot.next_boot())

    def test_no_firmware_or_missing_tool(self):
        with patch.object(Path, 'is_mount', return_value=False):
            self.assertRaises(boot.Unavailable, boot.switch)
        with patch.object(boot.os, 'access', return_value=False):
            self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_shared_esp_and_named_spinel_loader(self):
        self.put('Boot0001', entry(LOCAL, r'\EFI\SpinelOS\grubx64.efi'))
        self.put('Boot00AF', entry(LOCAL))
        self.assertEqual(boot.target(), 175)

    def test_single_system_and_stale_record_outside_order(self):
        self.put('BootOrder', b'\1\0')
        self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_inactive_spoofed_or_corrupt(self):
        for bad in (entry(flags=0), entry(flags=257), entry(path=r'\EFI\Boot\other.efi',
                    extra=WIN.encode('utf-16-le')), entry()[:-3], entry()[:3], entry(path=WIN+'.bak')):
            with self.subTest(size=len(bad)):
                self.put('Boot00AF', bad)
                self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_existing_bootnext_even_if_same(self):
        for n in (1, 175):
            self.put('BootNext', struct.pack('<H', n))
            self.assertRaises(boot.Unavailable, boot.switch)
            self.assertEqual(boot.next_boot(), n)
        self.assertFalse(self.writes)

    def test_other_default_or_current_esp(self):
        self.put('BootOrder', b'\xaf\0\1\0')
        self.assertRaises(boot.Unavailable, boot.switch)
        self.put('BootOrder', b'\1\0\xaf\0')
        self.devices[0]['mountpoints'] = []
        self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_multiple_windows_entries(self):
        self.put('Boot0002', entry())
        self.put('BootOrder', b'\1\0\xaf\0\2\0')
        self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_missing_disk_wrong_type_or_duplicate_partuuid(self):
        part = self.devices.pop()
        self.assertRaises(boot.Unavailable, boot.switch)
        self.devices.append(dict(part, parttype='0x7'))
        self.assertRaises(boot.Unavailable, boot.switch)
        self.devices.append(part)
        self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_new_plan_during_check(self):
        with patch.object(boot, 'next_boot', side_effect=[None, 2]):
            self.assertRaises(boot.Unavailable, boot.switch)
        self.assertFalse(self.writes)

    def test_write_not_persisted(self):
        with patch.object(boot, 'target', return_value=175), patch.object(boot, 'run') as run:
            self.assertRaises(boot.Unavailable, boot.switch)
            run.assert_called_once_with(SET)

    def test_failure_after_write_undoes_only_own_plan(self):
        for failure in (SET, RESTART):
            self.writes.clear()

            def fail(args):
                result = self.command(args)
                if args == failure:
                    raise subprocess.CalledProcessError(1, args)
                return result

            with patch.object(boot, 'run', side_effect=fail):
                self.assertRaises(subprocess.CalledProcessError, boot.switch)
            self.assertEqual(self.writes, [SET, CLEAR] if failure == SET else [SET, RESTART, CLEAR])
            self.assertIsNone(boot.next_boot())

    def test_pending_override_warning_on_failed_cleanup(self):
        def fail(args):
            if args in (RESTART, CLEAR):
                raise OSError('denied')
            return self.command(args)
        with patch.object(boot, 'run', side_effect=fail):
            self.assertRaises(boot.Pending, boot.switch)
        self.assertEqual(boot.next_boot(), 175)

    def test_foreign_override_not_cleared(self):
        def replaced(args):
            result = self.command(args)
            if args == SET:
                self.put('BootNext', b'\2\0')
            return result
        with patch.object(boot, 'run', side_effect=replaced):
            self.assertRaises(boot.Pending, boot.switch)
        self.assertEqual(self.writes, [SET])
        self.assertEqual(boot.next_boot(), 2)

    def test_default_preserves_order_and_zero_id(self):
        self.put('Boot0000', entry())
        self.put('BootOrder', struct.pack('<HHH', 1, 7, 0))
        def change(args):
            if args[0] == '/usr/bin/lsblk':
                return self.command(args)
            self.assertEqual(args[:2], ['/usr/bin/efibootmgr', '-o'])
            self.put('BootOrder', struct.pack('<HHH', *(int(x, 16) for x in args[-1].split(','))))
        with patch.object(boot, 'run', side_effect=change):
            boot.set_default(True)
            self.assertEqual(boot.inventory()['order'], [0, 1, 7])
            boot.set_default(False)
            self.assertEqual(boot.inventory()['order'], [1, 0, 7])
        self.assertIsNone(boot.next_boot())

    def test_default_respects_pending_and_restores_on_failure(self):
        self.put('BootNext', struct.pack('<H', 0))
        self.assertRaises(boot.Unavailable, boot.set_default, True)
        self.assertEqual(self.writes, [])
        self.pending.unlink()
        def fail(args):
            self.writes.append(args)
            self.put('BootOrder', struct.pack('<HH', *(int(x, 16) for x in args[-1].split(','))))
            if len(self.writes) == 1:
                raise OSError('partial change')
        with patch.object(boot, 'run', side_effect=fail):
            self.assertRaises(OSError, boot.set_order, [1, 175], [175, 1])
        self.assertEqual(self.variable_order(), [1, 175])
        self.assertEqual(len(self.writes), 2)

    def variable_order(self):
        return list(struct.unpack('<HH', boot.variable('BootOrder')))

    def test_no_arbitrary_target_or_unprivileged_switch(self):
        self.assertRaises(boot.Unavailable, boot.main, ['--reboot-windows', '0001'])
        with patch.object(boot.os, 'geteuid', return_value=1000):
            self.assertRaises(boot.Unavailable, boot.main, ['--reboot-windows'])
        self.assertFalse(self.writes)


if __name__ == '__main__':
    unittest.main()
