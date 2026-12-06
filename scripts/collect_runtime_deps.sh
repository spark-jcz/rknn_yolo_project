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

# 剔除「依赖凑不齐」的插件。两种情形都算：
#   ① not found      —— 依赖在系统里根本没有（如 libmms / libsrt）；
#   ② 跑出闭包       —— 依赖在系统里能解析，但既不在 third_party 也不属于
#                       系统基线库（如 libcluttergst3 -> libclutter-1.0），
#                       verify_runtime_closure.sh 会判它「escaped third_party」。
# 判定口径必须与校验脚本完全一致，否则收集能过、校验照样红。
#
# 这些插件都是可选项（GUI / 音视频协议 / 采集设备），本管线只用
# udpsrc + rtpjitterbuffer + rtph264depay + h264parse + mppvideodec，一个都不碰。
# 且运行期固定 system 模式（run_yolo.sh 默认，会 unset GST_PLUGIN_*），
# 闭包里的插件目录压根不参与加载，剔掉对现网零影响；若将来启用 bundled 模式，
# 缺的插件依赖需要另外补，属独立任务。
prune_broken_plugins() {
    local plugin reasons line dep libname count=0 scanned=0
    while IFS= read -r -d '' plugin; do
        scanned=$((scanned + 1))
        reasons=""
        while IFS= read -r line; do
            if [[ "${line}" == *'not found'* ]]; then
                libname="${line%% *}"
                libname="${libname#"${libname%%[![:space:]]*}"}"
                reasons+="未找到 ${libname}；"
                continue
            fi
            if [[ "${line}" =~ =\>[[:space:]]+(/[^[:space:]]+) ]]; then
                dep="${BASH_REMATCH[1]}"
            elif [[ "${line}" =~ ^[[:space:]]*(/[^[:space:]]+) ]]; then
                dep="${BASH_REMATCH[1]}"
            else
                continue
            fi
            if [[ "${dep}" == "${THIRD_PARTY}/"* ]]; then
                continue
            fi
            if is_system_baseline "${dep}"; then
                continue
            fi
            reasons+="闭包外 ${dep##*/}；"
        done < <(LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${plugin}" 2>/dev/null)
        if [[ -z "${reasons}" ]]; then
            continue
        fi
        echo "[PRUNE] 剔除 $(basename "${plugin}")（${reasons%?}）"
        rm -f "${plugin}"
        count=$((count + 1))
    done < <(find "${RUNTIME_PLUGINS}" -type f -name '*.so' -print0 2>/dev/null)
    echo "[PRUNE] 扫描 ${RUNTIME_PLUGINS}：找到 ${scanned} 个插件，剔除 ${count} 个（依赖无法随闭包携带）"
}

# 闭包库里也有同类残留：早期收集把某个库拷了进来，但它的依赖当时是 not found
# 被跳过，于是库里躺着一个永远加载不起来的孤儿（如 libgupnp-igd-1.0，唯一用到
# 它的 libgstwebrtc 插件已被剔除）。这里清掉「自身依赖凑不齐」的库，并顺手删
# 掉因此变成悬空的 soname 符号链接。
#
# 判定与 verify 一致：依赖 not found，或依赖跑到闭包外，都算凑不齐。删掉一个库
# 会让依赖它的库也跟着凑不齐（libgupnp-igd → libnice → …），所以必须循环到
# 稳定为止，否则每轮只会前进一步。
#
# 安全闸：先算出 BINARY 的完整依赖闭包，凡是其中的库一律不删；真出现核心库
# 依赖不完整，直接报错退出，等人来处理（那意味着收集本身有缺口，删库只会把
# 问题埋得更深）。
prune_unusable_libs() {
    local binary_closure lib reasons line dep libname removed=0 pass=0 total=0
    binary_closure="$(LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${BINARY}" 2>/dev/null \
        | awk '/=> \/[^ ]+/ { print $3 } /^\// { print $1 }')"

    while :; do
        removed=0
        while IFS= read -r -d '' lib; do
            reasons=""
            while IFS= read -r line; do
                if [[ "${line}" == *'not found'* ]]; then
                    libname="${line%% *}"
                    libname="${libname#"${libname%%[![:space:]]*}"}"
                    reasons+="未找到 ${libname}；"
                    continue
                fi
                if [[ "${line}" =~ =\>[[:space:]]+(/[^[:space:]]+) ]]; then
                    dep="${BASH_REMATCH[1]}"
                elif [[ "${line}" =~ ^[[:space:]]*(/[^[:space:]]+) ]]; then
                    dep="${BASH_REMATCH[1]}"
                else
                    continue
                fi
                if [[ "${dep}" == "${THIRD_PARTY}/"* ]]; then
                    continue
                fi
                if is_system_baseline "${dep}"; then
                    continue
                fi
                reasons+="闭包外 ${dep##*/}；"
            done < <(LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${lib}" 2>/dev/null)
            if [[ -z "${reasons}" ]]; then
                continue
            fi
            if printf '%s\n' "${binary_closure}" | grep -Fxq "${lib}"; then
                echo "Error: 核心库依赖不完整，不得删除：$(basename "${lib}")（${reasons%?}）" >&2
                return 1
            fi
            echo "[PRUNE] 剔除不可用库 $(basename "${lib}")（${reasons%?}）"
            rm -f "${lib}"
            removed=$((removed + 1))
        done < <(find "${RUNTIME_DIR}" -maxdepth 1 -type f \( -name '*.so' -o -name '*.so.*' \) -print0 2>/dev/null)
        total=$((total + removed))
        pass=$((pass + 1))
        if [[ "${removed}" -eq 0 ]]; then
            break
        fi
        find "${RUNTIME_DIR}" -maxdepth 1 -xtype l -print 2>/dev/null | while IFS= read -r dangling; do
            echo "[PRUNE] 移除悬空链接 $(basename "${dangling}")"
            rm -f "${dangling}"
        done
    done
    echo "[PRUNE] 不可用库清理：${pass} 轮，共剔除 ${total} 个"
}

mkdir -p "${RUNTIME_DIR}" "${RUNTIME_DIR}/plugins" "${RUNTIME_DIR}/bin"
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

# 必须在依赖复制完成之后再剔除：否则某个依赖本会被别的 artifact 补进闭包，
# 插件却因先扫描而被误删。此处的判断口径与 verify_runtime_closure.sh 一致，
# 所以剔完即可通过校验。
prune_broken_plugins
prune_unusable_libs

(
    cd "${THIRD_PARTY}/runtime"
    find . -type f \( -name '*.so' -o -name '*.so.*' -o -name 'gst-plugin-scanner' \) -print0 |
        sort -z |
        xargs -0r sha256sum
) > "${RUNTIME_DIR}/DEPENDENCIES.sha256"

check_baseline_not_bundled
bash "${SCRIPT_DIR}/verify_runtime_closure.sh"
echo "Runtime dependency closure collected in ${RUNTIME_DIR}."
