#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "${ROOT_DIR}/scripts/manifest.env"

QUICK=0
FAST=0
for arg in "$@"; do
  case "${arg}" in
    --quick) QUICK=1 ;;
    --fast) FAST=1 ;;
    -h|--help)
      echo "Usage: ./scripts/check.sh [--quick | --fast]"
      echo "  --quick   Skip Docker C++20 build & ctest (run JS, bash, manifest, and Go relay checks only)"
      echo "  --fast    Build Release targets and run fast CTest unit tests only (-j4 -LE slow)"
      exit 0
      ;;
    *)
      echo "Unknown option: ${arg}" >&2
      exit 1
      ;;
  esac
done

echo "==> [1/5] Checking UI JS syntax & unit tests..."
if command -v node >/dev/null 2>&1; then
  for f in "${ROOT_DIR}"/desktop/ui/js/*.js; do
    node --check "${f}"
  done
  if compgen -G "${ROOT_DIR}/desktop/ui/tests/*.test.mjs" >/dev/null; then
    node --test "${ROOT_DIR}"/desktop/ui/tests/*.test.mjs
  fi
else
  echo "ERROR: node is required for JS syntax and unit validation" >&2
  exit 1
fi

echo "==> [2/5] Checking shell script syntax..."
for f in \
  "${ROOT_DIR}"/scripts/*.sh \
  "${ROOT_DIR}/docker/build-inside-container.sh" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/start-spinel-desktop" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-login-setup" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-ime-install" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-install" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-update" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-wine" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-proton" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-pkg" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-lock" \
  "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-screenshot"; do
  bash -n "${f}"
done

echo "==> [3/5] Verifying multi-target manifest consistency..."
for helper in spinel-windows spinel-dual-boot spinel-windows-setup spinel-windows-stage spinel-windows-deploy; do
  python3 -c 'import ast,sys; ast.parse(open(sys.argv[1]).read())' "${ROOT_DIR}/archiso/airootfs/usr/local/bin/${helper}"
done
python3 -c 'import ast,sys; ast.parse(open(sys.argv[1]).read())' "${ROOT_DIR}/app-launch/src/spinel-app-launch.py"
consistency_errors=0
require_token() {
  local file="$1"
  local token="$2"
  if ! grep -Fq "${token}" "${file}"; then
    echo "MISSING '${token}' in ${file#${ROOT_DIR}/}" >&2
    consistency_errors=1
  fi
}

for bin in "${SPINEL_NATIVE_BINS[@]}"; do
  require_token "${ROOT_DIR}/desktop/CMakeLists.txt" "add_executable(${bin}"
  require_token "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-install" "${bin}"
  require_token "${ROOT_DIR}/archiso/airootfs/usr/local/bin/spinel-update" "${bin}"
done

for file in \
  docker/build-inside-container.sh \
  archiso/airootfs/usr/local/bin/spinel-install \
  archiso/airootfs/usr/local/bin/spinel-update \
  scripts/dev-deploy.sh \
  scripts/release-ota.sh \
  scripts/stage-ime.sh \
  scripts/upgrade-local.sh; do
  require_token "${ROOT_DIR}/${file}" "manifest.env"
done

for bin in "${SPINEL_IME_NATIVE_BINS[@]}"; do
  require_token "${ROOT_DIR}/input-method/CMakeLists.txt" "add_executable(${bin}"
done
for file in docker/build-inside-container.sh scripts/dev-deploy.sh scripts/release-ota.sh; do
  require_token "${ROOT_DIR}/${file}" "stage-ime.sh"
done
for file in scripts/dev-deploy.sh archiso/airootfs/usr/local/bin/spinel-update; do
  require_token "${ROOT_DIR}/${file}" "spinel-ime-install"
done
for helper in "${SPINEL_HELPER_BINS[@]}" "${SPINEL_SESSION_SCRIPTS[@]}"; do
  [[ -f "${ROOT_DIR}/archiso/airootfs/usr/local/bin/${helper}" ]] || {
    echo "MISSING helper/script archiso/airootfs/usr/local/bin/${helper}" >&2
    consistency_errors=1
  }
done
for df in "${SPINEL_DESKTOP_FILES[@]}"; do
  [[ -f "${ROOT_DIR}/archiso/airootfs/usr/share/applications/${df}" ]] || {
    echo "MISSING desktop file ${df}" >&2
    consistency_errors=1
  }
done
for svg in "${SPINEL_ICON_SVGS[@]}"; do
  [[ -f "${ROOT_DIR}/archiso/airootfs/usr/share/icons/hicolor/scalable/apps/${svg}" ]] || {
    echo "MISSING icon svg ${svg}" >&2
    consistency_errors=1
  }
done
for dir_spec in "${SPINEL_FULL_DIR_SPECS[@]}"; do
  IFS='|' read -r src_rel _ _ <<< "${dir_spec}"
  [[ -d "${ROOT_DIR}/${src_rel}" ]] || {
    echo "MISSING full dir ${src_rel}" >&2
    consistency_errors=1
  }
done
for file_spec in "${SPINEL_FULL_FILE_SPECS[@]}"; do
  IFS='|' read -r src_rel _ _ _ <<< "${file_spec}"
  [[ -f "${ROOT_DIR}/${src_rel}" ]] || {
    echo "MISSING full file ${src_rel}" >&2
    consistency_errors=1
  }
done
for pkg in "${SPINEL_REQUIRED_IME_PKGS[@]}" "${SPINEL_APP_RUNTIME_PKGS[@]}" "${SPINEL_FULL_SYSTEM_PKGS[@]}" podman distrobox; do
  if ! grep -Eq "^[[:space:]]*${pkg}([[:space:]]|$)" "${ROOT_DIR}/archiso/packages.custom.x86_64"; then
    echo "MISSING package '${pkg}' in archiso/packages.custom.x86_64" >&2
    consistency_errors=1
  fi
done

if [[ "${consistency_errors}" -ne 0 ]]; then
  echo "ERROR: Multi-end manifest consistency check failed!" >&2
  exit 1
fi

echo "==> [4/5] Running Go relay tests (server/spinel-relay)..."
if command -v go >/dev/null 2>&1; then
  (cd "${ROOT_DIR}/server/spinel-relay" && go test ./...)
else
  echo "SKIP: go compiler not found in host PATH"
fi

if [[ "${QUICK}" -eq 1 ]]; then
  echo "==> [5/5] Quick mode enabled; skipping Docker C++20 build + ctest."
  exit 0
fi

CTEST_ARGS="-j4 --output-on-failure"
if [[ "${FAST}" -eq 1 ]]; then
  CTEST_ARGS="-j4 -LE slow --output-on-failure"
fi

echo "==> [5/5] Running Docker C++20 Release build + CTest suites..."
docker run --rm --platform linux/amd64 \
  -v "${ROOT_DIR}:/workspace" \
  -w /workspace \
  spinelos-builder \
  bash -c "cmake -S desktop -B build/linux-amd64 -DCMAKE_BUILD_TYPE=Release && cmake --build build/linux-amd64 -j4 && ctest --test-dir build/linux-amd64 ${CTEST_ARGS}"

echo "All SpinelOS checks passed cleanly!"
