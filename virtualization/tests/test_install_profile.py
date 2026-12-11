"""Offline preparation safety. No VM, libvirt connection, or hardware access."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import uuid
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import install_profile as profile


class InstallTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='spinel-install-test-')
        self.root = Path(self.temporary.name)
        self.output = self.root/'windows & profile'
        self.windows, self.virtio = self.root/'windows.iso', self.root/'virtio.iso'
        for path in (self.windows, self.virtio):
            data = bytearray(131072)
            data[32769:32774] = b'CD001'
            path.write_bytes(data)
        self.firmware = self.root/'firmware'
        self.firmware.mkdir()
        self.code, self.variables = self.root/'CODE.fd', self.root/'VARS.fd'
        self.code.write_bytes(b'firmware-code')
        self.variables.write_bytes(b'unique-variable-store-template')
        descriptor = {'features': ['secure-boot', 'enrolled-keys', 'requires-smm'],
                      'targets': [{'architecture': 'x86_64', 'machines': ['pc-q35-*']}],
                      'mapping': {'device': 'flash',
                                  'executable': {'filename': str(self.code), 'format': 'raw'},
                                  'nvram-template': {'filename': str(self.variables), 'format': 'raw'}}}
        (self.firmware/'secure.json').write_text(json.dumps(descriptor))
        self.space = patch.object(profile.shutil, 'disk_usage', return_value=SimpleNamespace(free=1024**4))
        self.space.start()
        self.commands = []

    def tearDown(self):
        self.space.stop()
        self.temporary.cleanup()

    def execute(self, arguments, **options):
        self.commands.append(arguments)
        self.assertTrue(options['check'])
        self.assertLessEqual(options['timeout'], 30)
        if arguments[:2] == ['qemu-img', 'create']:
            Path(arguments[-2]).write_bytes(b'QFI\xfb')
            return subprocess.CompletedProcess(arguments, 0)
        if arguments[:2] == ['qemu-img', 'info']:
            return subprocess.CompletedProcess(arguments, 0, stdout=json.dumps({'format': 'qcow2', 'virtual-size': 96*1024**3}))
        if arguments[0] == 'virt-xml-validate':
            ET.parse(arguments[1])
            return subprocess.CompletedProcess(arguments, 0)
        if arguments[0] == 'virt-fw-vars':
            Path(arguments[arguments.index('--output') + 1]).write_bytes(self.variables.read_bytes())
            Path(arguments[arguments.index('--output-json') + 1]).write_text(json.dumps({
                'variables': [{'name': name, 'data': '01'} for name in ('PK', 'KEK', 'db', 'SecureBootEnable')]}))
            return subprocess.CompletedProcess(arguments, 0)
        self.fail('unexpected command: ' + repr(arguments))

    def prepare(self, **options):
        return profile.prepare(self.output, self.windows, self.virtio, self.firmware,
                               execute=self.execute, **options)

    def test_prepare_sparse_profile_and_private_independent_nvram(self):
        original = self.windows.read_bytes()
        manifest = self.prepare()
        self.assertEqual(manifest['status'], 'offline-not-defined-not-started')
        self.assertFalse(manifest['passthrough'])
        self.assertEqual((self.output/'nvram.fd').read_bytes(), self.variables.read_bytes())
        (self.output/'nvram.fd').write_bytes(b'private changes')
        self.assertNotEqual((self.output/'nvram.fd').read_bytes(), self.variables.read_bytes())
        self.assertEqual(self.windows.read_bytes(), original)
        for name in ('system.qcow2', 'nvram.fd', 'domain.xml', 'manifest.json'):
            self.assertEqual((self.output/name).stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o710)
        self.assertEqual((self.output/'media/windows.iso').stat().st_mode & 0o777, 0o640)
        self.assertEqual(manifest['media']['windows']['verification'], 'local-fingerprint-only')
        self.assertEqual({command[0] for command in self.commands}, {'qemu-img', 'virt-xml-validate', 'virt-fw-vars'})

    def test_domain_security_and_install_devices(self):
        self.prepare()
        root = ET.parse(self.output/'domain.xml').getroot()
        self.assertEqual(root.get('type'), 'kvm')
        self.assertEqual(root.findtext('memory'), '8192')
        self.assertEqual(root.findtext('vcpu'), '6')
        self.assertEqual(root.find('devices/tpm/backend').attrib,
                         {'type': 'emulator', 'version': '2.0', 'persistent_state': 'yes'})
        self.assertIsNone(root.find('devices/hostdev'))
        self.assertIsNone(root.find('devices/filesystem'))
        self.assertEqual(root.find('devices/interface').get('type'), 'user')
        self.assertEqual(root.find('devices/graphics/listen').get('type'), 'none')
        self.assertEqual(root.find('devices/graphics/gl').get('enable'), 'no')
        self.assertEqual(root.findtext('on_reboot'), 'restart')
        self.assertEqual(len(root.findall('devices/disk/readonly')), 2)
        self.assertEqual(root.find('devices/disk/source').get('file'), str(self.output/'system.qcow2'))

    def test_existing_profile_never_overwritten(self):
        self.output.mkdir()
        sentinel = self.output/'system.qcow2'
        sentinel.write_bytes(b'existing private data')
        with self.assertRaisesRegex(ValueError, 'already exists'):
            self.prepare()
        self.assertEqual(sentinel.read_bytes(), b'existing private data')
        self.assertEqual(self.commands, [])

    def test_partial_non_iso_and_symlink_media_rejected(self):
        for name in ('incomplete.iso.part', 'not-an-image.iso', 'linked.iso'):
            path = self.root/name
            if name == 'linked.iso':
                path.symlink_to(self.windows)
            else:
                path.write_bytes(b'not a valid image' * 5000)
            with self.assertRaises(ValueError):
                profile.prepare(self.output, path, self.virtio, self.firmware, execute=self.execute)
        self.assertFalse(self.output.exists())

    def test_iso_and_udf_recognition(self):
        data = bytearray(self.windows.read_bytes())
        data[32769:32774] = b'BEA01'
        self.windows.write_bytes(data)
        self.assertEqual(profile.media_info(self.windows), self.windows)

    def test_hash_match_and_mismatch(self):
        expected = hashlib.sha256(self.windows.read_bytes()).hexdigest()
        manifest = self.prepare(windows_sha256=expected)
        self.assertEqual(manifest['media']['windows']['verification'], 'matched-supplied-sha256')
        profile.shutil.rmtree(self.output)
        with self.assertRaisesRegex(ValueError, 'does not match'):
            self.prepare(windows_sha256='0'*64)
        self.assertFalse(self.output.exists())
        self.assertEqual(list(self.root.glob('.*-prepare-*')), [])

    def test_schema_failure_cleans_only_new_staging_files(self):
        def fail_schema(arguments, **options):
            if arguments[0] == 'virt-xml-validate':
                raise subprocess.CalledProcessError(1, arguments)
            return self.execute(arguments, **options)
        with self.assertRaises(subprocess.CalledProcessError):
            profile.prepare(self.output, self.windows, self.virtio, self.firmware, execute=fail_schema)
        self.assertFalse(self.output.exists())
        self.assertTrue(self.windows.exists())
        self.assertEqual(list(self.root.glob('.*-prepare-*')), [])

    def test_firmware_without_secure_boot_rejected(self):
        path = self.firmware/'secure.json'
        data = json.loads(path.read_text())
        data['features'].remove('secure-boot')
        path.write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, 'Secure Boot firmware'):
            self.prepare()
        self.assertFalse(self.output.exists())

    def test_invalid_resources_name_and_checksum_rejected(self):
        for name in ('../bad', 'bad name', "bad'xml"):
            with self.assertRaises(ValueError):
                profile.domain_xml(self.output, name, str(uuid.uuid4()), self.code)
        for options in ({'disk_gib': 1}, {'windows_sha256': 'invalid'}):
            with self.assertRaises(ValueError):
                self.prepare(**options)
        self.assertFalse(self.output.exists())

    def test_insufficient_space_does_not_create_disk(self):
        with patch.object(profile.shutil, 'disk_usage', return_value=SimpleNamespace(free=1024)):
            with self.assertRaisesRegex(ValueError, 'free space'):
                self.prepare()
        self.assertEqual(self.commands, [])

    def test_enrollment_failure_cannot_be_declared_secure_boot_ready(self):
        def missing_keys(arguments, **options):
            result = self.execute(arguments, **options)
            if arguments[0] == 'virt-fw-vars':
                Path(arguments[arguments.index('--output-json') + 1]).write_text(json.dumps({'variables': []}))
            return result
        with self.assertRaisesRegex(ValueError, 'Secure Boot key'):
            profile.prepare(self.output, self.windows, self.virtio, self.firmware, execute=missing_keys)
        self.assertFalse(self.output.exists())
        self.assertFalse(any(command[:2] == ['qemu-img', 'create'] for command in self.commands))

    def test_disk_with_unexpected_backing_file_rejected(self):
        def backing_file(arguments, **options):
            result = self.execute(arguments, **options)
            if arguments[:2] == ['qemu-img', 'info']:
                result.stdout = json.dumps({'format': 'qcow2', 'virtual-size': 96*1024**3,
                                            'backing-filename': '/do-not-use-host-disk'})
            return result
        with self.assertRaisesRegex(ValueError, 'backing file'):
            profile.prepare(self.output, self.windows, self.virtio, self.firmware, execute=backing_file)
        self.assertFalse(self.output.exists())

    def test_copy_rechecks_opened_media_and_refuses_symlink(self):
        linked = self.root/'copy.iso'
        linked.symlink_to(self.windows)
        destination = self.root/'copied.iso'
        with self.assertRaises(OSError):
            profile.copy_media(linked, destination)
        self.assertFalse(destination.exists())
        other = self.root/'invalid.iso'
        other.write_bytes(b'not ISO' * 20000)
        with self.assertRaisesRegex(ValueError, 'volume recognition'):
            profile.copy_media(other, destination)

    def test_media_mutation_during_copy_detected(self):
        original_digest = hashlib.sha256
        path = self.windows
        class MutatingDigest:
            def __init__(self):
                self.digest = original_digest()
            def update(self, data):
                self.digest.update(data)
                with path.open('ab') as stream:
                    stream.write(b'changed during copy')
            def hexdigest(self):
                return self.digest.hexdigest()
        # One small fixture chunk, followed by one injected source append.
        changed = [False]
        class OnceDigest(MutatingDigest):
            def update(self, data):
                if not changed[0]:
                    changed[0] = True
                    super().update(data)
                else:
                    self.digest.update(data)
        with patch.object(profile.hashlib, 'sha256', OnceDigest):
            with self.assertRaisesRegex(ValueError, 'changed while'):
                profile.copy_media(path, self.root/'copy.iso')

    def test_fifo_is_rejected_before_opening(self):
        fifo = self.root/'fifo.iso'
        os.mkfifo(fifo)
        with patch.object(profile.os, 'open', side_effect=AssertionError('non-regular media must not be opened')):
            with self.assertRaises(ValueError):
                profile.media_info(fifo)


if __name__ == '__main__':
    unittest.main()
