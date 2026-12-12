#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""帧注入器：不跑相机、不跑模型，直接向串口灌 208 字节 v1.2 协议帧。

用途：飞控模型刚烧录完，要先把"解析 + 显示"这一半验收掉，但相机/推理还没就位时，
直接在板上按真实节拍发 0x01 / 0x02 / 0x03 三种帧，对着飞控的 Scope/Display 核数值。

默认数值刻意取成与 comProtocol.md 3.4 节的例子一致（5 点航迹、speed 2.0 m/s、
目标框 4 角），这样飞控侧显示的数可以逐位对上文档，不用另算期望值。

注意：检测器是"单写者"设计，同一 tty 上两个进程同时写会让字节交错、帧被打断。
本脚本启动前检查 rknn_yolo_detector 是否在跑，检测到直接退出（--force 可强跑）。

用法（板上，项目根目录）：
    python3 scripts/send_frames.py --list                  # 打印三种帧的十六进制，不发
    python3 scripts/send_frames.py --mode hb  --hold 10    # 只发心跳，5Hz
    python3 scripts/send_frames.py --mode wp  --hold 10    # 只发航迹，每 3s 连发 3 帧
    python3 scripts/send_frames.py --mode tgt --hold 10    # 只发目标框，13.8Hz
    python3 scripts/send_frames.py --mode mix --hold 30    # 三种按真实节拍混合（推荐）
