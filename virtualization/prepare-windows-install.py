#!/usr/bin/env python3
"""Prepare an offline, file-backed Windows installer; never starts libvirt or a guest."""
import argparse
import grp
import json
import os
import subprocess
import sys
from install_profile import prepare


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--directory', required=True)
    parser.add_argument('--windows-iso', required=True)
    parser.add_argument('--virtio-iso', required=True)
    parser.add_argument('--firmware-directory', default='/usr/share/qemu/firmware')
    parser.add_argument('--name', default='spinel-win11')
    parser.add_argument('--windows-sha256')
    parser.add_argument('--virtio-sha256')
    parser.add_argument('--access-group', help='Existing QEMU runtime group; does not modify account memberships')
    args = parser.parse_args()
    os.umask(0o077)
    os.nice(19)
    try:
        result = prepare(args.directory, args.windows_iso, args.virtio_iso, args.firmware_directory,
                         args.name, args.windows_sha256, args.virtio_sha256,
                         access_gid=grp.getgrnam(args.access_group).gr_gid if args.access_group else None)
        print(json.dumps(result, indent=2))
        return 0
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
