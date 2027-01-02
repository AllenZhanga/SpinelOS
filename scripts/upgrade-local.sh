#!/usr/bin/env bash
# Build runtime components as the user; full regression testing is opt-in.
set -euo pipefail
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo/scripts/manifest.env"
build="$repo/build/system-upgrade"
stage_only=false
verify=false
password_login=false
while [[ $# -gt 0 ]]; do
  case "$1" in
    --verify) verify=true; shift ;;
    --password-login) password_login=true; shift ;;
    --stage-only) stage_only=true; shift ;;
    --build-dir) build=${2:?}; shift 2 ;;
    --help)
      echo 'Usage: upgrade-local.sh [--verify] [--stage-only] [--password-login] [--build-dir DIRECTORY]'
      echo 'Default: incrementally build and install runtime components, without compiling or running tests.'
      echo '  --password-login  Use authenticated console login and unlock the login keyring at the next login.'
      echo '  --verify      Build all targets and pass the full CTest suite before staging or installation.'
      echo '  --stage-only  Prepare a payload without installing it; combine with --verify for acceptance testing.'
      exit 0 ;;
    *) exit 2 ;;
  esac
done
[[ $(uname -s) == Linux && -f /etc/arch-release ]] || { echo 'Run this system upgrade in the SpinelOS host terminal, outside Distrobox.' >&2; exit 1; }
[[ $EUID != 0 ]] || { echo 'Run as your desktop user; only installation uses sudo.' >&2; exit 1; }
if [[ -f /run/.containerenv || -f /.dockerenv ]]; then echo 'Run on the host, outside a container.' >&2; exit 1; fi
cmake -S "$repo/desktop" -B "$build" -DCMAKE_BUILD_TYPE=Release
if [[ $verify == true ]]; then
  cmake --build "$build" -j4
  ctest --test-dir "$build" -j"$(nproc)" --output-on-failure
else
  echo '==> Building runtime components only (use --verify for full regression testing).'
  # The dictionary is an ALL target, not a dependency of the IME executable.
  # Build it explicitly so a fresh build has the same complete Runtime payload.
  cmake --build "$build" -j4 --target \
    "${SPINEL_NATIVE_BINS[@]}" "${SPINEL_IME_NATIVE_BINS[@]}" spinel-ime-dictionary
fi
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
install -Dm644 "$repo/scripts/manifest.env" "$payload/etc/spinelos/manifest.env"
for rel in \
  etc/systemd/timesyncd.conf.d/50-spinelos-ntp.conf \
  etc/pacman.d/hooks/99-spinelos-fonts.hook \
  etc/fonts/conf.d/75-spinel-fonts.conf \
  etc/xdg/labwc/menu.xml; do
  if [[ -f "$repo/archiso/airootfs/$rel" ]]; then
    install -Dm644 "$repo/archiso/airootfs/$rel" "$payload/$rel"
  fi
done
bash "$repo/scripts/source-version.sh" "$repo" > "$payload/etc/spinelos/version"
if [[ $stage_only == true ]]; then
  trap - EXIT
  if [[ $verify == true ]]; then
    echo "Verified upgrade payload: $payload"
  else
    echo "Staged upgrade payload (full tests not requested): $payload"
  fi
  exit 0
fi
login_args=()
if [[ $password_login == true ]]; then login_args+=(--password-login); fi
sudo bash "$payload/usr/local/bin/spinel-ime-install" --source "$payload" "${login_args[@]}"
echo 'SpinelOS components updated. Reboot if system login or core services changed.'
