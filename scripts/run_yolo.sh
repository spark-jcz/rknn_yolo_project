#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
RUNTIME_ROOT="${PROJECT_ROOT}/third_party/runtime"
BINARY="${PROJECT_ROOT}/build/rknn_yolo_detector"
if [[ ! -x "${BINARY}" ]]; then
    BINARY="${PROJECT_ROOT}/bin/rknn_yolo_detector"
fi

cd "${PROJECT_ROOT}"
export OPENCV_VIDEOIO_PLUGIN_PATH="${PROJECT_ROOT}/third_party/opencv/lib/aarch64"
if [[ -d "${RUNTIME_ROOT}/plugins/gstreamer-1.0" ]]; then
    export GST_PLUGIN_SYSTEM_PATH_1_0="${RUNTIME_ROOT}/plugins/gstreamer-1.0"
    export GST_PLUGIN_PATH_1_0="${RUNTIME_ROOT}/plugins/gstreamer-1.0"
fi
if [[ -d "${RUNTIME_ROOT}/plugins/qt" ]]; then
    export QT_PLUGIN_PATH="${RUNTIME_ROOT}/plugins/qt"
fi
if [[ -x "${RUNTIME_ROOT}/bin/gst-plugin-scanner" ]]; then
    export GST_PLUGIN_SCANNER="${RUNTIME_ROOT}/bin/gst-plugin-scanner"
fi
exec "${BINARY}"
