#!/usr/bin/env bash
# 校验可执行文件的 DT_RPATH / DT_RUNPATH 里没有空项。
#
# 空项来自「::」或结尾的「:」，语义是「当前工作目录」。对一个开机自启、
# 工作目录可能是 /root 或 /tmp 的进程来说，等于允许同名恶意 .so 劫持
# （典型的 libstdc++.so.6 / libz.so.1 投毒）。
#
# 用法（CMake POST_BUILD 调用）：
#   scripts/check_rpath.sh <readelf> <binary>
#
# 现阶段只告警不失败：空项来源（CMakeLists 自身还是某个 imported target）
# 需要在板上用 readelf 确认一次。确认干净后把下面的告警分支改成 exit 1，
# 长期守住这个约束。

set -uo pipefail

READELF="${1:-readelf}"
BINARY="${2:-}"

if [[ -z "${BINARY}" || ! -e "${BINARY}" ]]; then
    echo "[RPATH][warn] 目标不存在，跳过校验：${BINARY}" >&2
    exit 0
fi
if ! command -v "${READELF}" >/dev/null 2>&1; then
    echo "[RPATH][warn] 找不到 readelf（${READELF}），跳过校验" >&2
    exit 0
fi

line="$("${READELF}" -d "${BINARY}" 2>/dev/null | grep -m1 -E '\(RPATH\)|\(RUNPATH\)')"
if [[ -z "${line}" ]]; then
    echo "[RPATH] 没有 RPATH/RUNPATH 条目：${BINARY}"
    exit 0
fi

# 取方括号内容：先截到第一个 '[' 之后，再去掉第一个 ']' 及其后
rpath="${line#*[}"
rpath="${rpath%%]*}"

if [[ -z "${rpath}" ]]; then
    echo "[RPATH] RPATH/RUNPATH 条目为空：${BINARY}"
    exit 0
fi

case "${rpath}" in
    *::*|*:)
        echo "[RPATH][warn] 发现空项（语义是当前目录，可被同名 .so 劫持）：[${rpath}]" >&2
        ;;
    *)
        echo "[RPATH] 校验通过：[${rpath}]"
        ;;
esac
exit 0
