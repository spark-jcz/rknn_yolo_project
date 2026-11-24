#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BINARY="${PROJECT_ROOT}/build/rknn_yolo_detector"
THIRD_PARTY="${PROJECT_ROOT}/third_party"
RUNTIME_DIR="${THIRD_PARTY}/runtime/aarch64"

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "Error: collect dependencies on the aarch64 RK3588 target." >&2
    exit 2
fi
if [[ ! -x "${BINARY}" ]]; then
    echo "Error: build the project before collecting runtime dependencies: ${BINARY}" >&2
    exit 2
fi

is_glibc_baseline() {
    case "$(basename "$1")" in
        ld-linux-aarch64.so.1|libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|librt.so.1|libresolv.so.2|libutil.so.1)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

copy_dependency() {
    local dependency="$1"
    local resolved destination link_name
    resolved="$(readlink -f "${dependency}")"
    destination="${RUNTIME_DIR}/$(basename "${resolved}")"
    link_name="${RUNTIME_DIR}/$(basename "${dependency}")"

    if [[ -e "${destination}" ]] && ! cmp -s "${resolved}" "${destination}"; then
        echo "Error: dependency basename collision for $(basename "${resolved}")" >&2
        exit 2
    fi
    if [[ ! -e "${destination}" ]]; then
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
        if is_glibc_baseline "${dependency}"; then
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

mkdir -p "${RUNTIME_DIR}" "${RUNTIME_DIR}/plugins" "${RUNTIME_DIR}/bin"
declare -A visited=() queued=()
queue=()
enqueue_artifact "${BINARY}"
while IFS= read -r -d '' library; do
    enqueue_artifact "${library}"
done < <(find "${THIRD_PARTY}/opencv/lib/aarch64" "${THIRD_PARTY}/rknn" -type f \( -name '*.so' -o -name '*.so.*' \) -print0)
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

bash "${SCRIPT_DIR}/verify_runtime_closure.sh"
echo "Runtime dependency closure collected in ${RUNTIME_DIR}."
