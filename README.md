# RK3588 RKNN YOLO 检测工程

`rknn_yolo_project` 是一个可在 RK3588/aarch64 上原生编译的独立 RKNN C++
YOLO 检测工程。工程保留原检测程序的核心架构：

```text
OpenCV VideoCapture → 有界帧队列 → RKNN 推理线程池 → 结果队列 → 绘制/显示
```

每个推理 worker 独立持有一个 RKNN context，并通过 `yolo_core_sequence` 绑定 NPU 核心。

PT 模型转换为 RKNN、INT8 校准以及板端接入验收见
[PT_TO_RKNN_GUIDE.md](PT_TO_RKNN_GUIDE.md)。
其中 PT→ONNX 的一键导出与结构检查脚本位于
[conversion/](conversion/README.md)，必须在 x86_64 Linux 主机执行。

## 目录结构

```text
rknn_yolo_project/
├── detector_config.txt              # 检测配置
├── models/uav.rknn                  # 默认 YOLO RKNN 模型
├── include/、src/                   # 标准 YOLO 检测实现
├── conversion/                      # x86_64 Linux 上的 PT→ONNX 工具
├── third_party/                     # RKNN、OpenCV 与运行时依赖
├── scripts/                         # 构建、依赖打包和运行脚本
└── tests/                           # YOLO 配置与 NPU 核心测试
```

## 在 RK3588 上一次性准备第三方依赖

工程已在 `third_party/rknn` 中包含 RKNN runtime。完整且 ABI 匹配的
aarch64 OpenCV SDK 必须从最终运行的 RK3588 板端导入：当前源工作区中已有的
OpenCV 包缺少程序所需的 `videoio` 和 `highgui`。

以下命令必须在 **RK3588/aarch64 Linux 板端**执行，并从项目根目录
`rknn_yolo_project/` 开始。首次执行时，依赖导入和构建需要完整的板端 OpenCV 开发文件；
仅复制运行时 `.so` 文件不能满足编译要求。

```bash
cd rknn_yolo_project
bash scripts/vendor_opencv_from_rk3588.sh
bash scripts/build.sh
bash scripts/collect_runtime_deps.sh
```

`vendor_opencv_from_rk3588.sh` 默认从 `/usr/include/opencv4` 和
`/usr/lib/aarch64-linux-gnu` 导入 OpenCV。若板端安装位置不同，可在执行脚本前设置
`OPENCV_INCLUDE_SOURCE`、`OPENCV_LIB_SOURCE` 为实际路径。`build.sh` 每次执行都会删除并
重建项目内的 `build/` 目录；不要在该目录保存手工文件。

最后一个脚本会将 GUI、视频编解码等非 glibc 的递归动态依赖收集到
`third_party/runtime/aarch64`，生成 SHA-256 清单并验证依赖闭包。
`third_party` 之外仅允许使用目标操作系统提供的动态加载器和 glibc 基础库。
NPU 驱动、内核驱动以及 V4L2 设备节点仍必须由目标系统提供。

若板端存在 GStreamer/Qt 插件目录或 `gst-plugin-scanner`，导入脚本也会将其
复制到 `third_party/runtime`；`run_yolo.sh` 会设置对应的插件搜索路径。
若路径不是默认位置，可通过 `GSTREAMER_PLUGIN_SOURCE`、
`QT_PLUGIN_SOURCE` 或 `GSTREAMER_PLUGIN_SCANNER_SOURCE` 覆盖。

## 编译与测试

工程只允许在 aarch64 RK3588/Linux 上原生编译，脚本会拒绝非 aarch64 主机：

```bash
bash scripts/build.sh
bash scripts/verify_runtime_closure.sh
ctest --test-dir build --output-on-failure
```

`rknn_yolo_support_tests` 会验证所有允许的 NPU 核心标记和掩码映射。
`rknn_yolo_rejects_invalid_core_sequence` 会确认 worker 数量与核心序列长度
不一致时，程序会在初始化 RKNN 前拒绝该配置。

## 运行

先按设备实际情况修改 `detector_config.txt`，再执行：

```bash
bash scripts/run_yolo.sh
```

默认配置与来源检测程序保持一致：

```text
model_path=models/uav.rknn
video_source=81
yolo_thread_num=6
yolo_core_sequence=2,2,0,2,2,1
```

