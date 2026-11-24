# PT→ONNX 导出与检查脚本

`export_pt_to_onnx.py` 将 Ultralytics 的检测模型 PT 权重导出为固定 `640×640` ONNX，
随后自动运行 ONNX 检查并打印输入、输出张量信息。`convert_onnx_to_rknn.py` 负责将
已经检查通过的 ONNX 转换为 RK3588 RKNN。

## 必须在 x86_64 Linux 主机执行

请在 **x86_64 Linux 主机**运行本目录脚本，不要在 Windows、macOS 或
RK3588/aarch64 板端运行。可先执行：

```bash
uname -s    # 必须输出 Linux
uname -m    # 必须输出 x86_64
```

RK3588 板端仅用于构建、加载和运行 `.rknn` 模型。PT 导出和后续 ONNX→RKNN 转换应在
x86_64 Linux 的转换环境完成。

## WSL 完整流程：使用两个 Python 虚拟环境

推荐使用两个独立虚拟环境：

- `yolo-export`：仅用于 PT→ONNX，安装 `ultralytics`；
- `rknn-toolkit2`：仅用于 ONNX→RKNN，安装 RKNN-Toolkit2。

不要在同一个环境中混装两者。RKNN-Toolkit2 的 Torch 上限受其发布版本限制，而最新版
Ultralytics 可能自动升级 Torch，导致 `pip check` 报版本冲突。

以下命令以 WSL 中的项目路径 `/mnt/d/pip_tmp/21/rknn_yolo_project` 和 Toolkit2 `2.3.2`
为例；Toolkit2 版本必须与 RK3588 板端的 `librknnrt.so`、`rknn_api.h` 配套。

### 1. 前置检查

```bash
uname -s       # 必须为 Linux
uname -m       # 必须为 x86_64
python3 --version
```

RKNN-Toolkit2 的 wheel 文件名包含 Python ABI 标记，例如 Python 3.8 对应 `cp38`，
Python 3.10 对应 `cp310`。安装 wheel 和 requirements 时必须使用与当前虚拟环境一致的
ABI 标记；不能在 Python 3.8 环境安装 `cp310` wheel。

### 2. PT→ONNX 环境

```bash
python3 -m venv ~/.venvs/yolo-export
source ~/.venvs/yolo-export/bin/activate
python -m pip install --upgrade pip
python -m pip install ultralytics onnx onnxruntime

cd /mnt/d/pip_tmp/21/rknn_yolo_project
python conversion/export_pt_to_onnx.py models/best_0722.pt
deactivate
```

最后一条命令会输出实际 ONNX 文件路径、输入和输出张量信息。示例中的
`models/best_0722.pt` 只是当前工程的模型路径；其他模型应替换为自己的 PT 文件路径。

### 3. ONNX→RKNN 环境

首次安装 Toolkit2：

```bash
python3 -m venv ~/.venvs/rknn-toolkit2
source ~/.venvs/rknn-toolkit2/bin/activate
python -m pip install --upgrade pip

git clone --depth 1 --branch v2.3.2 \
  https://github.com/airockchip/rknn-toolkit2.git \
  ~/src/rknn-toolkit2-2.3.2

KIT=~/src/rknn-toolkit2-2.3.2/rknn-toolkit2/packages/x86_64
PY_TAG="cp$(python -c 'import sys; print(f"{sys.version_info.major}{sys.version_info.minor}")')"
REQ="$KIT/requirements_${PY_TAG}-2.3.2.txt"
WHEEL=$(find "$KIT" -maxdepth 1 -type f \
  -name "rknn_toolkit2-2.3.2-${PY_TAG}-${PY_TAG}-*x86_64*.whl" -print -quit)

test -f "$REQ" || { echo "没有匹配当前 Python 的 requirements：$REQ"; exit 1; }
test -n "$WHEEL" || { echo "没有匹配当前 Python 的 RKNN wheel"; exit 1; }

python -m pip install -r "$REQ"
python -m pip install "$WHEEL"
python -m pip check
python -c "from rknn.api import RKNN; print('RKNN Toolkit2 OK')"
```

`pip check` 必须显示没有冲突，最后一条命令必须输出 `RKNN Toolkit2 OK`。以后重新进入
WSL 时，只需重新激活该环境：

```bash
source ~/.venvs/rknn-toolkit2/bin/activate
cd /mnt/d/pip_tmp/21/rknn_yolo_project
```

## PT 导出 ONNX 的参数

在已激活的 `yolo-export` 环境、项目根目录执行。`your_model.pt` 是待转换的实际 PT
权重文件名或路径，必须替换：

```bash
python3 conversion/export_pt_to_onnx.py your_model.pt
```

例如：

```bash
python3 conversion/export_pt_to_onnx.py weights/best.pt
```

脚本固定使用下列导出设置：

```text
imgsz=640
batch=1
dynamic=False
simplify=True
opset=12
nms=False
```

若 RKNN 导入明确报告 ONNX 算子兼容问题，可根据实际报错调整 opset，并重新完整验证：

```bash
python3 conversion/export_pt_to_onnx.py weights/best.pt --opset 13
```

导出完成后，脚本会打印 ONNX 的实际绝对路径、输入和输出张量名称、形状及数据类型。
后续 ONNX→RKNN 转换时，应使用这条实际输出路径，而不是猜测 ONNX 文件名。

## ONNX 转换为 RKNN

在已激活的 `rknn-toolkit2` 环境、项目根目录执行。先生成非量化基线模型：

```bash
python3 conversion/convert_onnx_to_rknn.py \
  --onnx models/best_0722.onnx \
  --output models/best_0722_fp.rknn
```

实际工程示例：

```bash
python conversion/convert_onnx_to_rknn.py \
  --onnx models/best_0722.onnx \
  --output models/best_0722_fp.rknn
```

默认 `--input-normalization divide_by_255` 与本工程当前 C++ 的输入路径匹配：OpenCV BGR
图像会转换为 RGB，再以 0~255 像素送入 RKNN。该选项在 RKNN 中执行 `/255`，用于期望
RGB 0~1 float 输入的标准 Ultralytics ONNX 模型。只有在确认 ONNX 图已自行归一化或模型
明确要求 0~255 输入时，才添加 `--input-normalization none`。

确认非量化 RKNN 的模型输入、输出和数值结果后，才可用代表性图片清单生成 INT8 候选：

```bash
python3 conversion/convert_onnx_to_rknn.py \
  --onnx models/best_0722.onnx \
  --output models/best_0722_int8.rknn \
  --int8 --dataset datasets/calib_640.txt
```

此脚本只转换模型，不会覆盖 `models/uav.rknn`，也不会修改 `detector_config.txt`。

## 成功后的下一步

1. 保存脚本打印的 ONNX 路径和输入/输出形状。
2. 用相同图片确认 PT 与 ONNX 检测结果一致。
3. 按 [PT_TO_RKNN_GUIDE.md](../PT_TO_RKNN_GUIDE.md) 第 5、6 节准备校准集并转换为 RKNN。
4. 在 RK3588 板端接入模型前，确认输出结构与 C++ 解码器一致。

当前 `best_0722.onnx` 的输出已实测为 `[1, 300, 6]`。这不是当前 C++ 解码器所期望的
带 objectness 的输出布局，因此 RKNN 转换成功后仍不能直接替换默认模型运行；必须先适配
`src/rknn_yolo_infer.cpp` 的 YOLO26 端到端输出解析。
