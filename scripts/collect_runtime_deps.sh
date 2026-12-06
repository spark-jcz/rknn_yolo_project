#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BINARY="${PROJECT_ROOT}/build/rknn_yolo_detector"
THIRD_PARTY="${PROJECT_ROOT}/third_party"
RUNTIME_DIR="${THIRD_PARTY}/runtime/aarch64"
# 插件不在 runtime/aarch64 之下，而是 runtime/plugins/<体系>/，与 run_yolo.sh 的
# BUNDLED_PLUGINS（${RUNTIME_ROOT}/plugins/gstreamer-1.0）一致。
RUNTIME_PLUGINS="${THIRD_PARTY}/runtime/plugins"
BUNDLED_LOADER_PATH="${THIRD_PARTY}/opencv/lib/aarch64:${THIRD_PARTY}/rknn/runtime/Linux/librknn_api/aarch64:${RUNTIME_DIR}"

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "Error: collect dependencies on the aarch64 RK3588 target." >&2
    exit 2
fi
if [[ ! -x "${BINARY}" ]]; then
    echo "Error: build the project before collecting runtime dependencies: ${BINARY}" >&2
    exit 2
fi

# 必须跟随目标系统版本、绝不能打进闭包的库。
# libstdc++ / libgcc_s 尤其关键：闭包里塞一份旧的就顶掉系统的新符号，
# 直接表现为 GLIBCXX_3.4.30 not found（交接文档 7.2 踩过一次）。
is_system_baseline() {
    case "$(basename "$1")" in
        ld-linux-aarch64.so.1*|libc.so.6*|libm.so.6*|libpthread.so.0*|libdl.so.2*|\
librt.so.1*|libresolv.so.2*|libutil.so.1*|libstdc++.so.6*|libgcc_s.so.1*)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

# 兜底校验：老版本脚本收集出来的闭包可能已经含基线库，这里必须拦住，
# 否则打完包在板上跑起来就是 GLIBCXX 缺失，且很难联想到是闭包的问题。
check_baseline_not_bundled() {
    local hits
    hits="$(find "${RUNTIME_DIR}" -maxdepth 1 \( -type f -o -type l \) \
        \( -name 'libstdc++.so.6*' -o -name 'libgcc_s.so.1*' \
           -o -name 'libc.so.6*' -o -name 'ld-linux-aarch64.so.1*' \) \
        ! -name '*.bundled' -print)"
    if [[ -n "${hits}" ]]; then
        echo "Error: 系统基线库不得进闭包（必须跟随目标系统版本）：" >&2
        echo "${hits}" | sed 's/^/  /' >&2
        echo "  删掉这些文件后重新收集。若确实需要对照旧闭包，可改名加 .bundled 后缀。" >&2
        return 1
    fi
}

copy_dependency() {
    local dependency="$1"
    local resolved destination link_name
    resolved="$(readlink -f "${dependency}")"
    destination="${RUNTIME_DIR}/$(basename "${resolved}")"
    link_name="${RUNTIME_DIR}/$(basename "${dependency}")"

    if [[ -e "${destination}" ]]; then
        # 闭包里已有同名库（soname 相同）：保留闭包版本。
        # 运行期 RPATH 指向闭包，闭包这份才是实际加载的，拿系统那份覆盖它才是
        # 危险方向。内容不同只提示，不中止 —— 否则清掉 LD_LIBRARY_PATH 后必然
        # 撞上（系统 libcairo / libz 等与闭包版本常不一致）。
        if ! cmp -s "${resolved}" "${destination}"; then
            echo "[KEEP] 闭包已有同名库，保留闭包版本：$(basename "${resolved}")" >&2
        fi
    else
        cp -a "${resolved}" "${destination}"
    fi
    if [[ "${link_name}" != "${destination}" ]]; then
        ln -sfn "$(basename "${resolved}")" "${link_name}"
    fi
}

enqueue_dependencies() {
    local artifact="$1"
    local dependency
    while IFS= read -r dependency; do
        [[ -n "${dependency}" && -e "${dependency}" ]] || continue
        if is_system_baseline "${dependency}"; then
            continue
        fi
        if [[ "${dependency}" == "${THIRD_PARTY}/"* ]]; then
            enqueue_artifact "${dependency}"
        else
            copy_dependency "${dependency}"
            enqueue_artifact "${dependency}"
        fi
    done < <(LC_ALL=C ldd "${artifact}" | awk '/=> \/[^ ]+/ { print $3 } /^\// { print $1 }')
}

