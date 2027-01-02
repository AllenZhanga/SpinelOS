#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

SPINEL_ISO_SKIP_TESTS="${SPINEL_ISO_SKIP_TESTS:-0}"
SPINEL_ISO_SKIP_TESTS_SET=0
SPINEL_ISO_FAST="${SPINEL_ISO_FAST:-0}"
SPINEL_ISO_CLEAN_BUILD="${SPINEL_ISO_CLEAN_BUILD:-0}"
SPINEL_ISO_CTEST_JOBS="${SPINEL_ISO_CTEST_JOBS:-4}"
SPINEL_ISO_ZSTD_LEVEL="${SPINEL_ISO_ZSTD_LEVEL:-}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --skip-tests)
      SPINEL_ISO_SKIP_TESTS=1
      SPINEL_ISO_SKIP_TESTS_SET=1
      shift
      ;;
    --with-tests)
      SPINEL_ISO_SKIP_TESTS=0
      SPINEL_ISO_SKIP_TESTS_SET=1
      shift
      ;;
    --fast)
      SPINEL_ISO_FAST=1
      if [[ "${SPINEL_ISO_SKIP_TESTS_SET}" -eq 0 ]]; then
        SPINEL_ISO_SKIP_TESTS=1
      fi
      shift
      ;;
    --clean)
      SPINEL_ISO_CLEAN_BUILD=1
      shift
      ;;
    --zstd-level)
      [[ $# -ge 2 ]] || { echo "[ERROR] --zstd-level requires an integer between 1 and 22." >&2; exit 2; }
      SPINEL_ISO_ZSTD_LEVEL="$2"
      shift 2
      ;;
    -j|--ctest-jobs)
      [[ $# -ge 2 ]] || { echo "[ERROR] $1 requires a positive integer." >&2; exit 2; }
      SPINEL_ISO_CTEST_JOBS="$2"
      shift 2
      ;;
    -h|--help)
      cat <<'EOF'
Usage: ./scripts/build-iso.sh [options]
Build the SpinelOS Live ISO inside spinelos-builder.

Options:
  --fast                 Fast local build (zstd level 3 + skip CTest unless --with-tests)
  --skip-tests           Skip CTest suite inside the ISO builder container
  --with-tests           Run CTest suite (overrides --fast default skip)
  --zstd-level <1..22>   SquashFS zstd compression level (default: 10, --fast: 3)
  --clean                Wipe persistent build/iso-linux-amd64 C++ cache before compiling
  -j, --ctest-jobs <N>   Parallel CTest job count (default: 4)
  -h, --help             Show this help message
EOF
      exit 0
      ;;
    *)
      echo "[ERROR] Unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if [[ -n "${SPINEL_ISO_ZSTD_LEVEL}" ]] && ! [[ "${SPINEL_ISO_ZSTD_LEVEL}" =~ ^([1-9]|1[0-9]|2[0-2])$ ]]; then
  echo "[ERROR] Invalid --zstd-level '${SPINEL_ISO_ZSTD_LEVEL}' (expected 1..22)." >&2
  exit 2
fi
if ! [[ "${SPINEL_ISO_CTEST_JOBS}" =~ ^[1-9][0-9]*$ ]]; then
  echo "[ERROR] Invalid --ctest-jobs '${SPINEL_ISO_CTEST_JOBS}' (expected positive integer)." >&2
  exit 2
fi

BUILD_SOURCE_VERSION="$(bash "${ROOT_DIR}/scripts/source-version.sh" "${ROOT_DIR}")"

echo "==> Building Arch Linux ISO builder image..."
# The builder installs tools only; project files are bind-mounted by docker run.
# A plain Dockerfile on stdin creates an empty filesystem context, so cached
# packages, ISO files and VM disks never get tarred/sent to the daemon.
docker build --platform linux/amd64 -t spinelos-builder - < docker/Dockerfile.builder

mkdir -p "${ROOT_DIR}/.cache/pacman"

DOCKER_ENV_ARGS=(
  -e "SPINEL_BUILD_VERSION=${BUILD_SOURCE_VERSION}"
  -e "SPINEL_ISO_SKIP_TESTS=${SPINEL_ISO_SKIP_TESTS}"
  -e "SPINEL_ISO_FAST=${SPINEL_ISO_FAST}"
  -e "SPINEL_ISO_CLEAN_BUILD=${SPINEL_ISO_CLEAN_BUILD}"
  -e "SPINEL_ISO_CTEST_JOBS=${SPINEL_ISO_CTEST_JOBS}"
)
if [[ -n "${SPINEL_ISO_ZSTD_LEVEL}" ]]; then
  DOCKER_ENV_ARGS+=(-e "SPINEL_ISO_ZSTD_LEVEL=${SPINEL_ISO_ZSTD_LEVEL}")
fi

echo "==> Running mkarchiso inside privileged container..."
docker run --rm --privileged --platform linux/amd64 \
  "${DOCKER_ENV_ARGS[@]}" \
  -v "${ROOT_DIR}:/workspace" \
  -v "${ROOT_DIR}/.cache/pacman:/var/cache/pacman/pkg" \
  spinelos-builder \
  bash /workspace/docker/build-inside-container.sh
