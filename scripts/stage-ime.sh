#!/usr/bin/env bash
# Same Runtime component for ISO, OTA, hot deployment and local upgrades.
set -euo pipefail
[[ $# == 2 ]] || { echo 'Usage: stage-ime.sh BUILD_DIRECTORY DESTDIR' >&2; exit 2; }
build=$(realpath "$1")
mkdir -p "$2"
stage=$(realpath "$2")
DESTDIR="$stage" cmake --install "$build/input-method" --prefix /usr/local --component Runtime
# Independent launch adapters are distributed here; no application rules are
# linked into the desktop or evaluated by this deployment script.
DESTDIR="$stage" cmake --install "$build/app-launch" --prefix /usr/local --component Runtime
[[ -x "$stage/usr/local/bin/spinel-app-launch" ]]
for name in spinel-ime spinel-ime-query spinel-ime-ctl spinel-ime-try spinel-ime-speech; do
  [[ -x "$stage/usr/local/bin/$name" ]] || { echo "Incomplete IME payload: $name" >&2; exit 1; }
done
ime_deps="$(ldd "$stage/usr/local/bin/spinel-ime")"
grep -Fq 'libxkbcommon-x11' <<< "$ime_deps" || {
  echo "Incomplete IME payload: spinel-ime built without XIM support" >&2
  exit 1
}
[[ -s "$stage/usr/local/share/spinel-ime/system.spindict" ]]
[[ -s "$stage/usr/local/share/spinel-ime/english.tsv" ]]
[[ -s "$stage/usr/local/share/spinel-ime/bigrams.tsv" ]]
[[ -s "$stage/usr/local/share/spinel-ime/sources/english/LICENSE" ]]
for name in LICENSE AUTHORS PROVENANCE.md pinyin_simp.dict.yaml; do
  [[ -s "$stage/usr/local/share/spinel-ime/sources/pinyin-simp/$name" ]]
done
for name in LICENSE PROVENANCE.md modern.tsv bigrams.tsv; do
  [[ -s "$stage/usr/local/share/spinel-ime/sources/spinel-modern/$name" ]]
done
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
for name in spinel-ime-session spinel-ime-install spinel-login-setup start-spinel-desktop spinel-greeter-session spinel-install; do
  install -Dm755 "$repo/archiso/airootfs/usr/local/bin/$name" "$stage/usr/local/bin/$name"
done
install -Dm644 "$repo/archiso/airootfs/etc/greetd/config.toml" "$stage/etc/greetd/config.toml"
install -Dm644 "$repo/archiso/airootfs/etc/pam.d/greetd" "$stage/etc/pam.d/greetd"
install -Dm644 "$repo/archiso/airootfs/etc/spinelos/greeter-labwc/rc.xml" "$stage/etc/spinelos/greeter-labwc/rc.xml"
install -Dm644 "$repo/archiso/airootfs/etc/xdg/labwc/autostart" "$stage/etc/xdg/labwc/autostart"
install -Dm644 "$repo/archiso/airootfs/etc/xdg/labwc/environment" "$stage/etc/xdg/labwc/environment"
install -Dm644 "$repo/archiso/airootfs/etc/xdg/labwc/menu.xml" "$stage/etc/xdg/labwc/menu.xml"
install -Dm644 "$repo/archiso/airootfs/etc/systemd/user/spinel-session.target" "$stage/etc/systemd/user/spinel-session.target"
# Shared system policy also travels through local upgrades, dev deployment and OTA.
install -Dm644 "$repo/archiso/airootfs/etc/systemd/system-preset/00-spinel-network.preset" "$stage/etc/systemd/system-preset/00-spinel-network.preset"
install -Dm644 "$repo/archiso/airootfs/etc/xdg/mimeapps.list" "$stage/etc/xdg/mimeapps.list"
install -Dm644 "$repo/archiso/airootfs/usr/share/applications/mimeapps.list" "$stage/usr/share/applications/mimeapps.list"
install -Dm644 "$repo/archiso/airootfs/usr/share/applications/org.spinelos.WineOpen.desktop" "$stage/usr/share/applications/org.spinelos.WineOpen.desktop"
install -Dm644 "$repo/archiso/airootfs/usr/share/mime/packages/spinel-windows.xml" "$stage/usr/share/mime/packages/spinel-windows.xml"
install -Dm644 "$repo/scripts/manifest.env" "$stage/etc/spinelos/manifest.env"