enqueue_artifact() {
    local artifact
    artifact="$(readlink -f "$1")"
    [[ -f "${artifact}" ]] || return 0
    if [[ -n "${visited[$artifact]+x}" || -n "${queued[$artifact]+x}" ]]; then
        return 0
    fi
    queued["${artifact}"]=1
    queue+=("${artifact}")
}

# 依赖解析不到的插件留着没有意义：GStreamer 扫描时 dlopen 失败、直接跳过，
# 只会让启动日志变脏；同时它会让 verify_runtime_closure.sh 判定闭包不完整。
# 根因是 enqueue_dependencies 只收集「解析成功」的依赖，`=> not found` 被跳过，
# 于是插件本体留在包里、依赖永远补不上。这里在收集前先剔干净，不需要维护
# 插件名单 —— 将来若把系统插件目录整体拷进来，这段也会自动清理。
prune_broken_plugins() {
    local plugin missing count=0 scanned=0
    while IFS= read -r -d '' plugin; do
        scanned=$((scanned + 1))
        missing="$(
            LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${plugin}" 2>/dev/null \
                | awk '/not found/ { print $1 }' | sort -u | tr '\n' ' '
        )"
        missing="${missing% }"
        [[ -n "${missing}" ]] || continue
        echo "[PRUNE] 剔除 $(basename "${plugin}")（缺：${missing}）"
        rm -f "${plugin}"
        count=$((count + 1))
    done < <(find "${RUNTIME_PLUGINS}" -type f -name '*.so' -print0 2>/dev/null)
    echo "[PRUNE] 扫描 ${RUNTIME_PLUGINS}：找到 ${scanned} 个插件，剔除 ${count} 个（可选依赖未随闭包携带）"
}

mkdir -p "${RUNTIME_DIR}" "${RUNTIME_DIR}/plugins" "${RUNTIME_DIR}/bin"
prune_broken_plugins
declare -A visited=() queued=()
queue=()
enqueue_artifact "${BINARY}"
while IFS= read -r -d '' library; do
    enqueue_artifact "${library}"
done < <(find "${THIRD_PARTY}/opencv/lib/aarch64" "${THIRD_PARTY}/rknn" -type f \( -name '*.so' -o -name '*.so.*' \) -print0)
# 已知缺口（刻意保留现状）：本行扫描的 ${RUNTIME_DIR}/plugins 并不是真实插件
# 目录（真实位置是 ${RUNTIME_PLUGINS}），因此插件的依赖不会被收集。当前运行期
# 固定 system 模式（run_yolo.sh 默认），影响为零；将来若启用 bundled 模式，
# 需要把这里改成 ${RUNTIME_PLUGINS} 并处理依赖同名冲突，属独立任务。
while IFS= read -r -d '' plugin_or_tool; do
    enqueue_artifact "${plugin_or_tool}"
done < <(find "${RUNTIME_DIR}/plugins" "${RUNTIME_DIR}/bin" -type f \( -name '*.so' -o -name '*.so.*' -o -name 'gst-plugin-scanner' \) -print0)

while (( ${#queue[@]} > 0 )); do
    artifact="${queue[0]}"
    queue=("${queue[@]:1}")
    artifact="$(readlink -f "${artifact}")"
    [[ -f "${artifact}" ]] || continue
    if [[ -n "${visited[$artifact]+x}" ]]; then
        continue
    fi
    visited["${artifact}"]=1
    enqueue_dependencies "${artifact}"
done

(
    cd "${THIRD_PARTY}/runtime"
    find . -type f \( -name '*.so' -o -name '*.so.*' -o -name 'gst-plugin-scanner' \) -print0 |
        sort -z |
        xargs -0r sha256sum
) > "${RUNTIME_DIR}/DEPENDENCIES.sha256"

check_baseline_not_bundled
bash "${SCRIPT_DIR}/verify_runtime_closure.sh"
echo "Runtime dependency closure collected in ${RUNTIME_DIR}."
