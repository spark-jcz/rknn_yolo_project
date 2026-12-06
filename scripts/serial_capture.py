#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""串口抓包解码：从真实 ttyS 读取 208 字节协议帧，逐帧校验并解码。

检测器只写不读，所以本脚本另开一个 fd 读同一个端口不会干扰它。

用法：
    python3 scripts/serial_capture.py --duration 15
    python3 scripts/serial_capture.py --port /dev/ttyS9 --duration 30 --detail 6
"""

import argparse
import os
import struct
import sys
import time

FRAME_LEN = 208     # 协议 v1.2：三类帧统一 208 字节（v1.1 为 74）
WP_MAX = 16         # 单帧最多航迹点
MAGIC = b"\xA5\xDA"
TYPE_HEARTBEAT = 0x01
TYPE_WAYPOINT = 0x02
TYPE_IMAGE = 0x03

TYPE_NAME = {TYPE_HEARTBEAT: "0x01 心跳", TYPE_WAYPOINT: "0x02 航迹", TYPE_IMAGE: "0x03 图像"}

ST_BITS = [
    (0x01, "ALIVE"),
    (0x02, "WP"),
    (0x04, "VIDEO"),
    (0x08, "TGT"),
]


def status_text(st):
    names = [name for bit, name in ST_BITS if st & bit]
    return "0x%02X(%s)" % (st, "+".join(names) if names else "无")


def open_port(path, baud, do_config):
    """打开串口。do_config 为 False 时只读，绝不改动 termios。

    termios 是设备级共享的：检测器也在用同一个 tty，改配置会同时影响它。
    默认不做任何修改，避免出现「抓包把线上数据搞成乱码」这种事；
    确实需要时用 --config-port 显式开启，且退出时会恢复原属性。
    """
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    if not do_config:
        return fd, None

    import termios

    orig = termios.tcgetattr(fd)
    a = list(orig)

    a[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
              | termios.INLCR | termios.IGNCR | termios.ICRNL
              | termios.IXON | termios.IXOFF | termios.IXANY)
    a[1] &= ~termios.OPOST
    # 关键：先清 CSIZE 再置 CS8，不能整段覆盖 c_cflag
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


def restore_port(fd, orig):
    """恢复打开时的串口属性；orig 为 None 表示当初没改过。"""
    if orig is None:
        return True
    import termios
    try:
        termios.tcsetattr(fd, termios.TCSANOW, orig)
        return True
    except Exception:
        return False


def checksum_ok(f):
    # 协议 v1.2：整帧 208 字节累加，低 8 位为 0
    return (sum(f) & 0xFF) == 0


def decode(f):
    """返回 (类型名, 摘要字符串, 用于判重的 payload 字节)"""
    ftype = f[10]
    ts = struct.unpack_from("<I", f, 4)[0]
    if ftype == TYPE_HEARTBEAT:
        st = f[11]
        seq = struct.unpack_from("<H", f, 13)[0]
        return ("心跳", "ts=%-7d status=%s seq=%d" % (ts, status_text(st), seq), f[11:13] + f[13:15])
    if ftype == TYPE_WAYPOINT:
        speed = struct.unpack_from("<H", f, 11)[0]
        n_pts = f[13]
        desc = "speed=%-4d cm/s n=%d" % (speed, n_pts)
        if 1 <= n_pts <= WP_MAX:
            pts = struct.unpack_from("<%df" % (3 * n_pts), f, 14)
            for i in range(n_pts):
                desc += " wp%d=(%.1f,%.1f,%.1f)" % (
                    i, pts[i * 3], pts[i * 3 + 1], pts[i * 3 + 2])
        else:
            desc += "（点数越界，不解析坐标）"
        # 判重范围随点数收放：补 0 区不参与，否则点数变了也可能被判成同一份
        return ("航迹", "ts=%-7d %s" % (ts, desc), bytes(f[11:14 + 12 * WP_MAX]))
    if ftype == TYPE_IMAGE:
        valid = f[11]
        conf = f[12]
        box = struct.unpack_from("<4h", f, 13)
        tl, br = box[0:2], box[2:4]
        desc = "ts=%-7d valid=%d conf=%-3d LT=(%d,%d) BR=(%d,%d)" % (
            ts, valid, conf, tl[0], tl[1], br[0], br[1])
        return ("图像", desc, bytes(f[11:13]))
    return ("未知0x%02X" % ftype, "ts=%d" % ts, bytes(f))


class Stats(object):
    def __init__(self):
        self.count = {}
        self.total_bytes = 0
        self.bad = 0
        self.dropped = 0
        self.status_hist = {}
        self.wp_runs = []        # [(payload, [ts...])] 连续相同 payload 视为一簇
        self.image_valid = 0
        self.image_total = 0
        self.image_ts = []
        self.first = []          # 每类抓到的前 3 帧原始字节
        self.detail = {}         # 类型名 -> [摘要...]

    def feed(self, f):
        name, desc, key = decode(f)
        self.count[name] = self.count.get(name, 0) + 1
        if name == "心跳":
            st = f[11]
            self.status_hist[st] = self.status_hist.get(st, 0) + 1
        elif name == "航迹":
            ts = struct.unpack_from("<I", f, 4)[0]
            # 连发的 3 帧间隔只有几毫秒；隔了几百毫秒以上的相同内容是新的一轮发送
            if (self.wp_runs and self.wp_runs[-1][0] == key
                    and ts - self.wp_runs[-1][1][-1] <= 200):
                self.wp_runs[-1][1].append(ts)
            else:
                self.wp_runs.append((key, [ts]))
        elif name == "图像":
            self.image_total += 1
            if f[11]:
                self.image_valid += 1
            self.image_ts.append(struct.unpack_from("<I", f, 4)[0])
        # 每类留 3 帧摘要，方便人工核对字段
        self.detail.setdefault(name, [])
        if len(self.detail[name]) < 3:
            self.detail[name].append((desc, bytes(f)))


def split_chunk(buf, chunk, stats):
    """把新到的字节追加进 buf，切出完整帧喂给 stats。buf 里保留不足一帧的尾巴。"""
    buf.extend(chunk)
    stats.total_bytes += len(chunk)
    while True:
        idx = buf.find(MAGIC)
        if idx < 0:
            stats.dropped += len(buf)
            buf.clear()
            return
        if idx > 0:
            stats.dropped += idx
            del buf[:idx]
        if len(buf) < FRAME_LEN:
            return
        cand = bytes(buf[:FRAME_LEN])
        # len 字段是整帧长度（208），不是 payload 长度
        if struct.unpack_from("<H", cand, 2)[0] != FRAME_LEN:
            stats.bad += 1
            del buf[:1]
            continue
        if not checksum_ok(cand):
            stats.bad += 1
            del buf[:1]
            continue
        stats.feed(cand)
        del buf[:FRAME_LEN]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyS9")
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--duration", type=float, default=15.0)
    ap.add_argument("--config-port", action="store_true",
                    help="显式把端口设为 8N1 raw（默认不动，退出时恢复）")
    args = ap.parse_args()

    try:
        fd, orig_attr = open_port(args.port, args.baud, args.config_port)
    except Exception as exc:
        sys.stderr.write("打开 %s 失败：%s\n" % (args.port, exc))
        return 1

    print("[CAP] 监听 %s @ %d，采样 %.0f 秒%s…"
          % (args.port, args.baud, args.duration,
             "" if args.config_port else "（只读，不改端口配置）"))
    stats = Stats()
    buf = bytearray()
    deadline = time.time() + args.duration
    try:
        while time.time() < deadline:
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                time.sleep(0.005)
                continue
            except OSError as exc:
                sys.stderr.write("读取出错：%s\n" % exc)
                break
            if not chunk:
                time.sleep(0.005)
                continue
            split_chunk(buf, chunk, stats)
    finally:
        restored = restore_port(fd, orig_attr)
        os.close(fd)
        if not restored:
            sys.stderr.write("[CAP] 警告：串口属性未能恢复，建议重启检测器重新初始化\n")

    print("")
    print("=" * 74)
    print("串口抓包结果（%s，采样 %.1f 秒）" % (args.port, args.duration))
    print("=" * 74)
    total = sum(stats.count.values())
    print("读取字节 %d，有效帧 %d，坏帧 %d，重同步丢字节 %d"
          % (stats.total_bytes, total, stats.bad, stats.dropped))
    if stats.total_bytes == 0:
        print("")
        print("[提示] 一个字节都没读到：")
        print("  · 在板子上读 ttyS9 是读不到数据的 —— 这条链路是单向的，")
        print("    板子只从 TX 发出去，RX 线上没有数据。线上抓包请在 PC 侧用串口助手。")
        print("  · 若确实接了回环或对端有回传，再确认检测器在运行且已打印")
        print("    「[SERIAL] 串口打开成功」")
    elif total == 0:
        print("")
        print("[提示] 收到 %d 字节但切不出任何合法帧，线上数据格式不对。"
              % stats.total_bytes)
        print("  最常见原因：串口字符长度被改成 5/7 位（termios 被别的程序改过），")
        print("  或波特率不一致。重启检测器即可恢复成 8N1。")
    for label in ("心跳", "航迹", "图像"):
        if label in stats.count:
            print("  %s：%d 帧" % (label, stats.count[label]))
    for name in stats.count:
        if name not in ("心跳", "航迹", "图像"):
            print("  %s：%d 帧" % (name, stats.count[name]))

    if stats.status_hist:
        parts = ["%s×%d" % (status_text(k), v) for k, v in sorted(stats.status_hist.items())]
        print("status 分布：" + "，".join(parts))

    if stats.image_total:
        print("图像帧 valid=1 占比 %.1f%%（%d/%d）"
              % (100.0 * stats.image_valid / stats.image_total,
                 stats.image_valid, stats.image_total))
        if len(stats.image_ts) >= 2:
            gaps = [b - a for a, b in zip(stats.image_ts, stats.image_ts[1:]) if 0 < b - a < 5000]
            if gaps:
                gaps.sort()
                print("图像帧间隔中位数 %d ms（约 %.2f Hz）"
                      % (gaps[len(gaps) // 2], 1000.0 / max(1, gaps[len(gaps) // 2])))

    if stats.wp_runs:
        print("")
        print("航迹簇：共 %d 簇（每簇应为连发的 3 帧）" % len(stats.wp_runs))
        for i, (payload, ts_list) in enumerate(stats.wp_runs):
            speed = struct.unpack_from("<H", payload, 0)[0]
            pts = struct.unpack_from("<15f", payload, 2)
            desc = "  簇%d  %d 帧  ts=%s  speed=%d cm/s  wp0=(%.1f,%.1f,%.1f)  wp4=(%.1f,%.1f,%.1f)" % (
                i + 1, len(ts_list), ",".join(str(t) for t in ts_list), speed,
                pts[0], pts[1], pts[2], pts[12], pts[13], pts[14])
            print(desc)
        if len(stats.wp_runs) >= 2:
            first_ts = []
            for _, ts_list in stats.wp_runs:
                first_ts.append(ts_list[0])
            gaps = [b - a for a, b in zip(first_ts, first_ts[1:])]
            print("  簇间隔：%s ms" % ", ".join(str(g) for g in gaps))
    else:
        print("")
        print("航迹簇：0 簇（若刚发过包，检查 0x02 是否真的上了串口）")

    # 每类抓到的前 3 帧摘要，便于人工核对字段
    for label in ("心跳", "航迹", "图像"):
        if label in stats.detail and stats.detail[label]:
            print("")
            print("— %s 样本 —" % label)
            for desc, raw in stats.detail[label]:
                print("  " + desc)
            print("  原始字节：" + " ".join("%02X" % b for b in stats.detail[label][0][1]))
    print("=" * 74)
    return 0


if __name__ == "__main__":
    sys.exit(main())
