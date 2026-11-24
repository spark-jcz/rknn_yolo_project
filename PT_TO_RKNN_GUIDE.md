# PT→RKNN 转换指南（RK3588，640×640）

本工程的 PT→ONNX 与 ONNX→RKNN 操作已由 `conversion/` 下的脚本实现：

```text
PT → ONNX（固定 640×640）→ RKNN 非量化基线 → INT8 RKNN（可选）
```

不要手工复制 Python 转换代码。请按
[conversion/README.md](conversion/README.md) 配置 WSL/x86_64 Linux 环境，再调用下表脚本。

## 已实现的脚本

| 脚本 | 作用 | 运行环境 |
|---|---|---|
| [conversion/export_pt_to_onnx.py](conversion/export_pt_to_onnx.py) | 导出固定 `640×640` ONNX，执行 ONNX 检查并打印 I/O | `yolo-export` 虚拟环境，x86_64 Linux |
| [conversion/convert_onnx_to_rknn.py](conversion/convert_onnx_to_rknn.py) | 将已检查的 ONNX 转为 RK3588 RKNN | `rknn-toolkit2` 虚拟环境，x86_64 Linux |

WSL 安装 Toolkit2、按 Python ABI 选择 `cp38` / `cp310` 等 wheel、两个虚拟环境的分离方式，
以及完整命令均在 [conversion/README.md](conversion/README.md) 中维护。不要在 Windows、
macOS 或 RK3588/aarch64 板端运行转换脚本。

## 当前工程的直接命令

已在当前工程验证的模型和 ONNX 文件位于 `models/`：

```bash
# 已激活 yolo-export 虚拟环境时：PT → ONNX
python conversion/export_pt_to_onnx.py models/best_0722.pt

# 已激活 rknn-toolkit2 虚拟环境时：ONNX → 非量化 RKNN 基线
python conversion/convert_onnx_to_rknn.py \
  --onnx models/best_0722.onnx \
  --output models/best_0722_fp.rknn
```

脚本默认使用 `--input-normalization divide_by_255`：本工程 C++ 侧将 OpenCV BGR 图像转换为
RGB，并以 0~255 像素送入 RKNN；脚本在 RKNN 内执行 `/255`。只有在确认 ONNX 图已包含
归一化、或模型明确要求 0~255 输入时，才添加 `--input-normalization none`。

脚本不会覆盖 `models/uav.rknn`，也不会修改 `detector_config.txt`。

## 转换前和部署前必须确认的约束

`.pt` 不是统一交换格式。仅检测任务可直接进入本工程流程；分割、姿态、分类模型需要单独的
后处理。以下契约必须在 PT、ONNX、RKNN 与 C++ 侧一致：

| 项目 | 需要确认 |
|---|---|
| 输入 | batch=1、3 通道、`640×640`、NCHW/NHWC、RGB/BGR、数值范围 |
| 预处理 | 直接 resize 或 letterbox、padding、归一化、通道顺序 |
| 输出 | 输出数量、形状、框坐标格式、置信度与类别字段 |
| 类别 | 类别数及类别 ID 顺序；标签文件一行对应一个 ID |
| 后处理 | NMS 在模型内还是 C++ 侧；坐标还原规则 |

本工程当前 C++ 预处理为“直接 resize → BGR 转 RGB”，不执行 letterbox。若模型使用
letterbox，必须同时修改预处理和检测框坐标还原，不能只改配置文件。

## 当前 `best_0722` 的关键限制

已导出的 `models/best_0722.onnx` 输入是 `images [1,3,640,640] FLOAT`，输出是
`output0 [1,300,6] FLOAT`。这属于 YOLO26 的端到端输出，不是当前
`src/rknn_yolo_infer.cpp` 所解析的带 `objectness` 的 YOLO 输出布局。

因此，`models/best_0722_fp.rknn` 转换成功只代表模型文件生成成功，**不能**直接替换
`models/uav.rknn` 并认为检测结果正确。部署前必须新增并测试 `[1,300,6]` 的明确解码分支：
`x1, y1, x2, y2, confidence, class_id`，且不能再按 `cx,cy,w,h,objectness,class...` 解释。

## INT8 校准

只有非量化 RKNN 已完成正确性比对后，才创建 INT8 模型。校准清单每行是一张真实图片路径，
不包含标注文件；图片需覆盖真实相机、类别、尺度、亮度、背景、模糊和遮挡变化。

```bash
mkdir -p datasets/calibration_images
# 先放入代表性图片，再生成清单。
find "$PWD/datasets/calibration_images" -type f \( \
  -iname '*.jpg' -o -iname '*.jpeg' -o -iname '*.png' \
\) | sort > datasets/calib_640.txt

python conversion/convert_onnx_to_rknn.py \
  --onnx models/best_0722.onnx \
  --output models/best_0722_int8.rknn \
  --int8 --dataset datasets/calib_640.txt
```

若 INT8 相比非量化模型出现明显类别、置信度或定位退化，应先检查校准图片和预处理一致性。

## 部署验收

1. 比较同一批图片上的 PT、ONNX、非量化 RKNN 与 INT8 RKNN。
2. 确认类别标签文件与模型类别 ID 顺序一致。
3. 完成 YOLO26 `[1,300,6]` C++ 解码适配和单元测试。
4. 在 RK3588 上先单 worker、`no_show=1` 验证模型语义，再恢复多 worker 配置。
5. 执行 `bash scripts/verify_runtime_closure.sh`、`bash scripts/build.sh` 和 CTest。

## 参考资料

- [Ultralytics ONNX 导出参数](https://docs.ultralytics.com/integrations/onnx)
- [Rockchip RKNN-Toolkit2 官方仓库](https://github.com/airockchip/rknn-toolkit2)
