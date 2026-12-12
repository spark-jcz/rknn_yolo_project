#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""串口协议自测：给检测器一个 pty 当串口，抓取它真正发出的帧并统计。

不需要飞控、不需要 USB-TTL、不需要串口助手。脚本先建一对 pty，
把它从端软链成 <临时目录>/ttyV0，再在临时目录里放一份改过
serial_port 的配置，然后启动检测器；检测器以为自己写的是真实串口，
脚本从主端把字节流读出来，按 208 字节协议逐帧校验、统计。

原 detector_config.txt 不会被修改（临时目录是全新的，models 用软链指回项目）。

用法（板上，项目根目录）：
    python3 scripts/serial_selftest.py --duration 20
    python3 scripts/serial_selftest.py --duration 20 --video modelVideo/UEModel.mp4

退出码：0 = 基础判据全通过；1 = 有判据失败或没抓到任何帧。
"""

import argparse
import os
import pty
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import tty

FRAME_LEN = 208   # 协议 v1.2：三类帧统一 208 字节（v1.1 为 74）
TYPE_HEARTBEAT = 0x01
TYPE_WAYPOINT = 0x02
TYPE_IMAGE = 0x03

ST_VISION_ALIVE = 0x01
ST_WAYPOINT_LOADED = 0x02
ST_VIDEO_VALID = 0x04
ST_TARGET_PRESENT = 0x08


def u16(b, off):
    return b[off] | (b[off + 1] << 8)


def i16(b, off):
    v = u16(b, off)
    return v - 0x10000 if v & 0x8000 else v


def u32(b, off):
    return (b[off] | (b[off + 1] << 8) | (b[off + 2] << 16) | (b[off + 3] << 24))


def split_frames(buf):
    """从字节流中切出合法帧。返回 (帧列表, 剩余字节, 重同步丢字节数, 坏帧数)。"""
    frames = []
    dropped = 0
    bad = 0
    i = 0
    n = len(buf)
    while True:
        j = buf.find(b"\xa5\xda", i)
        if j < 0:
            # 没有帧头了，只保留最后 1 字节（可能是下个帧头的前半）
            dropped += max(0, n - i - 1)
            i = max(i, n - 1)
            break
        dropped += j - i
        i = j
        if n - i < FRAME_LEN:
            break
        cand = buf[i:i + FRAME_LEN]
        if u16(cand, 2) == FRAME_LEN and (sum(cand) & 0xFF) == 0:
            frames.append(cand)
            i += FRAME_LEN
        else:
            bad += 1
            i += 1
    return frames, buf[i:], dropped, bad


class Stats(object):
    def __init__(self):
        self.count = {TYPE_HEARTBEAT: 0, TYPE_WAYPOINT: 0, TYPE_IMAGE: 0}
        self.hb_gaps = []          # 心跳 ts 间隔 ms
        self.hb_seq = []
        self.img_ts = []
        self.img_valid = 0
        self.confs = []
        self.status_hist = {}
        self.coord_x = []
        self.coord_y = []
        self.first_ts = None
        self.last_ts = None
        self.bad = 0
        self.resync = 0
        self.other_type = 0


def feed(stats, frame):
    ftype = frame[10]
    ts = u32(frame, 4)
    if stats.first_ts is None:
        stats.first_ts = ts
    stats.last_ts = ts

    if ftype == TYPE_HEARTBEAT:
        stats.count[TYPE_HEARTBEAT] += 1
        st = frame[11]
        stats.status_hist[st] = stats.status_hist.get(st, 0) + 1
        stats.hb_seq.append(u16(frame, 13))
    elif ftype == TYPE_IMAGE:
        stats.count[TYPE_IMAGE] += 1
        stats.img_ts.append(ts)
        if frame[11]:
            stats.img_valid += 1
            stats.confs.append(frame[12])
            stats.coord_x.extend([i16(frame, 13), i16(frame, 17),
                                  i16(frame, 21), i16(frame, 25)])
            stats.coord_y.extend([i16(frame, 15), i16(frame, 19),
                                  i16(frame, 23), i16(frame, 27)])
    elif ftype == TYPE_WAYPOINT:
        stats.count[TYPE_WAYPOINT] += 1
    else:
        stats.other_type += 1


# system 模式下必须抢占的系统 gst/glib 库。
# 依据 scripts/run_yolo.sh 的实测结论：bundled runtime 是 20.04 时代闭包
# （GStreamer 1.16.2 / GLib 2.64），而 22.04 的系统插件需要 GLib 2.68+ 的
# g_memdup2，且 GStreamer 有「插件不得高于核心」的版本检查，两者不能混用。
# 只能整体切到系统栈。
SYS_LIB_DIR = "/usr/lib/aarch64-linux-gnu"
PRELOAD_LIBS = [
    "libgstreamer-1.0.so.0",
    "libgstbase-1.0.so.0",
    "libgstvideo-1.0.so.0",
    "libgstaudio-1.0.so.0",
    "libgstapp-1.0.so.0",
    "libgstpbutils-1.0.so.0",
    "libgstrtp-1.0.so.0",
    "libgsttag-1.0.so.0",
    "libgstnet-1.0.so.0",
    "libgstcontroller-1.0.so.0",
    "libglib-2.0.so.0",
    "libgobject-2.0.so.0",
    "libgio-2.0.so.0",
    "libgmodule-2.0.so.0",
    "libselinux.so.1",
    "libz.so.1",
]


def build_runtime_env(root, plugin_mode="system"):
    """构造检测器子进程的环境。

    plugin_mode=system（默认）：走系统 GStreamer 插件，并用 LD_PRELOAD 抢占
        系统 gst/glib 库。检测器是编译期写死的 DT_RPATH（CMake 用了
        --disable-new-dtags），优先级高于 LD_LIBRARY_PATH，所以只有 LD_PRELOAD
        能把它指向的 bundled 旧库压下去。否则系统插件加载时报
        undefined symbol: gst_type_mark_as_plugin_api。
    plugin_mode=bundled：还原原行为，仅供对照。
    """
    env = dict(os.environ)

    opencv_plugin = os.path.join(root, "third_party", "opencv", "lib", "aarch64")
    if os.path.isdir(opencv_plugin):
        env["OPENCV_VIDEOIO_PLUGIN_PATH"] = opencv_plugin

    # 无论哪种模式，先清掉从外层 shell 继承来的 GStreamer 变量，
    # 避免父环境残留影响判定
    for key in ("GST_PLUGIN_SYSTEM_PATH_1_0", "GST_PLUGIN_PATH_1_0",
                "GST_PLUGIN_SCANNER"):
        env.pop(key, None)

    if plugin_mode == "bundled":
        gst_plugins = os.path.join(root, "third_party", "runtime", "plugins",
                                   "gstreamer-1.0")
        if os.path.isdir(gst_plugins):
            env["GST_PLUGIN_SYSTEM_PATH_1_0"] = gst_plugins
            env["GST_PLUGIN_PATH_1_0"] = gst_plugins
        scanner = os.path.join(root, "third_party", "runtime", "bin",
                               "gst-plugin-scanner")
        if os.path.isfile(scanner):
            env["GST_PLUGIN_SCANNER"] = scanner
    else:
        found = [os.path.join(SYS_LIB_DIR, name) for name in PRELOAD_LIBS]
        found = [p for p in found if os.path.exists(p)]
        if found:
            env["LD_PRELOAD"] = " ".join(found)
        else:
            sys.stderr.write("[SELFTEST] 警告：没找到系统 gst/glib 库，"
                             "LD_PRELOAD 未设置，视频源大概率打不开\n")

    qt_plugin = os.path.join(root, "third_party", "runtime", "plugins", "qt")
    if os.path.isdir(qt_plugin):
        env["QT_PLUGIN_PATH"] = qt_plugin

    return env


# 本地视频文件后缀：这些走 ffmpeg 后端最省事，完全不碰 GStreamer 依赖链
VIDEO_FILE_EXTS = (".mp4", ".avi", ".mkv", ".mov", ".flv", ".ts", ".m4v")


def build_config(src_path, dst_path, serial_port, video, backend=None):
    with open(src_path, "r") as fp:
        lines = fp.read().splitlines()

    out = []
    seen_port = seen_show = seen_video = seen_backend = False
    for line in lines:
        key = line.split("=", 1)[0].strip() if "=" in line else ""
        if key == "serial_port":
            out.append("serial_port=" + serial_port)
            seen_port = True
        elif key == "no_show":
            out.append("no_show=1")
            seen_show = True
        elif key == "video_source" and video:
            out.append("video_source=" + video)
            seen_video = True
        elif key in ("camera_backend", "backend") and backend:
            out.append("camera_backend=" + backend)
            seen_backend = True
        else:
            out.append(line)
    if not seen_port:
        out.append("serial_port=" + serial_port)
    if not seen_show:
        out.append("no_show=1")
    if video and not seen_video:
        out.append("video_source=" + video)
    if backend and not seen_backend:
        out.append("camera_backend=" + backend)

    with open(dst_path, "w") as fp:
        fp.write("\n".join(out) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--duration", type=float, default=20.0,
                    help="统计时长（秒），不含模型加载与首帧等待")
    ap.add_argument("--binary", default=None,
                    help="检测器路径，默认自动找 build/rknn_yolo_detector")
    ap.add_argument("--video", default=None,
                    help="覆盖 video_source（可指向本地 mp4，脱离 RTP 流测试）")
    ap.add_argument("--backend", default=None,
                    help="覆盖 camera_backend，例如 ffmpeg / gstreamer / v4l2。"
                         "指向本地视频文件时默认 ffmpeg")
    ap.add_argument("--plugin-mode", default="system", choices=("system", "bundled"),
                    help="GStreamer 插件来源，默认 system（与 run_yolo.sh 一致）")
    ap.add_argument("--first-frame-timeout", type=float, default=40.0,
                    help="等待首帧的最长秒数")
    args = ap.parse_args()

    root = os.path.abspath(os.path.dirname(os.path.dirname(__file__)))
    binary = args.binary or os.path.join(root, "build", "rknn_yolo_detector")
    if not os.path.isfile(binary):
        sys.stderr.write("找不到检测器可执行文件：%s\n" % binary)
        return 1
    binary = os.path.abspath(binary)

    # 子进程的 cwd 是临时目录，相对路径必须先按当前目录解析成绝对路径
    if args.video and not os.path.isabs(args.video):
        args.video = os.path.abspath(args.video)
        if not os.path.exists(args.video):
            sys.stderr.write("找不到视频文件：%s\n" % args.video)
            return 1

    # 本地视频文件默认走 ffmpeg：GStreamer 打开文件要 uridecodebin
    # （libgstplayback + 一整套 decodebin 依赖），在 bundled/系统混用环境下
    # 很容易崩；ffmpeg 后端是一条直路，离线自测不该在这上面耗时间。
    if (args.video and not args.backend
            and args.video.lower().endswith(VIDEO_FILE_EXTS)):
        args.backend = "ffmpeg"

    src_cfg = os.path.join(root, "detector_config.txt")
    if not os.path.isfile(src_cfg):
        sys.stderr.write("找不到配置：%s\n" % src_cfg)
        return 1

    tmpdir = tempfile.mkdtemp(prefix="serial_selftest_")
    proc = None
    try:
        # 模型与标签都是相对 cwd 的路径，软链过去即可，不动原文件
        models_src = os.path.join(root, "models")
        if os.path.isdir(models_src):
            os.symlink(models_src, os.path.join(tmpdir, "models"))

        master, slave = pty.openpty()
        tty.setraw(slave)
        dev_link = os.path.join(tmpdir, "ttyV0")
        os.symlink(os.ttyname(slave), dev_link)

        build_config(src_cfg, os.path.join(tmpdir, "detector_config.txt"),
                     dev_link, args.video, args.backend)

        print("[SELFTEST] 临时目录 %s" % tmpdir)
        print("[SELFTEST] 串口替身 %s -> %s" % (dev_link, os.ttyname(slave)))
        if args.video:
            print("[SELFTEST] video_source 覆盖为 %s" % args.video)
        if args.backend:
            print("[SELFTEST] camera_backend 覆盖为 %s" % args.backend)
        print("[SELFTEST] GStreamer 插件模式：%s" % args.plugin_mode)
        print("[SELFTEST] 启动：%s" % binary)

        env = build_runtime_env(root, args.plugin_mode)
        proc = subprocess.Popen([binary], cwd=tmpdir, env=env)
        os.set_blocking(master, False)

        stats = Stats()
        buf = b""
        deadline = time.time() + args.first_frame_timeout
        got_first = False

        # ---- 阶段一：等首帧 ----
        while time.time() < deadline:
            if proc.poll() is not None:
                sys.stderr.write("[SELFTEST] 检测器已退出（code=%s），"
                                 "没能抓到帧\n" % proc.returncode)
                return 1
            r, _, _ = select.select([master], [], [], 0.1)
            if not r:
                continue
            try:
                chunk = os.read(master, 65536)
            except OSError:
                continue
            if not chunk:
                continue
            buf += chunk
            frames, buf, dropped, bad = split_frames(buf)
            stats.resync += dropped
            stats.bad += bad
            for f in frames:
                feed(stats, f)
                got_first = True
            if got_first:
                break

        if not got_first:
            sys.stderr.write("[SELFTEST] %.0f 秒内没有收到任何合法帧\n"
                             % args.first_frame_timeout)
            return 1

        # ---- 阶段二：统计 duration 秒 ----
        print("[SELFTEST] 已收到首帧，开始统计 %.0f 秒…\n" % args.duration)
        run_start = time.time()
        run_until = run_start + args.duration
        last_hb_ts = None
        while time.time() < run_until:
            if proc.poll() is not None:
                sys.stderr.write("[SELFTEST] 检测器中途退出（code=%s）\n"
                                 % proc.returncode)
                break
            r, _, _ = select.select([master], [], [], 0.05)
            if not r:
                continue
            try:
                chunk = os.read(master, 65536)
            except OSError:
                continue
            if not chunk:
                continue
            buf += chunk
            frames, buf, dropped, bad = split_frames(buf)
            stats.resync += dropped
            stats.bad += bad
            for f in frames:
                feed(stats, f)
                if f[10] == TYPE_HEARTBEAT:
                    ts = u32(f, 4)
                    if last_hb_ts is not None:
                        stats.hb_gaps.append(ts - last_hb_ts)
                    last_hb_ts = ts

        return report(stats, max(0.001, time.time() - run_start))
    finally:
        if proc is not None and proc.poll() is None:
            proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(tmpdir, ignore_errors=True)


def report(stats, duration):
    total = sum(stats.count.values())
    print("=" * 62)
    print("串口协议自测报告")
    print("=" * 62)
    print("总帧数 %d，统计时长 %.1fs" % (total, duration))
    print("  0x01 心跳 %d 帧" % stats.count[TYPE_HEARTBEAT])
    print("  0x02 航迹 %d 帧（联调时由 send_waypoints.py 触发）" % stats.count[TYPE_WAYPOINT])
    print("  0x03 图像 %d 帧" % stats.count[TYPE_IMAGE])
    if len(stats.img_ts) >= 2:
        cover = (stats.img_ts[-1] - stats.img_ts[0]) / 1000.0
        if cover < duration * 0.8:
            print("       图像仅覆盖 %.1fs / %.1fs（视频源提前结束或中途断流）"
                  % (cover, duration))
    if stats.other_type:
        print("  非法 frame_type %d 帧" % stats.other_type)
    print("  校验失败 %d，重同步丢字节 %d" % (stats.bad, stats.resync))

    results = []

    # 心跳是「空闲填充」：有目标时让位给 0x03，所以不能再拿 hb/时长 当 5Hz 判据。
    # 有目标的段只用两条硬要求：① 心跳不能被挤密（间隔不短于 190ms）
    # ② seq 必须连续（暂停期间不自增，恢复后 = 停止前 +1）。
    hb = stats.count[TYPE_HEARTBEAT]
    has_target = stats.img_valid > 0
    if has_target:
        if stats.hb_gaps:
            med = sorted(stats.hb_gaps)[len(stats.hb_gaps) // 2]
            results.append(("心跳让位（有目标）", med >= 190,
                            "中位间隔 %d ms，共 %d 帧（有效目标帧 %d）"
                            % (med, hb, stats.img_valid)))
        else:
            results.append(("心跳让位（有目标）", True,
                            "全程 0 帧（有效目标帧 %d），符合预期"
                            % stats.img_valid))
    elif hb >= 2 and duration > 0:
        hz = hb / duration
        ok = 4.5 <= hz <= 5.5
        results.append(("心跳 5Hz", ok, "%.2f Hz" % hz))

    # 心跳周期：只有「全程无目标」时间隔才有 200ms 的确定含义
    if stats.hb_gaps and not has_target:
        gaps = sorted(stats.hb_gaps)
        med = gaps[len(gaps) // 2]
        ok = 190 <= med <= 210
        results.append(("心跳周期 200ms", ok,
                        "中位 %d ms（最小 %d / 最大 %d）"
                        % (med, gaps[0], gaps[-1])))

    # 心跳 seq：必须逐帧 +1。若让位期间也自增，这里会成片报跳号。
    if len(stats.hb_seq) >= 2:
        jumps = sum(1 for a, b in zip(stats.hb_seq, stats.hb_seq[1:])
                    if (b - a) % 65536 != 1)
        results.append(("心跳 seq 连续", jumps == 0,
                        "%d 处跳号 / 共 %d 帧" % (jumps, len(stats.hb_seq))))

    # 图像频率：以相邻帧 ts 间隔的中位数衡量，不能用「帧数 / 统计时长」。
    # 图像帧只在视频有效时发送，而本地 mp4 播完、RTP 断流都会留下大段空窗；
    # 用总时长做分母会把正常节拍算成 1/4 甚至更低（实测 3.39Hz 就是这么来的）。
    img = stats.count[TYPE_IMAGE]
    if len(stats.img_ts) >= 3:
        gaps = sorted(b - a for a, b in zip(stats.img_ts, stats.img_ts[1:]))
        med = gaps[len(gaps) // 2]
        hz = 1000.0 / med if med > 0 else 0.0
        cover = (stats.img_ts[-1] - stats.img_ts[0]) / 1000.0
        ok = 12.5 <= hz <= 15.0
        results.append(("图像 13.8Hz", ok,
                        "中位间隔 %d ms（%.2f Hz），范围 %d~%d ms，覆盖 %.1fs"
                        % (med, hz, gaps[0], gaps[-1], cover)))
    elif img >= 2:
        results.append(("收到图像帧", False,
                        "共 %d 帧但无法计算节拍，请延长统计时长" % img))
    else:
        results.append(("收到图像帧", False,
                        "共 %d 帧，请确认视频源是否在推流" % img))

    # 帧完整性
    results.append(("无坏帧", stats.bad == 0 and stats.resync == 0,
                    "坏帧 %d / 丢字节 %d" % (stats.bad, stats.resync)))

    if stats.status_hist:
        hist = ", ".join("0x%02X×%d" % (k, v)
                         for k, v in sorted(stats.status_hist.items()))
        print("\nstatus 分布：%s" % hist)
        bits = []
        for val in sorted(stats.status_hist):
            name = []
            if val & ST_VISION_ALIVE:
                name.append("ALIVE")
            if val & ST_WAYPOINT_LOADED:
                name.append("WP")
            if val & ST_VIDEO_VALID:
                name.append("VIDEO")
            if val & ST_TARGET_PRESENT:
                name.append("TGT")
            bits.append("0x%02X=%s" % (val, "+".join(name) if name else "无"))
        print("           即 %s" % "，".join(bits))
        alive_ok = all(v & ST_VISION_ALIVE for v in stats.status_hist)
        results.append(("bit0 ALIVE 恒置", alive_ok, ""))

    if img > 0:
        ratio = 100.0 * stats.img_valid / img
        print("\n图像帧 valid=1 占比 %.1f%%（%d/%d）"
              % (ratio, stats.img_valid, img))
        if stats.confs:
            print("conf 范围 %d ~ %d（uint8 百分比）"
                  % (min(stats.confs), max(stats.confs)))
        if stats.coord_x and stats.coord_y:
            print("四角坐标范围：x[%d, %d]  y[%d, %d]"
                  % (min(stats.coord_x), max(stats.coord_x),
                     min(stats.coord_y), max(stats.coord_y)))
            print("  （y 向下为正：目标在画面下半部时应出现正值）")

    print("\n" + "-" * 62)
    failed = 0
    for name, ok, detail in results:
        mark = "PASS" if ok else "FAIL"
        if not ok:
            failed += 1
        print("[%s] %-18s %s" % (mark, name, detail))
    print("-" * 62)

    if failed == 0:
        print("基础判据全部通过。坐标符号与目标选择需要对着画面人工确认。")
        return 0
    print("有 %d 项判据未通过。" % failed)
    return 1


if __name__ == "__main__":
    sys.exit(main())