"""

import argparse
import os
import struct
import sys
import time

FRAME_LEN = 208
MAGIC = b"\xa5\xda"
SENDER_ID = 0x10
RECEIVER_ID = 0x20

TYPE_HB = 0x01
TYPE_WP = 0x02
TYPE_TGT = 0x03

# 与 comProtocol.md 3.4 的例子一致：NED，m，z 向下为正
DEFAULT_PTS = [
    (10.017395, -5.391860, -32.995811),
    (63.372547, -47.730976, -40.406925),
    (59.470989, -116.934502, -26.065187),
    (70.828148, -113.570854, -0.313954),
    (343.598724, -105.124695, 3.218669),
]

# 与数仿里 C_tgt 的期望值一致：valid=1 conf=91 四角 (-192,-128)(128,-128)(128,-100)(-192,-100)
DEFAULT_CORNERS = [(-192, -128), (128, -128), (128, -100), (-192, -100)]


def build_frame(ftype, payload, ts_ms):
    """公共头 + 196 字节 payload + 补码校验，返回 208 字节。"""
    if len(payload) > 196:
        raise ValueError("payload 超长：%d > 196" % len(payload))
    f = bytearray(FRAME_LEN)
    f[0:2] = MAGIC
    struct.pack_into("<H", f, 2, FRAME_LEN)          # 偏移 2-3：总帧长 208 = D0 00
    struct.pack_into("<I", f, 4, ts_ms & 0xFFFFFFFF)  # 偏移 4-7：ms 计数
    f[8] = SENDER_ID
    f[9] = RECEIVER_ID
    f[10] = ftype
    f[11:11 + len(payload)] = payload
    s = 0
    for b in f[:207]:
        s += b
    f[207] = (s ^ 0xFF) + 1 & 0xFF                    # 整帧累加低 8 位为 0
    return bytes(f)


def hb_payload(status=0x01, seq=0):
    p = bytearray(196)
    p[0] = status & 0xFF          # 偏移 11：status 位掩码
    p[1] = 0xFF                   # 偏移 12：mode 固定 0xFF
    struct.pack_into("<H", p, 2, seq & 0xFFFF)   # 偏移 13-14：seq
    return p


def wp_payload(pts, speed_mps=2.0):
    n = len(pts)
    if not 1 <= n <= 16:
        raise ValueError("航迹点数必须 1..16，当前 %d" % n)
    p = bytearray(196)
    struct.pack_into("<H", p, 0, int(round(speed_mps * 100)))  # 偏移 11-12：cm/s
    p[2] = n                                                    # 偏移 13：n_pts
    flat = [c for pt in pts for c in pt]
    struct.pack_into("<%df" % (3 * n), p, 3, *flat)             # 偏移 14 起：float32 m
    return p


def tgt_payload(valid=1, conf=91, corners=None):
    corners = corners or DEFAULT_CORNERS
    p = bytearray(196)
    p[0] = 1 if valid else 0      # 偏移 11：valid
    p[1] = conf & 0xFF            # 偏移 12：confidence
    flat = [c for xy in corners for c in xy]
    struct.pack_into("<8h", p, 2, *flat)   # 偏移 13-28：四角 int16
    return p


def open_port(path, baud):
    fd = os.open(path, os.O_WRONLY | os.O_NOCTTY)
    import termios
    orig = termios.tcgetattr(fd)
    a = list(orig)
    a[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
              | termios.INLCR | termios.IGNCR | termios.ICRNL
              | termios.IXON | termios.IXOFF | termios.IXANY)
    a[1] &= ~termios.OPOST
    a[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB
              | getattr(termios, "CRTSCTS", 0))
    a[2] |= termios.CS8 | termios.CREAD | termios.CLOCAL
    a[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON
              | termios.ISIG | termios.IEXTEN)
    speed = getattr(termios, "B%d" % baud, None)
    if speed is None:
        os.close(fd)
        raise SystemExit("termios 不支持波特率 %d" % baud)
    a[4] = a[5] = speed
    a[6][termios.VMIN] = 0
    a[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, a)
    return fd, orig


def detector_running():
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open("/proc/%s/comm" % pid) as fp:
                if fp.read().strip().startswith("rknn_yolo"):
                    return int(pid)
        except (IOError, OSError):
            pass
    return None


def show_frame(name, frame, summary):
    print("\n[%s] %d 字节  校验=%s  %s"
          % (name, len(frame), "OK" if (sum(frame) & 0xFF) == 0 else "BAD", summary))
    print("  头 16B : " + " ".join("%02X" % b for b in frame[:16]))
    print("  尾  8B : " + " ".join("%02X" % b for b in frame[200:208]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyS1", help="串口设备，默认 /dev/ttyS1")
    ap.add_argument("--baud", type=int, default=460800, help="波特率，必须与飞控一致")
    ap.add_argument("--mode", default="mix", choices=("hb", "wp", "tgt", "mix"),
                    help="hb 只发心跳 / wp 只发航迹 / tgt 只发目标框 / mix 混合")
    ap.add_argument("--hold", type=float, default=20.0, help="发送时长（秒）")
    ap.add_argument("--speed", type=float, default=2.0, help="航迹速度 m/s")
    ap.add_argument("--npts", type=int, default=5, help="航迹点数 1..16")
    ap.add_argument("--status", type=lambda s: int(s, 0), default=None,
                    help="心跳 status，缺省 hb 模式 0x01，mix 模式 0x0F")
    ap.add_argument("--burst", type=int, default=1,
                    help="航迹帧连续发送次数，默认 1（与检测器一致：事件触发只发 1 帧）；排障可加大")
    ap.add_argument("--gap-ms", type=float, default=0.0,
                    help="连发帧之间的间隔毫秒，默认 0（背靠背）")
    ap.add_argument("--dump", "--list", dest="dump", action="store_true",
                    help="只打印三种帧的十六进制，不打开串口")
    ap.add_argument("--force", action="store_true", help="检测器在跑也强发（危险）")
    args = ap.parse_args()

    pts = DEFAULT_PTS[:max(1, min(16, args.npts))]
    status = args.status if args.status is not None else (0x0F if args.mode == "mix" else 0x01)

    if args.dump:
        f = build_frame(TYPE_HB, hb_payload(status, 0), 0)
        show_frame("0x01 心跳", f, "status=0x%02X mode=0xFF seq=0" % status)
        f = build_frame(TYPE_WP, wp_payload(pts, args.speed), 0)
        show_frame("0x02 航迹", f, "%d 点 speed=%dcm/s" % (len(pts), int(round(args.speed * 100))))
        print("  点 0   : " + " ".join("%02X" % b for b in f[14:26]))
        f = build_frame(TYPE_TGT, tgt_payload(1, 91), 0)
        show_frame("0x03 目标框", f, "valid=1 conf=91 四角=(-192,-128)(128,-128)(128,-100)(-192,-100)")
        print("  角区   : " + " ".join("%02X" % b for b in f[13:29]))
        return 0

    pid = detector_running()
    if pid and not args.force:
        sys.stderr.write(
            "检测器正在运行（pid %d），它也在写 %s。两个写者会让帧交错。\n"
            "先 pkill -f rknn_yolo_detector，再加 --force 强跑。\n" % (pid, args.port))
        return 2

    fd, orig = open_port(args.port, args.baud)
    print("[SEND] %s @ %d 8N1，模式 %s，时长 %.0f 秒" % (args.port, args.baud, args.mode, args.hold))
    print("[SEND] 航迹 %d 点，speed %.2f m/s -> %d cm/s"
          % (len(pts), args.speed, int(round(args.speed * 100))))

    t0 = time.monotonic()
    seq = 0

    def now_ms():
        return int((time.monotonic() - t0) * 1000)

    def send(ftype, payload):
        try:
            os.write(fd, build_frame(ftype, payload, now_ms()))
        except OSError as e:
            sys.stderr.write("[SEND] 写串口失败：%s\n" % e)

    try:
        if args.mode == "hb":
            while time.monotonic() - t0 < args.hold:
                send(TYPE_HB, hb_payload(status, seq))
                seq += 1
                time.sleep(0.2)
        elif args.mode == "wp":
            while time.monotonic() - t0 < args.hold:
                for _ in range(max(1, args.burst)):   # 与检测器一致：默认只发 1 帧
                    send(TYPE_WP, wp_payload(pts, args.speed))
                    if args.gap_ms > 0:
                        time.sleep(args.gap_ms / 1000.0)
                time.sleep(1.0)
        elif args.mode == "tgt":
            while time.monotonic() - t0 < args.hold:
                send(TYPE_TGT, tgt_payload(1, 91))
                time.sleep(1.0 / 13.8)
        else:
            period_hb, period_tgt, period_wp = 0.2, 1.0 / 13.8, 3.0
            next_hb = next_tgt = next_wp = 0.0
            n = {TYPE_HB: 0, TYPE_WP: 0, TYPE_TGT: 0}
            last_report = 0.0
            while time.monotonic() - t0 < args.hold:
                t = time.monotonic() - t0
                if t >= next_hb:
                    send(TYPE_HB, hb_payload(status, seq))
                    seq += 1
                    n[TYPE_HB] += 1
                    next_hb += period_hb
                if t >= next_tgt:
                    send(TYPE_TGT, tgt_payload(1, 91))
                    n[TYPE_TGT] += 1
                    next_tgt += period_tgt
                if t >= next_wp:
                    for _ in range(max(1, args.burst)):
                        send(TYPE_WP, wp_payload(pts, args.speed))
                        if args.gap_ms > 0:
                            time.sleep(args.gap_ms / 1000.0)
                    n[TYPE_WP] += max(1, args.burst)
                    next_wp += period_wp
                if t - last_report >= 2.0:
                    last_report = t
                    print("[SEND] %5.1fs  hb=%d  wp=%d  tgt=%d"
                          % (t, n[TYPE_HB], n[TYPE_WP], n[TYPE_TGT]))
                time.sleep(0.002)
        print("[SEND] 完成，共发心跳 %d 帧" % (seq if args.mode in ("hb", "mix") else 0))
        return 0
    except KeyboardInterrupt:
        print("\n[SEND] 中断")
        return 0
    finally:
        try:
            import termios
            if orig is not None:
                termios.tcsetattr(fd, termios.TCSANOW, orig)
        except Exception:
            pass
        os.close(fd)


if __name__ == "__main__":
    sys.exit(main())
