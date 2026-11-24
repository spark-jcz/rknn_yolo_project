#!/usr/bin/env python3
"""在 x86_64 Linux 主机将 ONNX 检测模型转换为 RK3588 RKNN。"""

from __future__ import annotations

import argparse
import platform
import sys
from pathlib import Path


def require_x86_64_linux() -> None:
    system = platform.system()
    machine = platform.machine().lower()
    if system != "Linux" or machine not in {"x86_64", "amd64"}:
        raise SystemExit(
            "错误：ONNX→RKNN 转换必须在 x86_64 Linux 主机执行。当前环境为 "
            f"system={system}, machine={platform.machine()}。"
        )


def require_rknn():
    try:
        from rknn.api import RKNN
    except ImportError as exc:
        raise SystemExit(
            "错误：无法导入 rknn.api.RKNN。请先安装与板端 runtime 配套的 "
            "RKNN-Toolkit2。"
        ) from exc
    return RKNN


def check(ret: int, step: str) -> None:
    if ret != 0:
        raise RuntimeError(f"{step} 失败，ret={ret}")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="将 ONNX 模型转换为 RK3588 的 RKNN 模型。"
    )
    parser.add_argument(
        "--onnx",
        required=True,
        type=Path,
        help="待转换的 ONNX 文件名或路径，例如 models/best_0722.onnx",
    )
    parser.add_argument(
        "--output",
        required=True,
        type=Path,
        help="输出 RKNN 文件名或路径，例如 models/best_0722_fp.rknn",
    )
    parser.add_argument(
        "--target",
        default="rk3588",
        help="目标 NPU 平台，默认 rk3588。",
    )
    parser.add_argument(
        "--int8",
        action="store_true",
        help="生成 INT8 量化模型；必须同时提供 --dataset。",
    )
    parser.add_argument(
        "--dataset",
        type=Path,
        help="INT8 校准图片清单文件；每行一个图片路径。",
    )
    parser.add_argument(
        "--input-normalization",
        choices=("divide_by_255", "none"),
        default="divide_by_255",
        help=(
            "输入归一化方式。默认 divide_by_255：把 C++ 侧输入的 RGB 0~255 像素缩放到 0~1；"
            "仅当 ONNX 已在图内完成归一化或明确要求 0~255 输入时，才使用 none。"
        ),
    )
    return parser.parse_args()


def main() -> int:
    require_x86_64_linux()
    args = parse_args()

    onnx_path = args.onnx.expanduser().resolve()
    output_path = args.output.expanduser().resolve()
    dataset_path = args.dataset.expanduser().resolve() if args.dataset else None

    if not onnx_path.is_file():
        raise SystemExit(f"错误：找不到 ONNX 文件：{onnx_path}")
    if onnx_path.suffix.lower() != ".onnx":
        raise SystemExit(f"错误：输入文件不是 .onnx：{onnx_path}")
    if args.int8 and (dataset_path is None or not dataset_path.is_file()):
        raise SystemExit("错误：--int8 必须同时提供存在的 --dataset 校准图片清单。")
    if not args.int8 and dataset_path is not None:
        print("[RKNN] 提示：未指定 --int8，--dataset 将被忽略。")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    RKNN = require_rknn()
    rknn = RKNN(verbose=True)
    try:
        config_args = {"target_platform": args.target}
        if args.input_normalization == "divide_by_255":
            config_args["mean_values"] = [[0, 0, 0]]
            config_args["std_values"] = [[255, 255, 255]]

        print(f"[RKNN] ONNX：{onnx_path}")
        print(f"[RKNN] 输出：{output_path}")
        print(f"[RKNN] 目标：{args.target}")
        print(f"[RKNN] 输入归一化：{args.input_normalization}")
        print(f"[RKNN] 量化：{'INT8' if args.int8 else '非量化基线'}")

        check(rknn.config(**config_args), "rknn.config")
        check(rknn.load_onnx(model=str(onnx_path)), "rknn.load_onnx")
        check(
            rknn.build(
                do_quantization=args.int8,
                dataset=str(dataset_path) if args.int8 else None,
            ),
            "rknn.build",
        )
        check(rknn.export_rknn(str(output_path)), "rknn.export_rknn")
        print(f"[RKNN] 转换成功：{output_path}")
        return 0
    finally:
        rknn.release()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        raise SystemExit("\n已取消。")
