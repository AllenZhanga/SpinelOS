#!/usr/bin/env python3
"""Run the real input-method/text-input chain in an isolated headless labwc."""

import argparse
import os
from pathlib import Path
import shlex
import signal
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for name in ("labwc", "service", "client", "compiler", "fixture"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--dictionary")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="spinel-ime-wayland-") as temporary:
        root = Path(temporary)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        config = root / "config"
        config.mkdir()
        (config / "rc.xml").write_text("<?xml version='1.0'?><labwc_config><keyboard><default/></keyboard></labwc_config>\n")
        (config / "autostart").touch()
        (config / "environment").touch()
        dictionary = Path(args.dictionary).resolve() if args.dictionary else root / "system.spindict"
        if not args.dictionary:
            subprocess.run([args.compiler, "--dictionary", args.fixture, "--compile", str(dictionary)], check=True)
        status = root / "status"
        runner = root / "run.sh"
        command = shlex.join([str(Path(args.client).resolve()), str(Path(args.service).resolve()), str(dictionary)])
        runner.write_text("#!/bin/sh\n" + command + "\nresult=$?\nprintf '%s' \"$result\" > " + shlex.quote(str(status)) + "\nexit \"$result\"\n")
        runner.chmod(0o700)
        environment = os.environ.copy()
        environment.update({"XDG_RUNTIME_DIR": str(runtime), "XDG_CONFIG_HOME": str(config),
                            "XDG_CONFIG_DIRS": str(config), "WLR_BACKENDS": "headless", "WLR_RENDERER": "pixman"})
        environment.pop("WAYLAND_DISPLAY", None)
        environment.pop("DISPLAY", None)
        process = subprocess.Popen([args.labwc, "-C", str(config), "-S", str(runner)], env=environment, start_new_session=True)
        try:
            process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            raise RuntimeError("headless input-method test timed out") from None
        if not status.exists():
            raise RuntimeError("labwc exited before running the input-method test")
        result = int(status.read_text())
        if process.returncode or result:
            raise SystemExit(result or process.returncode)


if __name__ == "__main__":
    main()
