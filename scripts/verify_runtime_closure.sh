#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
THIRD_PARTY="${PROJECT_ROOT}/third_party"
BINARY="${PROJECT_ROOT}/build/rknn_yolo_detector"
BUNDLED_LOADER_PATH="${THIRD_PARTY}/opencv/lib/aarch64:${THIRD_PARTY}/rknn/runtime/Linux/librknn_api/aarch64:${THIRD_PARTY}/runtime/aarch64"

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "Error: verify the bundle on an aarch64 RK3588 target." >&2
    exit 2
fi
if [[ ! -x "${BINARY}" ]]; then
    echo "Error: build the project before verifying the runtime closure." >&2
    exit 2
fi

# ldd is also run directly on shared objects, which do not inherit the
# executable's DT_RPATH. This validation-only search path mirrors the bundled
# locations without changing the application's runtime contract.
#
# 必须只注入给 ldd，不能全局 export：全局导出会让本脚本里的 find 也加载
# bundled 的 libselinux，打出「no version information available」这类噪音，
# 掩盖真正的报错。
ldd_bundle() {
    LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
        LC_ALL=C ldd "$@"
}

# 允许从 third_party 之外解析的库：必须跟随目标系统版本。
# libstdc++ / libgcc_s 在列，意味着它们的版本约束由目标系统承担 —— 这是刻意
# 的选择：自带一份旧的会顶掉系统新符号，表现为 GLIBCXX_3.4.30 not found。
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

check_aarch64() {
    local artifact="$1"
    if ! readelf -h "${artifact}" | grep -q 'Machine:.*AArch64'; then
        echo "Error: not an AArch64 ELF artifact: ${artifact}" >&2
        return 1
    fi
}

check_ldd_closure() {
    local artifact="$1"
    local line dependency
    while IFS= read -r line; do
        if [[ "${line}" == *'not found'* ]]; then
            echo "Error: unresolved dependency for ${artifact}: ${line}" >&2
            return 1
        fi
        if [[ "${line}" =~ =\>\ (/[^[:space:]]+) ]]; then
            dependency="${BASH_REMATCH[1]}"
        elif [[ "${line}" =~ ^[[:space:]]*(/[^[:space:]]+) ]]; then
            dependency="${BASH_REMATCH[1]}"
        else
            continue
        fi
        if [[ "${dependency}" == "${THIRD_PARTY}/"* ]] || is_system_baseline "${dependency}"; then
            continue
        fi
        echo "Error: non-glibc dependency escaped third_party: ${artifact} -> ${dependency}" >&2
        return 1
    done < <(ldd_bundle "${artifact}")
}

check_aarch64 "${BINARY}"
while IFS= read -r -d '' artifact; do
    check_aarch64 "${artifact}"
    check_ldd_closure "${artifact}"
done < <(find "${THIRD_PARTY}" -type f \( -name '*.so' -o -name '*.so.*' \) -print0)
if [[ -d "${THIRD_PARTY}/runtime/bin" ]]; then
    while IFS= read -r -d '' artifact; do
        check_aarch64 "${artifact}"
        check_ldd_closure "${artifact}"
    done < <(find "${THIRD_PARTY}/runtime/bin" -type f -print0)
fi
check_ldd_closure "${BINARY}"

# 基线库进了闭包就一定会抢先系统版本（RPATH 指向 runtime 目录），
# 这条校验是最后一道闸：打完包才发现 GLIBCXX 缺失，排查成本太高。
baseline_hits="$(find "${THIRD_PARTY}" \( -type f -o -type l \) \
    \( -name 'libstdc++.so.6*' -o -name 'libgcc_s.so.1*' \
       -o -name 'libc.so.6*' -o -name 'ld-linux-aarch64.so.1*' \
       -o -name 'libselinux.so.1*' \) \
    ! -name '*.bundled' -print)"
if [[ -n "${baseline_hits}" ]]; then
    echo "Error: 系统基线库不得打进闭包（必须跟随目标系统版本）：" >&2
    echo "${baseline_hits}" | sed 's/^/  /' >&2
    exit 1
fi

echo "Runtime closure verification passed."
