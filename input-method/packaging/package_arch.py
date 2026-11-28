#!/usr/bin/env python3
"""Build a native Arch preview package from a local standalone source archive."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--archive", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
archive = args.archive.resolve(strict=True)
match = re.fullmatch(r"spinel-ime-([0-9]+\.[0-9]+\.[0-9]+)-Source\.tar\.gz", archive.name)
if not match:
    raise SystemExit("expected a local spinel-ime-X.Y.Z-Source.tar.gz archive")
if not shutil.which("makepkg"):
    raise SystemExit("makepkg is required on the Arch build machine")
version = match.group(1)
template = (Path(__file__).parent / "arch/PKGBUILD.in").read_text()
template = re.sub(r"^pkgver=.*$", "pkgver=" + version, template, flags=re.MULTILINE)
digest = hashlib.sha256(archive.read_bytes()).hexdigest()
recipe = template.replace("@SOURCE_FILENAME@", archive.name).replace("@SOURCE_SHA256@", digest)
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="spinel-ime-arch-") as temporary:
    build = Path(temporary)
    shutil.copy2(archive, build / archive.name)
    (build / "PKGBUILD").write_text(recipe)
    # No dependency installation or privilege escalation; makepkg checks the
    # build machine's existing dependencies and verifies the archive checksum.
    subprocess.run(["makepkg", "--cleanbuild", "--noconfirm"], cwd=build, check=True)
    packages = list(build.glob("spinel-ime-" + version + "-1-*.pkg.tar.*"))
    if not packages:
        raise RuntimeError("makepkg did not produce the expected package")
    for package in packages:
        target = output / package.name
        shutil.copy2(package, target)
        print(target)
    (output / "PKGBUILD").write_text(recipe)
    (output / (archive.name + ".sha256")).write_text(digest + "  " + archive.name + "\n")
