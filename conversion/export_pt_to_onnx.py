#!/usr/bin/env python3
"""在 x86_64 Linux 主机上导出 Ultralytics PT 检测模型并检查 ONNX I/O。"""

from __future__ import annotations

import argparse
import platform
import sys
from pathlib import Path
from typing import Iterable


def require_x86_64_linux() -> None:
    """阻止在 Windows、macOS 或 RK3588/aarch64 板端误执行转换脚本。"""
    system = platform.system()
    machine = platform.machine().lower()
    if system != "Linux" or machine not in {"x86_64", "amd64"}:
        raise SystemExit(
            "错误：此转换脚本必须在 x86_64 Linux 主机执行。当前环境为 "
            f"system={system}, machine={platform.machine()}。\n"
            "请不要在 Windows、macOS 或 RK3588/aarch64 板端执行。"
        )


def require_dependencies():
    try:
        import onnx
        from ultralytics import YOLO
    except ImportError as exc:
        raise SystemExit(
            "错误：缺少导出依赖。请在 x86_64 Linux 的转换环境执行：\n"
            "  python3 -m pip install ultralytics onnx onnxruntime\n"
            f"原始错误：{exc}"
        ) from exc
    return onnx, YOLO


def tensor_shape(tensor_type) -> list[object]:
    dims: list[object] = []
    for dim in tensor_type.shape.dim:
        if dim.HasField("dim_value"):
            dims.append(dim.dim_value)
        elif dim.HasField("dim_param"):
            dims.append(dim.dim_param)
        else:
            dims.append("?")
    return dims


def print_io(onnx, values: Iterable, title: str) -> None:
    print(f"[ONNX] {title}：")
    for value in values:
        if not value.type.HasField("tensor_type"):
            print(f"  name={value.name}, type=非 Tensor")
            continue

        tensor_type = value.type.tensor_type
        try:
            dtype = onnx.TensorProto.DataType.Name(tensor_type.elem_type)
        except ValueError:
            dtype = str(tensor_type.elem_type)
        print(
            f"  name={value.name}, shape={tensor_shape(tensor_type)}, "
            f"dtype={dtype}"
        )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="导出 Ultralytics PT 检测模型为固定 640x640 ONNX，并检查 ONNX 输入/输出。"
    )
    parser.add_argument(
        "pt_model",
        type=Path,
        help="待转换的 PT 权重文件名或路径，例如 best.pt 或 weights/best.pt",
    )
    parser.add_argument(
        "--opset",
        type=int,
        default=12,
        help="ONNX opset，默认 12；仅在 RKNN 导入报算子兼容错误后按实际报错调整。",
    )
    return parser.parse_args()


def main() -> int:
    require_x86_64_linux()
    args = parse_args()

    pt_model = args.pt_model.expanduser().resolve()
    if not pt_model.is_file():
        raise SystemExit(f"错误：找不到 PT 权重文件：{pt_model}")
    if pt_model.suffix.lower() != ".pt":
        raise SystemExit(f"错误：输入文件不是 .pt 权重文件：{pt_model}")

    onnx, YOLO = require_dependencies()
    model = YOLO(str(pt_model))
    if model.task != "detect":
        raise SystemExit(
            f"错误：模型任务为 {model.task!r}，此脚本仅支持 detect 检测模型。"
        )

    print(f"[PT] 文件：{pt_model}")
    print(f"[PT] 任务：{model.task}")
    print(f"[PT] 类别：{model.names}")
    print("[PT] 正在导出固定输入：batch=1, 3 通道, 640x640, dynamic=False, nms=False")

    exported = model.export(
        format="onnx",
        imgsz=640,
        batch=1,
        dynamic=False,
        simplify=True,
        opset=args.opset,
        nms=False,
    )
    onnx_path = Path(exported).expanduser().resolve()
    if not onnx_path.is_file():
        raise SystemExit(
            "错误：Ultralytics 未返回可访问的 ONNX 文件："
            f"{onnx_path}\n请查看上方导出日志。"
        )

    onnx_model = onnx.load(str(onnx_path))
    onnx.checker.check_model(onnx_model)
    print(f"[ONNX] 文件：{onnx_path}")
    print("[ONNX] onnx.checker.check_model：通过")
    print_io(onnx, onnx_model.graph.input, "输入")
    print_io(onnx, onnx_model.graph.output, "输出")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        raise SystemExit("\n已取消。")
