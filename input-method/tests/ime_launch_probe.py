#!/usr/bin/env python3
"""Inspect only the launcher-owned environment in the isolated control test."""
import os
from pathlib import Path
import sys

mode, output, literal = sys.argv[1:4]
if mode == "gtk-wayland":
    assert os.environ.get("GDK_BACKEND") == "wayland"
    assert os.environ.get("GTK_IM_MODULE") == "wayland"
else:
    assert "GDK_BACKEND" not in os.environ
    assert "GTK_IM_MODULE" not in os.environ
assert "GTK_IM_MODULE_FILE" not in os.environ
assert "SPINEL_IME_GTK3_DIRECT_KEYS" not in os.environ
assert "XMODIFIERS" not in os.environ
expected = [] if mode == "gtk-wayland" else [
    "--ozone-platform=wayland", "--enable-wayland-ime", "--wayland-text-input-version=3"]
assert sys.argv[4:] == expected
Path(output).write_text(literal)
