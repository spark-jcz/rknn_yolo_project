#!/usr/bin/env bash
# ============================================================================
# ttyS9 出波形诊断
# 目的：把「无波形」拆成三种可能，逐一排除
#   ① 程序根本没写（字符模式 + 无目标 = 零字节）
#   ② 写了，但内核没送到 UART（未使能 / 时钟异常 / 不是 8250）
#   ③ 内核发了，但引脚没引出 / 复用没配 / 电平不对
#
# 用法：bash scripts/serial_probe.sh
# 可选：PORT=/dev/ttyS7 bash scripts/serial_probe.sh
# ============================================================================
set -u

PORT="${PORT:-/dev/ttyS9}"
N=200          # 连发 200 组 0xA5 0xDA，共 400 字节
PORTNUM="$(echo "$PORT" | sed 's#.*ttyS##')"

echo "==================== 1. 设备与内核命令行 ===================="
ls -l "$PORT" 2>&1 | sed 's/^/  /'
echo "  cmdline: $(cat /proc/cmdline)"
echo
echo "  /proc/tty/driver/serial 中的端口表："
grep -E "^ *[0-9]+: uart" /proc/tty/driver/serial 2>/dev/null | sed 's/^/    /' \
  || echo "    (读不到，可能需要 sudo)"

echo
echo "==================== 2. 设备树 uart 节点状态 ===================="
for d in /proc/device-tree/serial@*; do
  [ -d "$d" ] || continue
  st=$(tr -d '\0' < "$d/status" 2>/dev/null)
  printf '  %-26s status=%s\n' "$(basename "$d")" "${st:-<无 status 属性=默认 okay>}"
done

echo
echo "==================== 3. 当前 termios ===================="
stty -F "$PORT" -a 2>&1 | head -4 | sed 's/^/  /'

echo
echo "==================== 4. 直接灌字节（绕过检测器） ===================="
if stty -F "$PORT" -g > /tmp/uart.termios.bak 2>/dev/null; then
  echo "  [ok] 原 termios 已备份到 /tmp/uart.termios.bak"
fi
if stty -F "$PORT" 115200 cs8 -cstopb -parenb -crtscts raw -echo 2>/dev/null; then
  echo "  [ok] 已设为 115200 8N1 raw"
else
  echo "  [!!] stty 设置失败"
fi

read_tx() {
  grep -E "^ *${PORTNUM}: uart" /proc/tty/driver/serial 2>/dev/null \
    | sed -n 's/.*tx:\([0-9]*\).*/\1/p' | head -1
}

before=$(read_tx)
echo "  写前 tx = ${before:-<取不到>}"

for _ in $(seq 1 "$N"); do printf '\245\332' > "$PORT"; done
sleep 0.2

after=$(read_tx)
echo "  写后 tx = ${after:-<取不到>}   （本应 +$((N * 2))）"

echo
echo "==================== 结论 ===================="
if [ -n "${before:-}" ] && [ -n "${after:-}" ]; then
  delta=$((after - before))
  if [ "$delta" -ge $((N * 2)) ]; then
    echo "  [结论] 内核已把 $delta 字节送入 UART FIFO。"
    echo "         => 软件链路完好。若示波器仍无波形，问题在【引脚复用/未接对脚/电平转换】"
  else
    echo "  [结论] 内核只接受了 $delta 字节（期望 $((N * 2))）。"
    echo "         => UART 可能未使能或时钟异常，属设备树/驱动层面"
  fi
else
  echo "  [结论] 取不到 tx 计数（驱动非 8250 或无该端口条目）。"
  echo "         => 只能靠示波器：此时若有波形，说明内核在发，问题在引脚/电平"
fi

echo
echo "[提示] 若原 termios 需要恢复：stty -F $PORT \$(cat /tmp/uart.termios.bak)"
