#!/usr/bin/env bash
set -euo pipefail
# 外部工具（readelf/ldd/file/sort）的输出必须固定为英文：非英文 locale 下
# readelf 会打印「系统架构: AArch64」，按英文关键字匹配的判定会误判。
export LC_ALL=C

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
librt.so.1*|libresolv.so.2*|libutil.so.1*|libstdc++.so.6*|libgcc_s.so.1*|\
libselinux.so.1*)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

# 兜底校验：老版本脚本收集出来的闭包可能已经含基线库，这里必须拦住，
# 否则打完包在板上跑起来就是 GLIBCXX 缺失，且很难联想到是闭包的问题。
#
# libselinux 同理：它属于系统安全组件，闭包内那份的版本节点（.gnu.version_d）
# 常常是空的，ld 解析 libgio 的 fgetfilecon_raw@LIBSELINUX_1.0 时会直接
# undefined reference，编译都过不去。必须留在系统侧。
check_baseline_not_bundled() {
    local hits
    hits="$(find "${RUNTIME_DIR}" -maxdepth 1 \( -type f -o -type l \) \
        \( -name 'libstdc++.so.6*' -o -name 'libgcc_s.so.1*' \
           -o -name 'libc.so.6*' -o -name 'ld-linux-aarch64.so.1*' \
           -o -name 'libselinux.so.1*' \) \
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

# 判定某个 ELF 的依赖是否「凑不齐」，口径与 verify_runtime_closure.sh 完全一致：
#   ① not found —— 依赖在系统里根本没有（libmms / libsrt 这类）；
#   ② 跑出闭包  —— 依赖能解析，但既不在 third_party 也不属系统基线库
#                  （libcluttergst3 -> /lib/.../libclutter-1.0），verify 判为
#                  escaped third_party。
# 两个口径必须一致，否则会出现「收集能过、校验照样红」。
collect_shortfalls() {
    local target="$1" line dep libname out=""
    while IFS= read -r line; do
        if [[ "${line}" == *'not found'* ]]; then
            libname="${line%% *}"
            libname="${libname#"${libname%%[![:space:]]*}"}"
            out+="未找到 ${libname}；"
            continue
        fi
        if [[ "${line}" =~ =\>[[:space:]]+(/[^[:space:]]+) ]]; then
            dep="${BASH_REMATCH[1]}"
        elif [[ "${line}" =~ ^[[:space:]]*(/[^[:space:]]+) ]]; then
            dep="${BASH_REMATCH[1]}"
        else
            continue
        fi
        # ldd 打印的是 DT_RPATH 展开后的路径，会带上 $ORIGIN 引入的 ".."，
        # 例如 build/../third_party/opencv/... 。必须先规范化再比前缀，否则
        # 闭包内的库会被判成「跑出闭包」而误删。
        dep="$(readlink -f "${dep}" 2>/dev/null || printf '%s' "${dep}")"
        if [[ "${dep}" == "${THIRD_PARTY}/"* ]] || is_system_baseline "${dep}"; then
            continue
        fi
        out+="闭包外 ${dep##*/}；"
    done < <(LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${target}" 2>/dev/null)
    printf '%s' "${out%?}"
}

# 剔除依赖凑不齐的插件（GUI / 音视频协议 / 采集设备都是可选项）。本管线只用
# udpsrc + rtpjitterbuffer + rtph264depay + h264parse + mppvideodec，一个都不碰；
# 运行期固定 system 模式（run_yolo.sh 默认会 unset GST_PLUGIN_*），闭包里的插件
# 目录不参与加载，剔掉对现网零影响。单轮执行，收敛交给 prune_unusable。
PRUNED_PLUGINS=0
prune_broken_plugins() {
    local plugin reasons
    PRUNED_PLUGINS=0
    while IFS= read -r -d '' plugin; do
        reasons="$(collect_shortfalls "${plugin}")"
        if [[ -z "${reasons}" ]]; then
            continue
        fi
        echo "[PRUNE] 剔除插件 $(basename "${plugin}")（${reasons}）"
        rm -f "${plugin}"
        PRUNED_PLUGINS=$((PRUNED_PLUGINS + 1))
    done < <(find "${RUNTIME_PLUGINS}" -type f -name '*.so' -print0 2>/dev/null)
    return 0
}

# 闭包库里也有同类残留：早期收集把某个库拷了进来，但依赖当时 not found 被跳过，
# 于是库里躺着一个永远加载不起来的孤儿（libgupnp-igd-1.0，唯一用到它的
# libgstwebrtc 插件已被剔除）；删掉它又会让依赖它的 libnice 跟着凑不齐。单轮只能
# 前进一步，所以由 prune_unusable 反复跑到稳定。
#
# 安全闸：先算出产物的完整依赖闭包，其中的库一律不删；真出现核心库依赖不完整就
# 报错退出 —— 那说明收集本身有缺口，删库只会把问题埋得更深。
PRUNED_LIBS=0
prune_unusable_libs() {
    local lib reasons dangling binary_closure="" artifact_binary
    PRUNED_LIBS=0
    for artifact_binary in "${BINARY}" "${PROJECT_ROOT}/build/capture_images"; do
        if [[ ! -x "${artifact_binary}" ]]; then
            continue
        fi
        binary_closure+="$(LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}" LC_ALL=C ldd "${artifact_binary}" 2>/dev/null \
            | awk '/=> \/[^ ]+/ { print $3 } /^\// { print $1 }')"$'\n'
    done
    while IFS= read -r -d '' lib; do
        reasons="$(collect_shortfalls "${lib}")"
        if [[ -z "${reasons}" ]]; then
            continue
        fi
        if printf '%s\n' "${binary_closure}" | grep -Fxq "${lib}"; then
            echo "Error: 核心库依赖不完整，不得删除：$(basename "${lib}")（${reasons}）" >&2
            return 1
        fi
        echo "[PRUNE] 剔除不可用库 $(basename "${lib}")（${reasons}）"
        rm -f "${lib}"
        PRUNED_LIBS=$((PRUNED_LIBS + 1))
    done < <(find "${RUNTIME_DIR}" -maxdepth 1 -type f \( -name '*.so' -o -name '*.so.*' \) -print0 2>/dev/null)
    if [[ "${PRUNED_LIBS}" -gt 0 ]]; then
        while IFS= read -r -d '' dangling; do
            echo "[PRUNE] 移除悬空链接 $(basename "${dangling}")"
            rm -f "${dangling}"
        done < <(find "${RUNTIME_DIR}" -maxdepth 1 -xtype l -print0 2>/dev/null)
    fi
    return 0
}

# 插件与库互相影响（删库可能让插件凑不齐，剔插件可能让库变孤儿），两边的判定都
# 只看「依赖能否在闭包内解析」，所以反复跑到两边都不再变化为止。
prune_unusable() {
    local round=0 plugins=0 libs=0
    while :; do
        round=$((round + 1))
        prune_broken_plugins
        prune_unusable_libs
        plugins=$((plugins + PRUNED_PLUGINS))
        libs=$((libs + PRUNED_LIBS))
        if [[ "${PRUNED_PLUGINS}" -eq 0 && "${PRUNED_LIBS}" -eq 0 ]]; then
            break
        fi
        if [[ "${round}" -ge 10 ]]; then
            echo "Error: 依赖清理 10 轮仍未收敛（可能有循环依赖），停下人工确认" >&2
            exit 1
        fi
    done
    echo "[PRUNE] 收敛：${round} 轮，剔除插件 ${plugins} 个、不可用库 ${libs} 个"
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
# 插件却因先扫描而被误删。收敛后的判定口径与 verify_runtime_closure.sh 一致，
# 所以剔完即可通过校验。
prune_unusable

(
    cd "${THIRD_PARTY}/runtime"
    find . -type f \( -name '*.so' -o -name '*.so.*' -o -name 'gst-plugin-scanner' \) -print0 |
        sort -z |
        xargs -0r sha256sum
) > "${RUNTIME_DIR}/DEPENDENCIES.sha256"

check_baseline_not_bundled
bash "${SCRIPT_DIR}/verify_runtime_closure.sh"
echo "Runtime dependency closure collected in ${RUNTIME_DIR}."
