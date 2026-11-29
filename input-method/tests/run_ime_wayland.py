#!/usr/bin/env python3
"""Run the real input-method/text-input chain in an isolated headless labwc."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import tempfile
from xml.sax.saxutils import escape


def main():
    parser = argparse.ArgumentParser()
    for name in ("labwc", "service", "client", "compiler", "fixture"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--dictionary")
    parser.add_argument("--probe")
    parser.add_argument("--system-probe")
    parser.add_argument("--editor-xim", action="store_true")
    parser.add_argument("--daily-editing", action="store_true")
    parser.add_argument("--gtk3-module")
    parser.add_argument("--gtk3-xim-module")
    parser.add_argument("--control-tool")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="spinel-ime-wayland-") as temporary:
        root = Path(temporary)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        config = root / "config"
        config.mkdir()
        home = root / "home"
        home.mkdir()
        (config / "rc.xml").write_text("<?xml version='1.0'?><labwc_config><keyboard><default/></keyboard></labwc_config>\n")
        (config / "autostart").touch()
        (config / "environment").touch()
        dictionary = Path(args.dictionary).resolve() if args.dictionary else root / "system.spindict"
        if not args.dictionary:
            subprocess.run([args.compiler, "--dictionary", args.fixture, "--compile", str(dictionary)], check=True)
        status = root / "status"
        runner = root / "run.sh"
        arguments = [str(Path(args.client).resolve()), str(Path(args.service).resolve()), str(dictionary)]
        if args.probe:
            arguments.append(str(Path(args.probe).resolve()))
        if args.system_probe:
            arguments.append(str(Path(args.system_probe).resolve()))
        if args.editor_xim:
            arguments.append("xim")
        if args.daily_editing:
            if args.editor_xim: raise ValueError("daily editing targets native Wayland only")
            arguments.append("daily")
        command = shlex.join(arguments)
        runner.write_text("#!/bin/sh\n" + command + "\nresult=$?\nprintf '%s' \"$result\" > " + shlex.quote(str(status)) + "\nexit \"$result\"\n")
        runner.chmod(0o700)
        # A private activation trap proves status clients never auto-start an
        # input backend merely by asking whether it is running.
        data = root / "data"
        services = data / "dbus-1/services"
        services.mkdir(parents=True)
        marker = runtime / "unexpected-input-autostart"
        trap = root / "activation-trap.sh"
        trap.write_text("#!/bin/sh\n: > " + shlex.quote(str(marker)) + "\n")
        (services / "org.spinelos.InputMethod1.service").write_text(
            "[D-BUS Service]\nName=org.spinelos.InputMethod1\nExec=" + shlex.join(["/bin/sh", str(trap)]) + "\n")
        environment = os.environ.copy()
        environment.update({"HOME": str(home), "XDG_RUNTIME_DIR": str(runtime), "XDG_CONFIG_HOME": str(config),
                            "XDG_DATA_HOME": str(data), "SPINEL_IME_AUTOSTART_MARKER": str(marker),
                            "XDG_CONFIG_DIRS": str(config), "XDG_CACHE_HOME": str(root / "cache"),
                            "WLR_BACKENDS": "headless", "WLR_RENDERER": "pixman", "GSETTINGS_BACKEND": "memory",
                            "GDK_BACKEND": "wayland", "GSK_RENDERER": "cairo",
                            "NO_AT_BRIDGE": "1", "GTK_A11Y": "test", "GDK_DEBUG": "no-portals"})
        environment["GIO_USE_VFS"] = "local"
        # Exercise automatic native GTK input selection, as in the desktop
        # session, rather than masking regressions with a Wayland-only override.
        environment.pop("GTK_IM_MODULE", None)
        if args.control_tool:
            environment["SPINEL_IME_TEST_CONTROL_TOOL"] = str(Path(args.control_tool).resolve())
        if args.gtk3_module:
            if not args.gtk3_xim_module:
                raise RuntimeError("the GTK3 adapter test requires the system XIM transport")
            cache = root / "gtk3-immodules.cache"
            # Test-only module registry: no writes to GTK's system module cache.
            def quoted(path):
                return '"' + str(Path(path).resolve()).replace('\\', '\\\\').replace('"', '\\"') + '"'
            cache.write_text(quoted(args.gtk3_module) + '\n"spinel" "Spinel Input Method" "spinel-ime" "" "zh"\n\n' +
                             quoted(args.gtk3_xim_module) + '\n"xim" "X Input Method" "gtk30" "" "ko:ja:th:zh"\n')
            environment["GTK_IM_MODULE_FILE"] = str(cache)
            environment["SPINEL_IME_TEST_GTK3_ADAPTER"] = "1"
        environment.pop("WAYLAND_DISPLAY", None)
        environment.pop("DISPLAY", None)
        bus = shutil.which("dbus-run-session")
        if not bus:
            raise RuntimeError("dbus-run-session is required for an isolated test bus")
        # Only our activation trap belongs to this private test bus. Loading
        # the system service directories can launch portals/keyrings and mount
        # a document FUSE filesystem inside the temporary runtime directory.
        bus_config = root / "session-bus.conf"
        bus_config.write_text('<busconfig><type>session</type><auth>EXTERNAL</auth>'
            '<listen>unix:tmpdir=' + escape(str(runtime)) + '</listen>'
            '<servicedir>' + escape(str(services)) + '</servicedir>'
            '<policy context="default"><allow send_destination="*"/>'
            '<allow receive_sender="*"/><allow own="*"/></policy></busconfig>')
        process = subprocess.Popen([bus, "--config-file=" + str(bus_config), "--", args.labwc, "-C", str(config), "-S", str(runner)], env=environment, start_new_session=True)
        try:
            process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            raise RuntimeError("headless input-method test timed out") from None
        finally:
            # D-Bus-activated helpers can outlive the compositor. Only terminate
            # this test's private process group, never the desktop session.
            try:
                os.killpg(process.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        if not status.exists():
            raise RuntimeError("labwc exited before running the input-method test")
        result = int(status.read_text())
        if process.returncode or result:
            raise SystemExit(result or process.returncode)


if __name__ == "__main__":
    main()
