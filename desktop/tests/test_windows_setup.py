"""No KVM, privileges, firmware or devices. Disk writes are restricted to temporary files."""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import uuid
import zlib

BIN = Path(__file__).resolve().parents[2] / 'archiso/airootfs/usr/local/bin'


def load(name):
    loader = importlib.machinery.SourceFileLoader(name, str(BIN / name))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


deploy = load('spinel-windows-deploy')
stage = load('spinel-windows-stage')
SSD = dict(name='sda', type='disk', size=72 << 30, serial='DEMO', model='SSD', seq='7',
           tran='sata', rm=False, ro=False, mountpoints=[None], **{'log-sec': 512, 'maj:min': '8:0'})


class Setup(unittest.TestCase):
    def test_target_selection(self):
        self.assertTrue(deploy.blank(SSD))
        for key, value in [('size', 63 << 30), ('serial', ''), ('rm', True), ('ro', True),
                           ('log-sec', 4096), ('name', '../dev/sda'), ('tran', 'usb'),
                           ('pttype', 'gpt'), ('children', [{}]), ('mountpoints', ['/']),
                           ('fstype', 'swap'), ('fstype', 'btrfs'), ('type', 'part')]:
            with self.subTest(key=key):
                self.assertFalse(deploy.blank(dict(SSD, **{key: value})))
        for change in (dict(serial='OTHER'), dict(seq='8'), dict(size=128 << 30), dict(pttype='dos')):
            with patch.object(deploy, 'disks', return_value=[dict(SSD, **change)]):
                self.assertRaises(ValueError, deploy.lookup, deploy.fingerprint(SSD))

    def test_boot_gate(self):
        for change in (dict(windows=0), dict(pending=0), dict(current=3)):
            state = dict(current=1, order=[1], windows=None, pending=None)
            state.update(change)
            with patch.object(deploy.boot, 'inventory', return_value=state):
                self.assertRaises(ValueError, deploy.allowed_boot)

    def test_wrong_drive_confirmation(self):
        with patch.object(Path, 'is_file', return_value=True), patch.object(deploy, 'allowed_boot'), patch.object(deploy, 'windows_partitions', return_value=[]), \
             patch.object(deploy, 'lookup', return_value=SSD), patch.object(os, 'open') as op:
            self.assertRaises(ValueError, deploy.install, 'key', 'WRONG', -1)
            op.assert_not_called()

    def test_repair_ambiguous_missing_changed(self):
        for count in (0, 1, 2):
            with patch.object(deploy, 'windows_partitions', return_value=[(SSD, {'partuuid': 'A'})]*count), \
                 patch.object(deploy, 'has_loader', return_value=True), patch.object(deploy.boot, 'run') as run:
                self.assertRaises(ValueError, deploy.register, {}, 'B')
                run.assert_not_called()

    def test_repair_reuses_entry_and_restores_order_on_verify_failure(self):
        boot = deploy.boot
        esp = str(uuid.uuid4())
        state = dict(order=[7, 2])
        with tempfile.TemporaryDirectory() as tmp, patch.object(boot, 'VARS', Path(tmp)), \
             patch.object(deploy, 'windows_partitions', return_value=[(SSD, dict(partuuid=esp, partn=1))]), \
             patch.object(deploy, 'allowed_boot', return_value=state), patch.object(deploy, 'has_loader', return_value=True), \
             patch.object(boot, 'loader', return_value=(esp, boot.WINDOWS)), patch.object(boot, 'run') as run, \
             patch.object(boot, 'inventory', return_value=dict(esp=None)), patch.object(boot, 'set_order') as order:
            (Path(tmp) / ('Boot0000-' + boot.GLOBAL)).write_bytes(bytes(64))
            self.assertRaises(ValueError, deploy.register, state, esp)
            self.assertEqual(order.call_args_list[0].args, ([7, 2], [7, 2, 0]))
            self.assertEqual(order.call_args_list[1].args, ([7, 2, 0], [7, 2]))
            run.assert_not_called()

    def test_image_index_preserved(self):
        def image(index, arch, title):
            return (f'<IMAGE INDEX="{index}"><NAME>{title}</NAME><WINDOWS><ARCH>{arch}</ARCH>'
                    '<INSTALLATIONTYPE>Client</INSTALLATIONTYPE></WINDOWS></IMAGE>')
        body = image(1, 12, 'Windows 11 ARM') + image(2, 9, 'Windows 11 家庭版') + image(5, 9, 'Windows 11 专业版')
        self.assertEqual(stage.editions(('<WIM>'+body+'</WIM>').encode('utf-16')), {2:'Windows 11 家庭版', 5:'Windows 11 专业版'})
        for bad in (body+body, image('1&exec', 9, 'Windows 11'), image(0, 9, 'Windows 11 Pro'), ''):
            with self.assertRaises((ValueError, stage.ET.ParseError)):
                stage.editions(('<WIM>'+bad+'</WIM>').encode('utf-16'))

    def test_sparse_io_and_corruption(self):
        with tempfile.TemporaryFile() as src, tempfile.TemporaryFile() as dst:
            size = 3*deploy.MIB
            os.pwrite(src.fileno(), b'x'*4096, 0)
            os.pwrite(src.fileno(), b'z'*4096, size-4096)
            dst.truncate(size)

            def ioctl(fd, cmd, arg=None):
                self.assertEqual(fd, dst.fileno())
                if cmd == 0x127f:
                    pos, count = struct.unpack('QQ', arg)
                    os.pwrite(fd, bytes(count), pos)
                else:
                    self.assertEqual(cmd, 0x1261)
                    if corrupt:
                        os.pwrite(fd, b'bad', 0)

            with patch.object(deploy.fcntl, 'ioctl', side_effect=ioctl):
                corrupt = False
                deploy.transfer(src.fileno(), dst.fileno(), size)
                self.assertEqual(os.pread(src.fileno(), size, 0), os.pread(dst.fileno(), size, 0))
                corrupt = True
                self.assertRaises(ValueError, deploy.transfer, src.fileno(), dst.fileno(), size)

    def test_gpt_and_backup(self):
        with tempfile.TemporaryFile() as img:
            size = SSD['size']
            sectors = size//512
            img.truncate(size)
            fd = img.fileno()
            parts = bytearray(16384)
            start = 2048
            esp = uuid.uuid4()
            for i, end in enumerate([1050624, 1083392, sectors-4196352, sectors-2048]):
                guid = esp if i == 0 else uuid.uuid4()
                struct.pack_into('<16s16sQQ', parts, i*128, uuid.UUID(deploy.TYPES[i]).bytes_le, guid.bytes_le, start, end-1)
                if i >= 2:
                    os.pwrite(fd, b'NTFS    ', start*512+3)
                start = end
            for pos, other, table in [(1, sectors-1, 2), (sectors-1, 1, sectors-33)]:
                header = bytearray(92)
                struct.pack_into('<8sII', header, 0, b'EFI PART', 65536, 92)
                struct.pack_into('<QQQQ', header, 24, pos, other, 34, sectors-34)
                struct.pack_into('<QIII', header, 72, table, 128, 128, zlib.crc32(parts))
                struct.pack_into('<I', header, 16, zlib.crc32(header))
                os.pwrite(fd, header, pos*512)
                os.pwrite(fd, parts, table*512)
            self.assertEqual(deploy.image_esp(fd, size), str(esp))
            for offset in (512, 1024, (sectors-1)*512, (sectors-33)*512, 1083392*512+3):
                saved = os.pread(fd, 4, offset)
                os.pwrite(fd, b'BAD!', offset)
                self.assertRaises(ValueError, deploy.image_esp, fd, size)
                os.pwrite(fd, saved, offset)


if __name__ == '__main__':
    unittest.main()