上述 `video_source=81`、相机分辨率、帧率和阈值均是保留的旧默认值，并不代表每块板端都可用。
首次运行应先改成实际相机编号或实际文件/RTSP 地址；接入新模型时也不应直接沿用默认
`models/uav.rknn`。

所有 `model_path` 和 `labelName_path` 的相对路径均相对于项目根目录：
`run_yolo.sh` 会先进入该目录再启动程序。替换模型时，应同时更新这两个配置项，例如：

```text
model_path=models/your_model.rknn           # 换成实际 RKNN 文件名
labelName_path=models/your_model.names.txt  # 换成实际标签文件名
```

标签文件必须由使用者创建，且一行一个类别、从第 1 行开始依次对应模型的类别 ID `0, 1, ...`。
多类别模型不能将 `labelName_path` 留空；空路径时程序只使用默认类别名 `uav`。

`video_source` 支持相机编号、视频文件路径、RTSP 地址，或当前 OpenCV 构建支持的其他输入源。
常见配置示例：

```text
# V4L2 相机：0 表示相机编号；也可将 /dev/video0 写为设备路径。
video_source=0
camera_backend=v4l2

# 本地视频文件：改为实际文件路径，通常使用 any。
video_source=/home/user/input.mp4
camera_backend=any

# RTSP：改为实际地址；使用 gstreamer 前须确保其插件闭包已导入。
video_source=rtsp://user:password@host/stream
camera_backend=gstreamer
```

`camera_backend` 只识别 `v4l2`、`gstreamer` 和 `any`；其他字符串会按 `any` 处理。
`camera_fourcc` 需要是恰好四个字符的编码名（如 `MJPG`），否则不会设置该属性。分辨率、
帧率和 FourCC 是向输入源提出的请求，设备可能不接受；设置 `debug=1` 可输出实际打开的
分辨率、帧率和周期性检测日志。程序初始化时还会输出模型的输入/输出张量信息。阈值
`confidence_threshold`、`nms_threshold` 均须在 `0` 到 `1` 之间。

`yolo_thread_num` 是推理 worker 数；`yolo_core_sequence` 以逗号列出每个 worker 的 NPU
核心，长度必须完全相同。允许的核心标记为 `0`、`1`、`2`、`0+1`、`0+1+2`、`auto`。
初次接入新模型时，建议先设置 `yolo_thread_num=1`、`yolo_core_sequence=auto`，确认模型
输入、输出和标签正确后，再恢复多 worker 配置。

设置 `no_show=1` 可在无显示环境中仅执行推理；此模式没有窗口，因此不能使用 `q` 或 `Esc`
退出，需在终端按 `Ctrl+C` 停止。显示模式下按 `q` 或 `Esc` 退出。生产部署（板子不配屏）
默认就是 `no_show=1`，程序里代码默认值也是 `true`；将来接显示器时把该项改成 `0` 即可。

v1.1 帧协议的运行参数也在同一份配置里，改完重启进程生效（越界值会直接报错退出）：

```text
frame_hz=13.8          # 图像帧 0x03 发送频率，1.0 ~ 120.0
target_stale_ms=200    # 检测结果超过该时长未更新即发 valid=0，1 ~ 60000
stream_exit_ms=60000   # 断流累计超过该时长退出进程，给守护脚本留重启入口；0 = 永不退出
wp_udp_port=5005       # 航迹帧 0x02 的 UDP 接收端口
wp_repeat_ms=10000     # 航迹内容不变时的强制重发周期，1000 ~ 86400000
```

启动时会无条件打印一行 `[CONFIG] frame_hz=... no_show=... debug=...`，用来核对实际生效值。

`scripts/run_yolo.sh` 是唯一启动入口，默认 `PLUGIN_MODE=system`（只用系统 GStreamer 栈）。
需要看闭包版本和解码元件探测时加 `DIAG=1`：`DIAG=1 bash scripts/run_yolo.sh`。
同一台机器只允许跑一个实例：第二个实例会打印 `[LOCK] 已有实例在运行（pid=...）` 后退出。

程序优先从项目根目录读取 `detector_config.txt`；若直接在 `build/` 中运行，
则读取其父目录中的同名配置文件。
