#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${PROJECT_ROOT}/build"
BUILD_TYPE="${BUILD_TYPE:-Release}"

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "Error: this project must be built natively on an aarch64 RK3588 Linux target." >&2
    exit 2
fi
if [[ "${BUILD_DIR}" != "${PROJECT_ROOT}/build" ]]; then
    echo "Refusing to clear an unexpected build directory: ${BUILD_DIR}" >&2
    exit 2
fi

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}"
cmake -S "${PROJECT_ROOT}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE="${BUILD_TYPE}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
cmake --build "${BUILD_DIR}" --parallel "${JOBS}"
