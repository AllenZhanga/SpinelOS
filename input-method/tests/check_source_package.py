#!/usr/bin/env python3
"""Verify a standalone source archive outside the repository and desktop profile."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--archive", type=Path, required=True)
parser.add_argument("--labwc", help="Optional compositor for a private headless startup smoke test")
args = parser.parse_args()
archive = args.archive.resolve(strict=True)
cmake = shutil.which("cmake")
if not cmake:
    raise SystemExit("cmake is required")

with tempfile.TemporaryDirectory(prefix="spinel-ime-source-") as temporary:
    root = Path(temporary)
    with tarfile.open(archive) as package:
        package.extractall(root / "source", filter="data")
    sources = list((root / "source").iterdir())
    assert len(sources) == 1 and (sources[0] / "CMakeLists.txt").is_file(), "archive has no standalone project root"
    source = sources[0]
    build = root / "build"
    prefix = root / "installed prefix"
    subprocess.run([cmake, "-S", str(source), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_INSTALL_PREFIX=" + str(prefix), "-DSPINEL_IME_BUILD_TESTS=OFF"], check=True)
    subprocess.run([cmake, "--build", str(build), "-j4"], check=True)
    subprocess.run([cmake, "--install", str(build)], check=True)
    service = prefix / "bin/spinel-ime"
    dependencies = subprocess.check_output(["ldd", str(service)], text=True)
    assert not any(name in dependencies for name in ("libgtk-", "libgtk-4", "libwebkit", "libvte", "libQt")), dependencies
    print("PASS standalone runtime has no GTK, Qt, WebKit, VTE or desktop-component dependency", flush=True)
    subprocess.run([str(service), "--version"], check=True)
    dictionary = prefix / "share/spinel-ime/system.spindict"
    assert dictionary.is_file(), "default package lacks its dictionary"
    for spelling, expected in (("nh", "你好"), ("srf", "输入法"), ("zg", "中国"),
                               ("shurf", "输入法"), ("shurfa", "输入法"), ("zhg", "中国")):
        output = subprocess.check_output([str(prefix / "bin/spinel-ime-query"), "--binary", str(dictionary),
                                          "--query", spelling], text=True)
        assert expected in output, (spelling, output)
    env = os.environ.copy()
    for name in ("HOME", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"):
        directory = root / name.lower()
        directory.mkdir(mode=0o700)
        env[name] = str(directory)
    env["XDG_CONFIG_DIRS"] = env["XDG_CONFIG_HOME"]
    env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + str(root / "no-bus")
    for name in ("DISPLAY", "WAYLAND_DISPLAY", "SPINEL_IME_TRACE_FLOW", "SPINEL_IME_TRACE_XIM"):
        env.pop(name, None)
    env["WAYLAND_DISPLAY"] = "no-such-display"
    checked = subprocess.run([str(service), "--check-environment"], env=env, capture_output=True, text=True, timeout=5)
    assert checked.returncode == 3, checked
    if args.labwc:
        config = Path(env["XDG_CONFIG_HOME"])
        (config / "rc.xml").write_text("<labwc_config><keyboard><default/></keyboard></labwc_config>\n")
        for name in ("autostart", "environment"):
            (config / name).touch()
        env.pop("WAYLAND_DISPLAY")
        env.update({"WLR_BACKENDS": "headless", "WLR_RENDERER": "pixman"})
        command = shlex.join([str(service), "--no-control", "--no-learning", "--exit-after-ms", "300"])
        started = subprocess.run([args.labwc, "-C", str(config), "-S", command], env=env,
                                 capture_output=True, text=True, timeout=10)
        assert started.returncode == 0 and "Spinel input service ready" in started.stderr, (started.stdout, started.stderr)
        log = root / "logs/session.log"
        supervised = shlex.join([str(service), "--supervise", "--log-file", str(log), "--notify-failure",
                                 "--no-control", "--no-learning", "--exit-after-ms", "300"])
        recorded = subprocess.run([args.labwc, "-C", str(config), "-S", supervised], env=env,
                                  capture_output=True, text=True, timeout=10)
        assert recorded.returncode == 0 and 'Spinel input service ready' in log.read_text(), (recorded.stdout, recorded.stderr)
        assert 'Input service stopped' in log.read_text() and log.stat().st_mode & 0o777 == 0o600
        print("PASS installed service starts with prefix-relative data, no session D-Bus and no Spinel desktop", flush=True)
    personal = Path(env["XDG_DATA_HOME"]) / "spinel-ime/keep.txt"
    personal.parent.mkdir(parents=True)
    personal.write_text("unmanaged personal data")
    subprocess.run([cmake, "--build", str(build), "--target", "uninstall"], check=True)
    assert not service.exists() and not dictionary.exists(), "uninstall left managed runtime data"
    assert personal.read_text() == "unmanaged personal data", "uninstall removed external personal data"
    print("PASS source archive builds, installs and uninstalls outside the repository", flush=True)
