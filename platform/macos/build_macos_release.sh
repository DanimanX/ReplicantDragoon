#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Assemble the ROM-free ReplicantDragoon macOS release archive (Apple Silicon / Intel).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
ARCH="$(uname -m)"
PKG_NAME="ReplicantDragoon-macOS-${ARCH}"
BUILD_DIR="${ROOT}/build/recomp-runtime"
OUT_DIR="${ROOT}/dist/${PKG_NAME}"

echo "=== ReplicantDragoon macOS (${ARCH}) Release Builder ==="

cmake -S "${ROOT}/recomp-runtime" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DRECOMP_PDO_USA=ON

cmake --build "${BUILD_DIR}" --parallel "$(sysctl -n hw.ncpu)" \
  --target recomp_runtime_test dragoon_vk_probe recomp_freedreno_vulkan_test

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}/bin"

cp "${BUILD_DIR}/dragoon_vk_probe" "${OUT_DIR}/bin/"
cp "${BUILD_DIR}/recomp_runtime_test" "${OUT_DIR}/bin/"
cp "${BUILD_DIR}/recomp_freedreno_vulkan_test" "${OUT_DIR}/bin/"
cp "${ROOT}/build_game.sh" "${ROOT}/run_game.sh" "${ROOT}/LICENSE" "${ROOT}/NOTICE" "${ROOT}/README.md" "${OUT_DIR}/"
chmod +x "${OUT_DIR}/build_game.sh" "${OUT_DIR}/run_game.sh" "${OUT_DIR}/bin/"*

mkdir -p "${OUT_DIR}/tools/pdo-usa" "${OUT_DIR}/platform"
cp "${ROOT}/tools/build_game.py" "${ROOT}/tools/extract_iso.py" "${ROOT}/tools/run_game.py" "${ROOT}/tools/xbe_info.py" "${OUT_DIR}/tools/"
cp "${ROOT}/tools/pdo-usa/"* "${OUT_DIR}/tools/pdo-usa/"

# Bundle ROM-free BYOD build sources so end-users can run ./build_game.sh <disc.iso> standalone
cp -R "${ROOT}/recomp-runtime" "${OUT_DIR}/recomp-runtime"
cp -R "${ROOT}/xbe" "${OUT_DIR}/xbe"
cp -R "${ROOT}/platform/linux" "${OUT_DIR}/platform/linux"
if [ -d "${ROOT}/tools/xboxrecomp" ]; then
  cp -R "${ROOT}/tools/xboxrecomp" "${OUT_DIR}/tools/xboxrecomp"
  rm -rf "${OUT_DIR}/tools/xboxrecomp/.git"
fi
find "${OUT_DIR}" -name "__pycache__" -type d -exec rm -rf {} + 2>/dev/null || true

mkdir -p "${ROOT}/dist"
tar -C "${ROOT}/dist" -czf "${ROOT}/dist/${PKG_NAME}.tar.gz" "${PKG_NAME}"
(cd "${ROOT}/dist" && shasum -a 256 "${PKG_NAME}.tar.gz" > "${PKG_NAME}.tar.gz.sha256")

echo "=== Release archive ready: dist/${PKG_NAME}.tar.gz ==="
ls -lh "${ROOT}/dist/${PKG_NAME}.tar.gz"
