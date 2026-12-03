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
export LD_LIBRARY_PATH="${BUNDLED_LOADER_PATH}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"

is_glibc_baseline() {
    case "$(basename "$1")" in
        ld-linux-aarch64.so.1|libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|librt.so.1|libresolv.so.2|libutil.so.1)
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
        if [[ "${dependency}" == "${THIRD_PARTY}/"* ]] || is_glibc_baseline "${dependency}"; then
            continue
        fi
        echo "Error: non-glibc dependency escaped third_party: ${artifact} -> ${dependency}" >&2
        return 1
    done < <(LC_ALL=C ldd "${artifact}")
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

echo "Runtime closure verification passed."
