#!/usr/bin/env bash
# run_yolo_test.sh —— 依赖闭包兼容性诊断脚本（Ubuntu 20.04 闭包 vs 22.04 系统）
#
# 背景：
#   工程自带 third_party/runtime 是 20.04 时代的闭包：
#     GStreamer core 1.16.2、GLib 2.64（无 g_memdup2）
#   22.04 系统的 libgstcodecparsers 需要 GLib 2.68+ 的 g_memdup2 →
#   自带 libgstvideoparsersbad（含 h264parse）加载失败 → no element h264parse
#   另外自带 libgstlibav（avdec_h264）依赖 libavfilter.so.7，22.04 只有 .so.8 → 也救不回
#
#   又因为 GStreamer 有插件↔核心的版本检查（插件不得高于核心），
#   1.20 的系统插件无法加载进 1.16 的自带核心 → 不能混用。
#   因此只能整体切到系统栈，解码器改用 Rockchip 硬解 mppvideodec。
#
# 模式：
#   PLUGIN_MODE=bundled  还原原行为（对照，预期失败）
#   PLUGIN_MODE=system   只用系统 GStreamer/GLib（预期可行，默认）
#
# 注意：system 模式要求 detector_config.txt 里的 video_source
#       已把 avdec_h264 换成 mppvideodec（脚本会检查并提示）。

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
RUNTIME_ROOT="${PROJECT_ROOT}/third_party/runtime"
BINARY="${PROJECT_ROOT}/build/rknn_yolo_detector"
[[ -x "${BINARY}" ]] || BINARY="${PROJECT_ROOT}/bin/rknn_yolo_detector"

cd "${PROJECT_ROOT}" || exit 1

PLUGIN_MODE="${PLUGIN_MODE:-system}"
SYS_LIB="/usr/lib/aarch64-linux-gnu"
SYS_LIB2="/lib/aarch64-linux-gnu"
BUNDLED_PLUGINS="${RUNTIME_ROOT}/plugins/gstreamer-1.0"
BUNDLED_LIB="${RUNTIME_ROOT}/aarch64"

echo "==================== 环境诊断 ===================="
echo "[test] PLUGIN_MODE = ${PLUGIN_MODE}"
echo "[test] BINARY      = ${BINARY}"

echo "[test] 自带闭包版本："
ls "${BUNDLED_LIB}" 2>/dev/null | grep -E "libglib-2.0\.so\.0\.[0-9]|libgstreamer-1\.0\.so\.0\.[0-9]" \
    | sed 's/^/        /' || echo "        (未找到)"

echo "[test] 解码相关元件："
for el in h264parse rtph264depay mppvideodec avdec_h264; do
    if gst-inspect-1.0 "$el" >/dev/null 2>&1; then
        echo "        ${el}: 有"
    else
        echo "        ${el}: 无"
    fi
done

if grep -q "avdec_h264" detector_config.txt 2>/dev/null; then
    echo "[warn] detector_config.txt 的 video_source 仍在用 avdec_h264"
    echo "       系统没装 gstreamer1.0-libav，需改成 mppvideodec"
fi
echo "=================================================="

export OPENCV_VIDEOIO_PLUGIN_PATH="${PROJECT_ROOT}/third_party/opencv/lib/aarch64"
if [ -d "${RUNTIME_ROOT}/plugins/qt" ]; then
    export QT_PLUGIN_PATH="${RUNTIME_ROOT}/plugins/qt"
fi

case "${PLUGIN_MODE}" in
    bundled)
        if [ -d "${BUNDLED_PLUGINS}" ]; then
            export GST_PLUGIN_SYSTEM_PATH_1_0="${BUNDLED_PLUGINS}"
            export GST_PLUGIN_PATH_1_0="${BUNDLED_PLUGINS}"
        fi
        if [ -x "${RUNTIME_ROOT}/bin/gst-plugin-scanner" ]; then
            export GST_PLUGIN_SCANNER="${RUNTIME_ROOT}/bin/gst-plugin-scanner"
        fi
        echo "[test] 使用自带插件目录（预期复现 no element h264parse）"
        ;;
    system)
        # 不设任何 GST_PLUGIN_* → 走系统默认插件目录
        unset GST_PLUGIN_SYSTEM_PATH_1_0 GST_PLUGIN_PATH_1_0 GST_PLUGIN_SCANNER 2>/dev/null || true

        # RPATH 是编译期写死的 DT_RPATH（CMakeLists 用了 --disable-new-dtags），
        # LD_LIBRARY_PATH 压不过它，只有 LD_PRELOAD 能抢先。
        # 只 preload gst / glib 族，OpenCV 与 RKNN 仍用自带的。
        PRELOAD=""
        for so in \
            "${SYS_LIB}/libgstreamer-1.0.so.0" \
            "${SYS_LIB}/libgstbase-1.0.so.0" \
            "${SYS_LIB}/libgstvideo-1.0.so.0" \
            "${SYS_LIB}/libgstaudio-1.0.so.0" \
            "${SYS_LIB}/libgstapp-1.0.so.0" \
            "${SYS_LIB}/libgstpbutils-1.0.so.0" \
            "${SYS_LIB}/libgstrtp-1.0.so.0" \
            "${SYS_LIB}/libgsttag-1.0.so.0" \
            "${SYS_LIB}/libgstnet-1.0.so.0" \
            "${SYS_LIB}/libgstcontroller-1.0.so.0" \
            "${SYS_LIB2}/libglib-2.0.so.0" \
            "${SYS_LIB2}/libgobject-2.0.so.0" \
            "${SYS_LIB2}/libgio-2.0.so.0" \
            "${SYS_LIB2}/libgmodule-2.0.so.0" \
            "${SYS_LIB}/libstdc++.so.6" \
            "${SYS_LIB2}/libselinux.so.1" \
            "${SYS_LIB}/libz.so.1" ; do
            [ -e "${so}" ] && PRELOAD="${PRELOAD} ${so}"
        done
        if [ -n "${PRELOAD}" ]; then
            export LD_PRELOAD="${PRELOAD# }"
            echo "[test] LD_PRELOAD（系统 gst/glib 抢占）："
            echo "${LD_PRELOAD}" | tr ' ' '\n' | sed 's/^/        /'
        else
            echo "[warn] 没找到系统 gst/glib 库，LD_PRELOAD 未设置"
        fi
        echo "[test] 使用系统插件目录（预期可用）"
        ;;
    *)
        echo "[test] 未知 PLUGIN_MODE=${PLUGIN_MODE}（应为 bundled / system）" >&2
        exit 2
        ;;
esac

echo "[test] 启动检测器..."
exec "${BINARY}"
