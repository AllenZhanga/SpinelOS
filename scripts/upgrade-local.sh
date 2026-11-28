#!/usr/bin/env bash
# Build and verify as the user, then apply only the reviewed local payload as root.
set -euo pipefail
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo/scripts/manifest.env"
build="$repo/build/system-upgrade"
stage_only=false
while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-only) stage_only=true; shift ;;
    --build-dir) build=${2:?}; shift 2 ;;
    --help) echo 'Usage: upgrade-local.sh [--stage-only] [--build-dir DIRECTORY]'; exit 0 ;;
    *) exit 2 ;;
  esac
done
[[ $(uname -s) == Linux && -f /etc/arch-release ]] || { echo 'Run this system upgrade in the SpinelOS host terminal, outside Distrobox.' >&2; exit 1; }
[[ $EUID != 0 ]] || { echo 'Run as your desktop user; only installation uses sudo.' >&2; exit 1; }
if [[ -f /run/.containerenv || -f /.dockerenv ]]; then echo 'Run on the host, outside a container.' >&2; exit 1; fi
cmake -S "$repo/desktop" -B "$build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build" -j4
ctest --test-dir "$build" --output-on-failure
mkdir -p "$repo/build"
payload=$(mktemp -d "$repo/build/system-upgrade-stage.XXXXXX")
trap 'rm -rf "$payload"' EXIT
bash "$repo/scripts/stage-ime.sh" "$build" "$payload"
for name in "${SPINEL_NATIVE_BINS[@]}"; do install -Dm755 "$build/$name" "$payload/usr/local/bin/$name"; done
for name in "${SPINEL_HELPER_BINS[@]}"; do
  install -Dm755 "$repo/archiso/airootfs/usr/local/bin/$name" "$payload/usr/local/bin/$name"
done
mkdir -p "$payload/usr/local/share/spinel-shell/ui" "$payload/etc/spinelos"
cp -a "$repo/desktop/ui/." "$payload/usr/local/share/spinel-shell/ui/"
printf '0.1.%s-%s\n' "$(git -C "$repo" rev-list --count HEAD)" "$(git -C "$repo" rev-parse --short HEAD)" > "$payload/etc/spinelos/version"
if [[ $stage_only == true ]]; then
  trap - EXIT
  echo "Verified upgrade payload: $payload"
  exit 0
fi
sudo bash "$payload/usr/local/bin/spinel-ime-install" --source "$payload"
echo 'SpinelOS components updated. Fcitx packages removed. Reboot to enter the new default input session.'
