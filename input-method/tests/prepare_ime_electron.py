#!/usr/bin/env python3
"""Make a test-only copy of a caller-supplied Electron runtime, with our own app.

No installed application code, profiles or credentials are copied. The runtime
binary and its sandbox/fuse settings are preserved. Never run this output as a
normal application: the launcher disables sandboxing for isolated headless tests.
"""

import argparse
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import struct


def pack_probe(source, destination):
    # ASAR stores two little-endian Chromium Pickles, then concatenated files.
    # Format: https://github.com/electron/asar/blob/main/src/disk.ts
    files, chunks, offset = {}, [], 0
    for path in sorted(source.iterdir()):
        if not path.is_file():
            raise ValueError("probe archive only accepts flat regular files")
        data = path.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        files[path.name] = {"size": len(data), "offset": str(offset), "integrity": {
            "algorithm": "SHA256", "hash": digest, "blockSize": 4194304, "blocks": [digest]}}
        chunks.append(data)
        offset += len(data)
    header = json.dumps({"files": files}, separators=(",", ":")).encode()
    payload = struct.pack("<I", len(header)) + header
    payload += b"\0" * (-len(payload) % 4)
    header_pickle = struct.pack("<I", len(payload)) + payload
    destination.write_bytes(struct.pack("<II", 4, len(header_pickle)) + header_pickle + b"".join(chunks))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--executable", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    executable, output = args.executable.resolve(strict=True), args.output.resolve()
    source = executable.parent
    if output == source or output.is_relative_to(source) or source.is_relative_to(output):
        raise ValueError("test output must be separate from the installed runtime")
    marker = output / ".spinel-ime-test-runtime"
    if output.exists() and not marker.is_file():
        raise ValueError("refusing to overwrite a directory not created by this tool")
    output.mkdir(parents=True, exist_ok=True)
    marker.touch()
    runtime = output / "spinel-ime-electron-probe"
    shutil.copy2(executable, runtime)
    for path in source.iterdir():
        if path == executable or not path.is_file():
            continue
        if path.suffix in (".pak", ".bin", ".dat", ".so") or ".so." in path.name or path.name in (
                "browser_crashpad_handler", "LICENSE", "LICENSES.chromium.html", "version", "vk_swiftshader_icd.json"):
            shutil.copy2(path, output / path.name)
    if (source / "locales").is_dir():
        shutil.copytree(source / "locales", output / "locales", dirs_exist_ok=True)
    resources = output / "resources"
    resources.mkdir(exist_ok=True)
    pack_probe(Path(__file__).parent / "electron", resources / "app.asar")
    launcher = output / "run-probe"
    launcher.write_text('#!/bin/sh\nif [ -n "${SPINEL_IME_TEST_CONTROL_TOOL:-}" ]; then\nexec "$SPINEL_IME_TEST_CONTROL_TOOL" launch electron-wayland -- ' + shlex.quote(str(runtime)) +
        ' --disable-gpu --no-sandbox --password-store=basic --user-data-dir="${XDG_RUNTIME_DIR:?}/electron-profile" "$@"\nfi\nexec ' + shlex.quote(str(runtime)) +
        ' --ozone-platform=wayland --enable-wayland-ime --wayland-text-input-version=3 --disable-gpu --no-sandbox'
        ' --password-store=basic --user-data-dir="${XDG_RUNTIME_DIR:?}/electron-profile" "$@"\n')
    launcher.chmod(0o700)
    x11 = output / "run-probe-x11"
    x11.write_text('#!/bin/sh\nif [ "${SPINEL_IME_TEST_GTK3_ADAPTER:-}" = 1 ] && [ -n "${SPINEL_IME_TEST_CONTROL_TOOL:-}" ]; then\nexec "$SPINEL_IME_TEST_CONTROL_TOOL" launch electron-x11 --gtk-cache "${GTK_IM_MODULE_FILE:?}" -- ' + shlex.quote(str(runtime)) +
        ' --disable-gpu --no-sandbox --password-store=basic --user-data-dir="${XDG_RUNTIME_DIR:?}/electron-profile-x11" "$@"\nfi\nexport GDK_BACKEND=x11 XMODIFIERS=@im=spinel\n'
        'if [ "${SPINEL_IME_TEST_GTK3_ADAPTER:-}" = 1 ]; then export GTK_IM_MODULE=spinel SPINEL_IME_GTK3_DIRECT_KEYS=1; else export GTK_IM_MODULE=xim; fi\nexec ' + shlex.quote(str(runtime)) +
        ' --ozone-platform=x11 --gtk-version=3 --disable-gpu --no-sandbox'
        ' --password-store=basic --user-data-dir="${XDG_RUNTIME_DIR:?}/electron-profile-x11" "$@"\n')
    x11.chmod(0o700)
    print(launcher)


if __name__ == "__main__":
    main()
