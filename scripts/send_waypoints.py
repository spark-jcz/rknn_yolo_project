#!/usr/bin/env python3
"""模拟总控机向检测器下发航迹（E 包联调用）。

报文格式与 receive/subscribe.py 一致：
    0x06 + uint32 LE len + UTF-8 JSON

检测器侧行为（见 src/yolo_main.cpp 的 waypointLoop）：
  - 首次收到      -> 视为起飞装订，发 1 帧 0x02
  - 内容变化      -> 发 1 帧 0x02
  - 内容未变      -> 不发送、不重发（不发第二遍，也不会因超时而补发）
  - 因此重复发送同一份航迹，检测器只会发 1 帧；要再触发一次必须改动内容

用法：
  python3 scripts/send_waypoints.py                  # 发一份标准 5 点航迹
  python3 scripts/send_waypoints.py --speed 1.5      # 改速度（m/s）
  python3 scripts/send_waypoints.py --points 3       # 3 点（合法：飞完 3 点悬停）
  python3 scripts/send_waypoints.py --points 16      # 上限 16 点
  python3 scripts/send_waypoints.py --points 17      # 超限，验证整份被拒绝
  python3 scripts/send_waypoints.py --bad-json       # 发残缺 JSON
  python3 scripts/send_waypoints.py --hold 30        # 每 2 秒重发，持续 30 秒
  python3 scripts/send_waypoints.py --type 0x07      # 非航迹报文，验证被忽略
  python3 scripts/send_waypoints.py --dry-run        # 只打印不发送
"""

import argparse
import json
import socket
import struct
import sys
import time

# 取自 receive/test_waypoints.json（协议文档 3.4 节），NED，z 向下为正
DEFAULT_WP = [
    [10.017395, -5.391860, -32.995811],
    [63.372547, -47.730976, -40.406925],
    [59.470989, -116.934502, -26.065187],
    [70.828148, -113.570854, -0.313954],
    [343.598724, -105.124695, 3.218669],
]


def make_waypoints(n):
    """取前 n 个标准点；不足则沿最后两点方向外推，超过 5 个也一样。"""
    pts = [list(p) for p in DEFAULT_WP[:n]]
    while len(pts) < n:
        prev = pts[-2] if len(pts) >= 2 else [0.0, 0.0, 0.0]
        last = pts[-1]
        pts.append([last[i] + (last[i] - prev[i]) for i in range(3)])
    return pts


def build_packet(payload_obj, ftype, bad_json):
    if bad_json:
        body = b'{"speed": 2.0, "waypoints": [[1,2,3],'
    else:
        body = json.dumps(payload_obj, separators=(",", ":")).encode("utf-8")
    return bytes([ftype]) + struct.pack("<I", len(body)) + body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1", help="检测器地址")
    ap.add_argument("--port", type=int, default=5005, help="检测器 UDP 端口")
    ap.add_argument("--speed", type=float, default=2.0, help="速度 m/s，缺省 2.0")
    ap.add_argument("--points", type=int, default=5,
                    help="航迹点数，合法范围 1-16；超限会被检测器整份拒绝")
    ap.add_argument("--hold", type=float, default=0.0,
                    help="持续发送的秒数；0 表示按 --count 发完即止")
    ap.add_argument("--count", type=int, default=1, help="不设 --hold 时的发送次数")
    ap.add_argument("--delay", type=float, default=2.0,
                    help="多次发送之间的间隔秒数")
    ap.add_argument("--type", type=lambda s: int(s, 0), default=0x06,
                    help="报文类型字节，默认 0x06")
    ap.add_argument("--bad-json", action="store_true", help="发送残缺 JSON")
    ap.add_argument("--dry-run", action="store_true", help="只打印，不真正发送")
    args = ap.parse_args()

    pts = make_waypoints(args.points)
    payload = {"speed": args.speed, "waypoints": pts}
    pkt = build_packet(payload, args.type, args.bad_json)

    print("[SEND] target udp://%s:%d  type=0x%02X  total=%d 字节"
          % (args.host, args.port, args.type, len(pkt)))
    if args.bad_json:
        print("[SEND] payload（故意残缺）：%s" % pkt[5:].decode("utf-8", "replace"))
    else:
        print("[SEND] payload：%s" % pkt[5:].decode("utf-8", "replace"))
        print("[SEND] 点数 %d，speed %.2f m/s -> %d cm/s"
              % (len(pts), args.speed, int(args.speed * 100 + 0.5)))

    if args.dry_run:
        print("[SEND] --dry-run，不发送")
        return 0

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sent = 0
    try:
        if args.hold > 0:
            deadline = time.time() + args.hold
            print("[SEND] 持续发送 %.0f 秒，每 %.1f 秒一次；"
                  "观察检测器是否只在第 1 次和满 10 秒时发帧" % (args.hold, args.delay))
            while time.time() < deadline:
                sock.sendto(pkt, (args.host, args.port))
                sent += 1
                print("[SEND] #%d %s" % (sent, time.strftime("%H:%M:%S")))
                time.sleep(args.delay)
        else:
            for i in range(args.count):
                sock.sendto(pkt, (args.host, args.port))
                sent += 1
                print("[SEND] #%d %s" % (sent, time.strftime("%H:%M:%S")))
                if i + 1 < args.count:
                    time.sleep(args.delay)
    except KeyboardInterrupt:
        print()
    finally:
        sock.close()

    print("[SEND] 共发送 %d 包" % sent)
    return 0


if __name__ == "__main__":
    sys.exit(main())
