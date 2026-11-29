#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"
BUILD_SOURCE_VERSION="$(bash "${ROOT_DIR}/scripts/source-version.sh" "${ROOT_DIR}")"

echo "==> Building Arch Linux ISO builder image..."
docker build --platform linux/amd64 -t spinelos-builder -f docker/Dockerfile.builder .

mkdir -p "${ROOT_DIR}/.cache/pacman"

echo "==> Running mkarchiso inside privileged container..."
docker run --rm --privileged --platform linux/amd64 \
  -e "SPINEL_BUILD_VERSION=${BUILD_SOURCE_VERSION}" \
  -v "${ROOT_DIR}:/workspace" \
  -v "${ROOT_DIR}/.cache/pacman:/var/cache/pacman/pkg" \
  spinelos-builder \
  bash /workspace/docker/build-inside-container.sh
