#!/usr/bin/env python3
"""CLI failures in a private, disconnected environment; never touch the desktop."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

service, control, version = sys.argv[1:]
with tempfile.TemporaryDirectory(prefix="spinel-ime-cli-") as temporary:
    root = Path(temporary)
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    env = os.environ.copy()
    env.update({"HOME": str(root), "XDG_CONFIG_HOME": str(root / "config"),
                "XDG_DATA_HOME": str(root / "data"), "XDG_RUNTIME_DIR": str(runtime),
                "WAYLAND_DISPLAY": "no-such-display", "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + str(root / "no-bus")})

    def run(program, arguments, expected):
        result = subprocess.run([program, *arguments], env=env, cwd=root, capture_output=True, text=True, timeout=5)
        assert result.returncode == expected, (arguments, result.returncode, result.stdout, result.stderr)
        return result.stdout + result.stderr

    assert "Spinel Input Method " + version in run(service, ["--version"], 0)
    assert "Wayland" in run(service, ["--help"], 0)
    assert "Wayland: unavailable" in run(service, ["--check-environment"], 3)
    run(service, ["--dictionary", str(root / "missing.spindict")], 1)
    assert "restarting" not in run(service, ["--supervise", "--dictionary", str(root / "missing.spindict")], 1)
    assert "Cannot load dictionary" in run(service, ["--supervise", "--dictionary", "--notify-failure"], 1)
    run(service, ["--page-size", "10"], 2)
    run(service, ["--log-file", str(root / "should-not-exist.log")], 2)
    run(service, ["--notify-failure"], 2)
    assert not (root / "should-not-exist.log").exists()
    run(control, ["--help"], 0)
    run(control, ["status"], 1)
    run(control, ["toggle"], 1)
    run(control, ["stop"], 1)
    run(control, ["launch", "electron-wayland", "--", "/usr/bin/true"], 1)
    run(control, ["launch", "bad-mode", "--", "/usr/bin/true"], 2)
    run(control, ["set", "page-size", "10"], 2)
    run(control, ["set", "theme", "invalid"], 2)
    assert not (root / "config").exists(), "a disconnected query changed preferences"
print("Independent CLI help, version, disconnected checks and invalid arguments passed")
