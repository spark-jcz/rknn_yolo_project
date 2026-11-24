#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OPENCV_INCLUDE_SOURCE="${OPENCV_INCLUDE_SOURCE:-/usr/include/opencv4}"
OPENCV_LIB_SOURCE="${OPENCV_LIB_SOURCE:-/usr/lib/aarch64-linux-gnu}"
OPENCV_DEST="${PROJECT_ROOT}/third_party/opencv"
OPENCV_LIB_DEST="${OPENCV_DEST}/lib/aarch64"
RUNTIME_ROOT="${PROJECT_ROOT}/third_party/runtime"
GSTREAMER_PLUGIN_SOURCE="${GSTREAMER_PLUGIN_SOURCE:-}"
QT_PLUGIN_SOURCE="${QT_PLUGIN_SOURCE:-}"
GSTREAMER_PLUGIN_SCANNER_SOURCE="${GSTREAMER_PLUGIN_SCANNER_SOURCE:-}"
REQUIRED_MODULES=(core imgproc imgcodecs dnn videoio highgui)

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "Error: import the OpenCV SDK from the aarch64 RK3588 board that will run this project." >&2
    exit 2
fi
if [[ ! -f "${OPENCV_INCLUDE_SOURCE}/opencv2/core.hpp" ]]; then
    echo "Error: OpenCV headers not found at ${OPENCV_INCLUDE_SOURCE}" >&2
    exit 2
fi

mkdir -p "${OPENCV_DEST}/include/opencv4" "${OPENCV_LIB_DEST}"
cp -a "${OPENCV_INCLUDE_SOURCE}/." "${OPENCV_DEST}/include/opencv4/"

shopt -s nullglob
for module in "${REQUIRED_MODULES[@]}"; do
    libraries=("${OPENCV_LIB_SOURCE}/libopencv_${module}.so"*)
    if (( ${#libraries[@]} == 0 )); then
        echo "Error: missing libopencv_${module}.so* under ${OPENCV_LIB_SOURCE}" >&2
        exit 2
    fi
    cp -a "${libraries[@]}" "${OPENCV_LIB_DEST}/"
done

# OpenCV may dynamically load videoio plugins. Copy known OpenCV-side plugins
# when the board's build provides them; their own dependencies are collected later.
optional_videoio_plugins=("${OPENCV_LIB_SOURCE}/libopencv_videoio_"*.so*)
if (( ${#optional_videoio_plugins[@]} > 0 )); then
    cp -a "${optional_videoio_plugins[@]}" "${OPENCV_LIB_DEST}/"
fi

if [[ -z "${GSTREAMER_PLUGIN_SOURCE}" && -d /usr/lib/aarch64-linux-gnu/gstreamer-1.0 ]]; then
    GSTREAMER_PLUGIN_SOURCE=/usr/lib/aarch64-linux-gnu/gstreamer-1.0
fi
if [[ -z "${QT_PLUGIN_SOURCE}" && -d /usr/lib/aarch64-linux-gnu/qt5/plugins ]]; then
    QT_PLUGIN_SOURCE=/usr/lib/aarch64-linux-gnu/qt5/plugins
fi
if [[ -z "${GSTREAMER_PLUGIN_SCANNER_SOURCE}" ]]; then
    GSTREAMER_PLUGIN_SCANNER_SOURCE="$(command -v gst-plugin-scanner || true)"
fi

if [[ -n "${GSTREAMER_PLUGIN_SOURCE}" ]]; then
    [[ -d "${GSTREAMER_PLUGIN_SOURCE}" ]] || { echo "Error: invalid GSTREAMER_PLUGIN_SOURCE" >&2; exit 2; }
    mkdir -p "${RUNTIME_ROOT}/plugins/gstreamer-1.0"
    cp -a "${GSTREAMER_PLUGIN_SOURCE}/." "${RUNTIME_ROOT}/plugins/gstreamer-1.0/"
fi
if [[ -n "${QT_PLUGIN_SOURCE}" ]]; then
    [[ -d "${QT_PLUGIN_SOURCE}" ]] || { echo "Error: invalid QT_PLUGIN_SOURCE" >&2; exit 2; }
    mkdir -p "${RUNTIME_ROOT}/plugins/qt"
    cp -a "${QT_PLUGIN_SOURCE}/." "${RUNTIME_ROOT}/plugins/qt/"
fi
if [[ -n "${GSTREAMER_PLUGIN_SCANNER_SOURCE}" ]]; then
    [[ -x "${GSTREAMER_PLUGIN_SCANNER_SOURCE}" ]] || { echo "Error: invalid GSTREAMER_PLUGIN_SCANNER_SOURCE" >&2; exit 2; }
    mkdir -p "${RUNTIME_ROOT}/bin"
    cp -a "${GSTREAMER_PLUGIN_SCANNER_SOURCE}" "${RUNTIME_ROOT}/bin/gst-plugin-scanner"
fi

echo "Imported OpenCV headers and required modules into ${OPENCV_DEST}."
echo "Next: bash scripts/build.sh && bash scripts/collect_runtime_deps.sh"
