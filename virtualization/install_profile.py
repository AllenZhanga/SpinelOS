"""Offline Windows install profile. Creates files; never defines or starts a VM."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile
import uuid
import xml.etree.ElementTree as ET


def inspect_media_stream(stream):
    info = os.fstat(stream.fileno())
    if not stat.S_ISREG(info.st_mode) or info.st_size < 65536:
        raise ValueError('media is too small')
    stream.seek(16 * 2048)
    descriptors = stream.read(16 * 2048)
    if not any(descriptors[offset + 1:offset + 6] in (b'CD001', b'BEA01', b'NSR02', b'NSR03')
               for offset in range(0, len(descriptors), 2048)):
        raise ValueError('ISO/UDF volume recognition not found')
    stream.seek(0)
    return info


def media_info(path):
    path = Path(path)
    if path.is_symlink() or path.suffix.lower() != '.iso' or not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError('media must be a completed regular .iso file, not a symlink or block device')
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), 'rb') as stream:
        inspect_media_stream(stream)
    return path.resolve()


def firmware_pair(directory):
    for descriptor in sorted(Path(directory).glob('*.json')):
        value = json.loads(descriptor.read_text())
        features = set(value.get('features', []))
        if 'secure-boot' not in features:
            continue
        if not any(target.get('architecture') == 'x86_64' and
                   any('q35' in machine for machine in target.get('machines', []))
                   for target in value.get('targets', [])):
            continue
        mapping = value.get('mapping', {})
        code, variables = mapping.get('executable', {}), mapping.get('nvram-template', {})
        if mapping.get('device') != 'flash' or code.get('format') != 'raw' or variables.get('format') != 'raw':
            continue
        paths = [Path(code['filename']), Path(variables['filename'])]
        if all(path.is_absolute() and path.is_file() for path in paths):
            return paths
    raise ValueError('no x86_64 Q35 raw Secure Boot firmware found')


def domain_xml(directory, name, identity, code, memory_mib=8192, cpus=6):
    if not re.fullmatch(r'[A-Za-z][A-Za-z0-9_-]{0,47}', name):
        raise ValueError('invalid domain name')
    if not 4096 <= memory_mib <= 32768 or not 2 <= cpus <= 16:
        raise ValueError('invalid install resource limits')
    directory = Path(directory).absolute()
    root = ET.Element('domain', type='kvm')
    def child(parent, tag, text=None, **attributes):
        node = ET.SubElement(parent, tag, attributes)
        node.text = None if text is None else str(text)
        return node
    child(root, 'name', name)
    child(root, 'uuid', str(uuid.UUID(identity)))
    child(root, 'memory', memory_mib, unit='MiB')
    child(root, 'currentMemory', memory_mib, unit='MiB')
    child(root, 'vcpu', cpus, placement='static')
    operating = child(root, 'os')
    child(operating, 'type', 'hvm', arch='x86_64', machine='q35')
    child(operating, 'loader', str(code), readonly='yes', secure='yes', type='pflash', format='raw')
    child(operating, 'nvram', str(directory/'nvram.fd'), template=str(directory/'nvram-template.fd'), templateFormat='raw', format='raw')
    child(operating, 'boot', dev='cdrom')
    child(operating, 'boot', dev='hd')
    child(operating, 'bootmenu', enable='yes', timeout='5000')
    features = child(root, 'features')
    child(features, 'acpi')
    child(features, 'apic')
    child(features, 'smm', state='on')
    child(root, 'cpu', mode='host-passthrough', check='none', migratable='off')
    child(root, 'clock', offset='localtime')
    for event, policy in (('on_poweroff', 'destroy'), ('on_reboot', 'restart'), ('on_crash', 'destroy')):
        child(root, event, policy)
    devices = child(root, 'devices')
    child(devices, 'emulator', '/usr/bin/qemu-system-x86_64')
    child(devices, 'controller', type='scsi', model='virtio-scsi', index='0')
    child(devices, 'controller', type='sata', index='0')
    child(devices, 'controller', type='usb', model='qemu-xhci', index='0')
    for filename, target, bus, optical in (
        ('system.qcow2', 'sda', 'scsi', False),
        ('media/windows.iso', 'sdb', 'sata', True),
        ('media/virtio.iso', 'sdc', 'sata', True),
    ):
        disk = child(devices, 'disk', type='file', device='cdrom' if optical else 'disk')
        child(disk, 'driver', name='qemu', type='raw' if optical else 'qcow2')
        child(disk, 'source', file=str(directory/filename))
        child(disk, 'target', dev=target, bus=bus)
        if optical:
            child(disk, 'readonly')
    interface = child(devices, 'interface', type='user')
    child(interface, 'model', type='virtio')
    graphics = child(devices, 'graphics', type='spice', autoport='yes')
    child(graphics, 'listen', type='none')
    child(graphics, 'gl', enable='no')
    video = child(devices, 'video')
    child(video, 'model', type='qxl', ram='65536', vram='65536', heads='1', primary='yes')
    child(devices, 'input', type='tablet', bus='usb')
    tpm = child(devices, 'tpm', model='tpm-crb')
    child(tpm, 'backend', type='emulator', version='2.0', persistent_state='yes')
    channel = child(devices, 'channel', type='spicevmc')
    child(channel, 'target', type='virtio', name='com.redhat.spice.0')
    sound = child(devices, 'sound', model='ich9')
    child(sound, 'audio', id='1')
    child(devices, 'audio', id='1', type='spice')
    child(devices, 'memballoon', model='virtio')
    ET.indent(root)
    return ET.tostring(root, encoding='unicode') + '\n'


def copy_media(source, destination, expected=None):
    digest = hashlib.sha256()
    with os.fdopen(os.open(source, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), 'rb') as incoming, destination.open('xb') as outgoing:
        before = inspect_media_stream(incoming)
        while data := incoming.read(1024 * 1024):
            outgoing.write(data)
            digest.update(data)
        outgoing.flush()
        os.fsync(outgoing.fileno())
        after = os.fstat(incoming.fileno())
    current = source.lstat()
    fingerprint = lambda info: (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns)
    if fingerprint(before) != fingerprint(after) or fingerprint(after) != fingerprint(current):
        raise ValueError('media changed while being copied')
    actual = digest.hexdigest()
    if expected and actual.lower() != expected.lower():
        raise ValueError('media SHA256 does not match the supplied checksum')
    destination.chmod(0o600)
    return {'sha256': actual, 'bytes': after.st_size,
            'verification': 'matched-supplied-sha256' if expected else 'local-fingerprint-only'}


def prepare(directory, windows, virtio, firmware_directory, name='spinel-win11', windows_sha256=None,
            virtio_sha256=None, disk_gib=96, access_gid=None, execute=subprocess.run):
    directory = Path(directory).absolute()
    if directory.exists() or directory.is_symlink():
        raise ValueError('output already exists; refusing to overwrite a VM or TPM identity')
    if not directory.parent.is_dir():
        raise ValueError('output parent must already exist')
    if not 64 <= disk_gib <= 256:
        raise ValueError('disk capacity must be between 64 and 256 GiB')
    for checksum in (windows_sha256, virtio_sha256):
        if checksum is not None and not re.fullmatch(r'[0-9a-fA-F]{64}', checksum):
            raise ValueError('invalid SHA256')
    windows, virtio = media_info(windows), media_info(virtio)
    code, variables = firmware_pair(firmware_directory)
    identity = str(uuid.uuid4())
    access_gid = os.getegid() if access_gid is None else access_gid
    xml = domain_xml(directory, name, identity, code)
    required = (disk_gib + 8) * 1024**3 + windows.stat().st_size + virtio.stat().st_size
    if shutil.disk_usage(directory.parent).free < required:
        raise ValueError('insufficient free space for eventual disk growth plus media and reserve')
    stage = Path(tempfile.mkdtemp(prefix='.' + directory.name + '-prepare-', dir=directory.parent))
    try:
        (stage/'media').mkdir(mode=0o710)
        fingerprints = {'windows': copy_media(windows, stage/'media/windows.iso', windows_sha256),
                        'virtio': copy_media(virtio, stage/'media/virtio.iso', virtio_sha256)}
        for path in (stage, stage/'media', stage/'media/windows.iso', stage/'media/virtio.iso'):
            os.chown(path, -1, access_gid)
        for path in (stage/'media/windows.iso', stage/'media/virtio.iso'):
            path.chmod(0o640)
        execute(['virt-fw-vars', '--input', str(variables), '--output', str(stage/'nvram-template.fd'),
                 '--enroll-microsoft', '--microsoft-db', 'all', '--microsoft-kek', 'all', '--secure-boot',
                 '--output-json', str(stage/'secureboot-vars.json')],
                check=True, capture_output=True, timeout=30)
        variables_json = json.loads((stage/'secureboot-vars.json').read_text())
        enrolled = {variable['name']: variable.get('data', '') for variable in variables_json.get('variables', [])}
        if not all(enrolled.get(name) for name in ('PK', 'KEK', 'db')) or enrolled.get('SecureBootEnable') != '01':
            raise ValueError('offline Secure Boot key/enable verification failed')
        (stage/'nvram-template.fd').chmod(0o600)
        (stage/'secureboot-vars.json').chmod(0o600)
        shutil.copyfile(stage/'nvram-template.fd', stage/'nvram.fd')
        (stage/'nvram.fd').chmod(0o600)
        execute(['qemu-img', 'create', '-f', 'qcow2', '-o', 'preallocation=off,compat=1.1',
                 str(stage/'system.qcow2'), str(disk_gib) + 'G'], check=True, capture_output=True, timeout=30)
        (stage/'system.qcow2').chmod(0o600)
        info = json.loads(execute(['qemu-img', 'info', '--output=json', str(stage/'system.qcow2')],
                                 check=True, capture_output=True, text=True, timeout=30).stdout)
        if info['format'] != 'qcow2' or info['virtual-size'] != disk_gib * 1024**3 or info.get('backing-filename'):
            raise ValueError('created disk format/capacity/backing file verification failed')
        (stage/'domain.xml').write_text(xml)
        (stage/'domain.xml').chmod(0o600)
        execute(['virt-xml-validate', str(stage/'domain.xml'), 'domain'],
                check=True, capture_output=True, timeout=30)
        manifest = {'version': 1, 'domain': name, 'uuid': identity, 'connection': 'qemu:///system',
                    'status': 'offline-not-defined-not-started', 'memory_mib': 8192, 'vcpus': 6,
                    'disk_gib': disk_gib, 'firmware_code': str(code), 'firmware_template': str(variables),
                    'access_gid': access_gid,
                    'media': fingerprints, 'passthrough': False, 'tpm': 'libvirt-managed-emulator-2.0'}
        manifest['secure_boot'] = 'offline-microsoft-keys-enrolled-runtime-not-tested'
        (stage/'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        (stage/'manifest.json').chmod(0o600)
        for path in (stage/'domain.xml', stage/'manifest.json', stage/'nvram.fd', stage/'nvram-template.fd',
                     stage/'secureboot-vars.json', stage/'system.qcow2'):
            with path.open('rb') as stream:
                os.fsync(stream.fileno())
        # Parent traversal is needed for libvirt DAC relabeling at the later first start.
        # Disk, variable store and metadata remain private. No HOME permissions change.
        stage.chmod(0o710)
        if directory.exists() or directory.is_symlink():
            raise ValueError('output appeared concurrently')
        os.rename(stage, directory)
        parent = os.open(directory.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(parent)
        finally:
            os.close(parent)
        return manifest
    finally:
        if stage.exists():
            shutil.rmtree(stage)
