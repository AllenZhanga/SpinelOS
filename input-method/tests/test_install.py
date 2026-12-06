#!/usr/bin/env python3
"""Stage and uninstall this build in a temporary DESTDIR, without privileges."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cmake, build, prefix, bindir, datadir = sys.argv[1:6]
adapters = [Path(path) for path in sys.argv[6:]]
assert all(not path.is_absolute() and ".." not in path.parts for path in adapters), adapters
build = Path(build)
with tempfile.TemporaryDirectory(prefix="spinel-ime-install-") as temporary:
    stage = Path(temporary)
    env = dict(os.environ, DESTDIR=str(stage))
    subprocess.run([cmake, "--install", str(build)], env=env, check=True, timeout=30)
    install_root = stage / prefix.lstrip("/")
    for name in ("spinel-ime", "spinel-ime-query", "spinel-ime-ctl", "spinel-ime-try", "spinel-ime-speech"):
        executable = stage / bindir.lstrip("/") / name
        assert executable.is_file() and os.access(executable, os.X_OK), executable
        subprocess.run([str(executable), "--help"], env=env, check=True, capture_output=True, timeout=5)
    assert (stage / datadir.lstrip("/") / "licenses/spinel-ime/LICENSE").is_file()
    assert (stage / datadir.lstrip("/") / "doc/spinel-ime/docs/RUNTIME.md").is_file()
    assert (stage / datadir.lstrip("/") / "doc/spinel-ime/docs/DAILY_USE.md").is_file()
    for adapter in adapters:
        assert (install_root / adapter).is_file(), ("adapter escaped installation prefix", adapter)
    # Resolve the installed data directory without connecting to any desktop.
    dictionary = stage / datadir.lstrip("/") / "spinel-ime/system.spindict"
    if dictionary.is_file():
        # Verify the real shipped data before substituting the small fixture.
        for spelling, expected in (("nh", "你好"), ("srf", "输入法"), ("zg", "中国")):
            output = subprocess.run([str(stage / bindir.lstrip("/") / "spinel-ime-query"),
                                     "--binary", str(dictionary), "--query", spelling],
                                    check=True, capture_output=True, text=True, timeout=5)
            assert expected in output.stdout, (spelling, output.stdout)
        sources = dictionary.parent / "sources/pinyin-simp"
        assert all((sources / name).is_file() for name in ("LICENSE", "AUTHORS", "PROVENANCE.md", "pinyin_simp.dict.yaml"))
    dictionary.parent.mkdir(parents=True, exist_ok=True)
    query = stage / bindir.lstrip("/") / "spinel-ime-query"
    subprocess.run([str(query), "--dictionary", str(Path(__file__).parent / "data/ime_wayland_fixture.tsv"),
                    "--compile", str(dictionary)], check=True, timeout=5)
    isolated = dict(env, HOME=str(stage / "home"), XDG_DATA_HOME=str(stage / "home/data"),
                    XDG_CONFIG_HOME=str(stage / "home/config"), XDG_RUNTIME_DIR=str(stage / "runtime"),
                    WAYLAND_DISPLAY="no-such-display", DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(stage / "no-bus"))
    (stage / "runtime").mkdir(mode=0o700)
    service = stage / bindir.lstrip("/") / "spinel-ime"
    result = subprocess.run([str(service), "--no-learning", "--no-control"], env=isolated, capture_output=True, text=True, timeout=5)
    assert result.returncode == 75 and "Cannot connect to Wayland display" in result.stderr, (
        "installed dictionary was not resolved before the disconnected Wayland check", result.stderr)
    override = Path(isolated["XDG_DATA_HOME"]) / "spinel-ime/system.spindict"
    override.parent.mkdir(parents=True)
    override.write_bytes(b"invalid user dictionary")
    result = subprocess.run([str(service), "--no-learning", "--no-control"], env=isolated, capture_output=True, text=True, timeout=5)
    assert result.returncode == 1 and "Cannot load dictionary" in result.stderr, "user dictionary did not override installed data"
    user_data = install_root / "unmanaged-data/keep.txt"
    user_data.parent.mkdir(parents=True)
    user_data.write_text("preserve unrelated files")
    subprocess.run([cmake, "-P", str(build / "uninstall.cmake")], env=env, check=True, timeout=15)
    for name in ("spinel-ime", "spinel-ime-query", "spinel-ime-ctl", "spinel-ime-try"):
        assert not (stage / bindir.lstrip("/") / name).exists(), name
    for adapter in adapters:
        assert not (install_root / adapter).exists(), ("adapter survived uninstall", adapter)
    assert user_data.read_text() == "preserve unrelated files"
    assert override.read_bytes() == b"invalid user dictionary", "uninstall removed user data"
print("Staged independent installation and uninstall passed; unrelated data preserved")
