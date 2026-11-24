#include "rknn_yolo_infer.h"

#include "rknn_fp16.h"
#include "rknn_support_utils.h"

#include <opencv2/dnn.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <numeric>
#include <sstream>

namespace {

const char* tensorTypeToString(rknn_tensor_type t) {
    switch (t) {
        case RKNN_TENSOR_FLOAT32: return "FLOAT32";
        case RKNN_TENSOR_FLOAT16: return "FLOAT16";
        case RKNN_TENSOR_INT8:    return "INT8";
        case RKNN_TENSOR_UINT8:   return "UINT8";
        case RKNN_TENSOR_INT16:   return "INT16";
        case RKNN_TENSOR_UINT16:  return "UINT16";
        case RKNN_TENSOR_INT32:   return "INT32";
        case RKNN_TENSOR_UINT32:  return "UINT32";
        default: return "UNKNOWN";
    }
}

const char* tensorFormatToString(rknn_tensor_format f) {
    switch (f) {
        case RKNN_TENSOR_NCHW: return "NCHW";
        case RKNN_TENSOR_NHWC: return "NHWC";
        default: return "UNKNOWN";
    }
}

const char* tensorQntToString(rknn_tensor_qnt_type q) {
    switch (q) {
        case RKNN_TENSOR_QNT_NONE: return "NONE";
        case RKNN_TENSOR_QNT_DFP: return "DFP";
        case RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC: return "AFFINE_ASYMMETRIC";
        default: return "UNKNOWN";
    }
}

float sigmoid(float x) {
    return 1.0f / (1.0f + std::exp(-x));
}

float clampFloat(float v, float lo, float hi) {
    return std::max(lo, std::min(v, hi));
}

int clampInt(int v, int lo, int hi) {
    return std::max(lo, std::min(v, hi));
}

std::string trim(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

bool dimLooksLikeFieldCount(int dim) {
    return dim >= 5 && dim <= 256;
}

bool shouldPrintOutputDebugSample() {
    static int counter = 0;
    return counter++ < 3;
}

bool shouldPrintDecodeDebugSample() {
    static int counter = 0;
    return counter++ < 3;
}

}  // 匿名命名空间

RknnYoloInferContext::RknnYoloInferContext() = default;

RknnYoloInferContext::~RknnYoloInferContext() {
    release();
}

bool RknnYoloInferContext::init(const ModelConfig& config) {
    release();
    config_ = config;

    if (config_.model_path.empty()) {
        std::cerr << "model_path 为空" << std::endl;
        return false;
    }

    if (config_.confidence_threshold < 0.0f || config_.confidence_threshold > 1.0f) {
        std::cerr << "confidence_threshold 必须在 [0,1] 范围内" << std::endl;
        return false;
    }
    if (config_.nms_threshold < 0.0f || config_.nms_threshold > 1.0f) {
        std::cerr << "nms_threshold 必须在 [0,1] 范围内" << std::endl;
        return false;
    }

    std::vector<uint8_t> model_data;
    if (!loadModelFile(config_.model_path, model_data)) {
        return false;
    }

    int ret = rknn_init(&ctx_, model_data.data(), static_cast<uint32_t>(model_data.size()), 0, nullptr);
    if (ret < 0) {
        std::cerr << "rknn_init 失败：" << ret << std::endl;
        release();
        return false;
    }

    if (!setCore(config_.core_no)) {
        release();
        return false;
    }

    if (!loadLabels(config_.labelName_path)) {
        release();
        return false;
    }

    if (!queryTensorAttrs() || !setupInputInfo() || !setupOutputMode()) {
        release();
        return false;
    }

    initialized_ = true;
    std::cout << "RKNN YOLO 检测器初始化完成" << std::endl;
    std::cout << "接口输入 cv::Mat：CV_8UC3 BGR，尺寸只要求为正数" << std::endl;
    return true;
}

bool RknnYoloInferContext::detect(const cv::Mat& frame, std::vector<DetectionResult>& result) {
    result.clear();

    if (!initialized_ || ctx_ == 0) {
        std::cerr << "检测器尚未初始化" << std::endl;
        return false;
    }
    if (!validateInputFrame(frame)) {
        return false;
    }

    std::vector<uint8_t> input_buffer;
    rknn_tensor_type tensor_type = input_type_;
    rknn_tensor_format tensor_fmt = input_fmt_;
    if (!preprocess(frame, input_buffer, tensor_type, tensor_fmt)) {
        return false;
    }

    rknn_input input;
    std::memset(&input, 0, sizeof(input));
    input.index = 0;
    input.type = tensor_type;
    input.fmt = tensor_fmt;
    input.size = static_cast<uint32_t>(input_buffer.size());
    input.buf = input_buffer.data();
    input.pass_through = 0;

    int ret = rknn_inputs_set(ctx_, 1, &input);
    if (ret < 0) {
        std::cerr << "rknn_inputs_set 失败：" << ret << std::endl;
        return false;
    }

    ret = rknn_run(ctx_, nullptr);
    if (ret < 0) {
        std::cerr << "rknn_run 失败：" << ret << std::endl;
        return false;
    }

    std::vector<OutputBlob> outputs;
    if (!fetchOutputs(outputs)) {
        return false;
    }

    return decodeOutputs(outputs, frame.cols, frame.rows, result);
}

bool RknnYoloInferContext::validateInputFrame(const cv::Mat& frame) const {
    if (frame.empty()) {
        std::cerr << "输入图像为空" << std::endl;
        return false;
    }
    if (frame.type() != CV_8UC3) {
        std::cerr << "不支持的输入图像类型：" << frame.type()
                  << "。期望 CV_8UC3 BGR 图像。"
                  << std::endl;
        return false;
    }
    if (frame.channels() != 3) {
        std::cerr << "不支持的输入通道数：" << frame.channels()
                  << "。期望 3 通道 BGR 图像。" << std::endl;
        return false;
    }
    if (frame.cols <= 0 || frame.rows <= 0) {
        std::cerr << "输入图像尺寸无效：" << frame.cols << "x" << frame.rows << std::endl;
        return false;
    }
    return true;
}

void RknnYoloInferContext::release() {
    if (ctx_ != 0) {
        rknn_destroy(ctx_);
        ctx_ = 0;
    }
    io_num_ = {};
    input_attrs_.clear();
    output_attrs_.clear();
    labels_.clear();
    input_w_ = 0;
    input_h_ = 0;
    input_c_ = 0;
    input_fmt_ = RKNN_TENSOR_NHWC;
    input_type_ = RKNN_TENSOR_UINT8;
    initialized_ = false;
    output_mode_ = OutputMode::UNSUPPORTED;
    combined_output_index_ = -1;
}

bool RknnYoloInferContext::loadModelFile(const std::string& model_path, std::vector<uint8_t>& data) const {
    std::ifstream ifs(model_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::cerr << "打开 RKNN 模型失败：" << model_path << std::endl;
        return false;
    }

    const std::streamsize size = ifs.tellg();
    if (size <= 0) {
        std::cerr << "RKNN 模型大小无效：" << model_path << std::endl;
        return false;
    }

    data.resize(static_cast<size_t>(size));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(data.data()), size)) {
        std::cerr << "读取 RKNN 模型失败：" << model_path << std::endl;
        return false;
    }
    return true;
}

bool RknnYoloInferContext::queryTensorAttrs() {
    int ret = rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &io_num_, sizeof(io_num_));
    if (ret < 0) {
        std::cerr << "RKNN_QUERY_IN_OUT_NUM 查询失败：" << ret << std::endl;
        return false;
    }
    if (io_num_.n_input != 1 || io_num_.n_output < 1) {
        std::cerr << "不支持的输入输出数量，输入=" << io_num_.n_input
                  << "，输出=" << io_num_.n_output
                  << "。期望 1 个输入、至少 1 个输出。" << std::endl;
        return false;
    }

    input_attrs_.resize(io_num_.n_input);
    output_attrs_.resize(io_num_.n_output);

    std::cout << "模型输入数量：" << io_num_.n_input
              << "，输出数量：" << io_num_.n_output << std::endl;

    for (uint32_t i = 0; i < io_num_.n_input; ++i) {
        std::memset(&input_attrs_[i], 0, sizeof(rknn_tensor_attr));
        input_attrs_[i].index = i;
        ret = rknn_query(ctx_, RKNN_QUERY_INPUT_ATTR, &input_attrs_[i], sizeof(rknn_tensor_attr));
        if (ret < 0) {
            std::cerr << "RKNN_QUERY_INPUT_ATTR[" << i << "] 查询失败：" << ret << std::endl;
            return false;
        }
        printTensorAttr("输入", input_attrs_[i]);
    }

    for (uint32_t i = 0; i < io_num_.n_output; ++i) {
        std::memset(&output_attrs_[i], 0, sizeof(rknn_tensor_attr));
        output_attrs_[i].index = i;
        ret = rknn_query(ctx_, RKNN_QUERY_OUTPUT_ATTR, &output_attrs_[i], sizeof(rknn_tensor_attr));
        if (ret < 0) {
            std::cerr << "RKNN_QUERY_OUTPUT_ATTR[" << i << "] 查询失败：" << ret << std::endl;
            return false;
        }
        printTensorAttr("输出", output_attrs_[i]);
    }

    return true;
}

bool RknnYoloInferContext::setupInputInfo() {
    const rknn_tensor_attr& in = input_attrs_[0];
    if (in.n_dims != 4) {
        std::cerr << "不支持的输入维度数量：" << in.n_dims
                  << "。期望 4 维 NCHW 或 NHWC 输入。" << std::endl;
        return false;
    }

    input_fmt_ = in.fmt;
    input_type_ = in.type;

    if (input_fmt_ == RKNN_TENSOR_NHWC) {
        input_h_ = static_cast<int>(in.dims[1]);
        input_w_ = static_cast<int>(in.dims[2]);
        input_c_ = static_cast<int>(in.dims[3]);
    } else if (input_fmt_ == RKNN_TENSOR_NCHW) {
        input_c_ = static_cast<int>(in.dims[1]);
        input_h_ = static_cast<int>(in.dims[2]);
        input_w_ = static_cast<int>(in.dims[3]);
    } else if (in.dims[1] == 3) {
        input_fmt_ = RKNN_TENSOR_NCHW;
        input_c_ = static_cast<int>(in.dims[1]);
        input_h_ = static_cast<int>(in.dims[2]);
        input_w_ = static_cast<int>(in.dims[3]);
    } else {
        input_fmt_ = RKNN_TENSOR_NHWC;
        input_h_ = static_cast<int>(in.dims[1]);
        input_w_ = static_cast<int>(in.dims[2]);
        input_c_ = static_cast<int>(in.dims[3]);
    }

    if (input_w_ <= 0 || input_h_ <= 0 || input_c_ != 3) {
        std::cerr << "不支持的输入形状，解析结果为 "
                  << input_w_ << "x" << input_h_ << "x" << input_c_
                  << "。期望 3 通道 YOLO 输入。" << std::endl;
        return false;
    }

    if (input_type_ != RKNN_TENSOR_UINT8 &&
        input_type_ != RKNN_TENSOR_INT8 &&
        input_type_ != RKNN_TENSOR_FLOAT16 &&
        input_type_ != RKNN_TENSOR_FLOAT32) {
        std::cerr << "不支持的输入张量类型："
                  << tensorTypeToString(input_type_)
                  << "。支持 UINT8、INT8、FLOAT16、FLOAT32。" << std::endl;
        return false;
    }

    std::cout << "解析到模型输入：" << input_w_ << "x" << input_h_
              << "x" << input_c_
              << "，格式=" << tensorFormatToString(input_fmt_)
              << "，类型=" << tensorTypeToString(input_type_) << std::endl;
    return true;
}

bool RknnYoloInferContext::setupOutputMode() {
    output_mode_ = OutputMode::UNSUPPORTED;
    combined_output_index_ = -1;

    for (size_t i = 0; i < output_attrs_.size(); ++i) {
        const auto& a = output_attrs_[i];
        if (a.n_dims == 3) {
            const int d1 = static_cast<int>(a.dims[1]);
            const int d2 = static_cast<int>(a.dims[2]);
            // Ultralytics YOLO26 end-to-end export: [1,300,6], where every
            // row is [x1,y1,x2,y2,confidence,class_id].  This must be
            // selected before the generic combined-output decoder, because
            // its six values are not [cx,cy,w,h,objectness,class_scores...].
            if (d1 == 300 && d2 == 6) {
                output_mode_ = OutputMode::END_TO_END_XYXY;
                combined_output_index_ = static_cast<int>(i);
                std::cout << "输出解码模式：YOLO 端到端 [1,300,6] (xyxy/conf/class)，输出序号 "
                          << i << std::endl;
                return true;
            }
            if (dimLooksLikeFieldCount(d2)) {
                output_mode_ = OutputMode::COMBINED_NXC;
                combined_output_index_ = static_cast<int>(i);
                std::cout << "输出解码模式：合并输出 [1,N,C]，输出序号 " << i << std::endl;
                return true;
            }
            if (dimLooksLikeFieldCount(d1)) {
                output_mode_ = OutputMode::COMBINED_CXN;
                combined_output_index_ = static_cast<int>(i);
                std::cout << "输出解码模式：合并输出 [1,C,N]，输出序号 " << i << std::endl;
                return true;
            }
        }
    }

    bool heads_ok = !output_attrs_.empty();
    for (const auto& a : output_attrs_) {
        if (a.n_dims == 4) {
            const int channels = static_cast<int>(a.dims[1]);
            heads_ok = heads_ok && channels >= 15 && (channels % 3 == 0);
        } else if (a.n_dims == 5) {
            const int attrs = static_cast<int>(a.dims[4]);
            heads_ok = heads_ok && attrs >= 5;
        } else {
            heads_ok = false;
        }
    }
    if (heads_ok) {
        output_mode_ = OutputMode::YOLO_HEADS;
        std::cout << "输出解码模式：YOLO 多头输出" << std::endl;
        return true;
    }

    std::cerr << "不支持的 YOLO 输出结构。当前支持的布局为 "
              << "[1,300,6] (xyxy/conf/class)、[1,N,C]、[1,C,N]、"
              << "[1,A,H,W,C] 或 [1,A*C,H,W]。" << std::endl;
    return false;
}

bool RknnYoloInferContext::loadLabels(const std::string& path) {
    labels_.clear();
    if (path.empty()) {
        labels_.push_back("uav");
        std::cout << "未设置类别文件，默认类别名：uav" << std::endl;
        return true;
    }

    std::ifstream ifs(path);
    if (!ifs) {
        std::cerr << "打开类别文件失败：" << path << std::endl;
        return false;
    }

    std::string line;
    while (std::getline(ifs, line)) {
        line = trim(line);
        if (!line.empty()) labels_.push_back(line);
    }
    if (labels_.empty()) {
        std::cerr << "类别文件为空：" << path << std::endl;
        return false;
    }

    std::cout << "已加载类别数量：" << labels_.size() << std::endl;
    return true;
}

bool RknnYoloInferContext::setCore(InferCoreNo core_no) {
    rknn_core_mask mask = RKNN_NPU_CORE_AUTO;
    bool should_set = false;
    if (!rknn_support::coreToMask(core_no, mask, should_set)) {
        std::cerr << "NPU 核心配置无效" << std::endl;
        return false;
    }
    if (!should_set) {
        std::cout << "NPU 核心：自动" << std::endl;
        return true;
    }

    const int ret = rknn_set_core_mask(ctx_, mask);
    if (ret < 0) {
        std::cerr << "rknn_set_core_mask 失败：" << ret
                  << "。当前 RKNN runtime 可能不支持这个核心掩码。" << std::endl;
        return false;
    }
    std::cout << "NPU 核心掩码设置完成" << std::endl;
    return true;
}

bool RknnYoloInferContext::preprocess(const cv::Mat& frame,
                                  std::vector<uint8_t>& input_buffer,
                                  rknn_tensor_type& input_type,
                                  rknn_tensor_format& input_fmt) {
    cv::Mat resized;
    cv::resize(frame, resized, cv::Size(input_w_, input_h_), 0, 0, cv::INTER_LINEAR);

    cv::Mat rgb;
    cv::cvtColor(resized, rgb, cv::COLOR_BGR2RGB);

    input_type = input_type_;
    input_fmt = input_fmt_;
    const size_t hwc_count = static_cast<size_t>(input_w_) * input_h_ * input_c_;

    if (input_type_ == RKNN_TENSOR_FLOAT32) {
        std::vector<float> tmp(hwc_count);
        for (size_t i = 0; i < hwc_count; ++i) {
            tmp[i] = static_cast<float>(rgb.data[i]);
        }

        if (input_fmt_ == RKNN_TENSOR_NCHW) {
            std::vector<float> chw(hwc_count);
            const size_t plane = static_cast<size_t>(input_w_) * input_h_;
            for (int y = 0; y < input_h_; ++y) {
                for (int x = 0; x < input_w_; ++x) {
                    for (int c = 0; c < input_c_; ++c) {
                        chw[c * plane + y * input_w_ + x] =
                            tmp[(y * input_w_ + x) * input_c_ + c];
                    }
                }
            }
            tmp.swap(chw);
        }

        input_buffer.resize(tmp.size() * sizeof(float));
        std::memcpy(input_buffer.data(), tmp.data(), input_buffer.size());
        return true;
    }

    if (input_type_ == RKNN_TENSOR_FLOAT16) {
        std::vector<uint16_t> tmp(hwc_count);
        for (size_t i = 0; i < hwc_count; ++i) {
            tmp[i] = rknn_fp16::floatToHalf(static_cast<float>(rgb.data[i]));
        }

        if (input_fmt_ == RKNN_TENSOR_NCHW) {
            std::vector<uint16_t> chw(hwc_count);
            const size_t plane = static_cast<size_t>(input_w_) * input_h_;
            for (int y = 0; y < input_h_; ++y) {
                for (int x = 0; x < input_w_; ++x) {
                    for (int c = 0; c < input_c_; ++c) {
                        chw[c * plane + y * input_w_ + x] =
                            tmp[(y * input_w_ + x) * input_c_ + c];
                    }
                }
            }
            tmp.swap(chw);
        }

        input_buffer.resize(tmp.size() * sizeof(uint16_t));
        std::memcpy(input_buffer.data(), tmp.data(), input_buffer.size());
        return true;
    }

    if (input_type_ == RKNN_TENSOR_UINT8) {
        if (input_fmt_ == RKNN_TENSOR_NHWC) {
            input_buffer.assign(rgb.data, rgb.data + hwc_count);
            return true;
        }

        input_buffer.resize(hwc_count);
        const size_t plane = static_cast<size_t>(input_w_) * input_h_;
        for (int y = 0; y < input_h_; ++y) {
            for (int x = 0; x < input_w_; ++x) {
                for (int c = 0; c < input_c_; ++c) {
                    input_buffer[c * plane + y * input_w_ + x] =
                        rgb.data[(y * input_w_ + x) * input_c_ + c];
                }
            }
        }
        return true;
    }

    if (input_type_ == RKNN_TENSOR_INT8) {
        input_buffer.resize(hwc_count);
        const auto& attr = input_attrs_[0];
        const bool has_qnt = attr.scale > 0.0f;
        auto quantize = [&](uint8_t pixel) -> int8_t {
            int q = 0;
            if (has_qnt) {
                const float real = static_cast<float>(pixel) / 255.0f;
                q = static_cast<int>(std::round(real / attr.scale + attr.zp));
            } else {
                q = static_cast<int>(pixel) - 128;
            }
            q = clampInt(q, -128, 127);
            return static_cast<int8_t>(q);
        };

        if (input_fmt_ == RKNN_TENSOR_NHWC) {
            for (size_t i = 0; i < hwc_count; ++i) {
                reinterpret_cast<int8_t*>(input_buffer.data())[i] = quantize(rgb.data[i]);
            }
            return true;
        }

        const size_t plane = static_cast<size_t>(input_w_) * input_h_;
        int8_t* dst = reinterpret_cast<int8_t*>(input_buffer.data());
        for (int y = 0; y < input_h_; ++y) {
            for (int x = 0; x < input_w_; ++x) {
                for (int c = 0; c < input_c_; ++c) {
                    dst[c * plane + y * input_w_ + x] =
                        quantize(rgb.data[(y * input_w_ + x) * input_c_ + c]);
                }
            }
        }
        return true;
    }

    std::cerr << "预处理阶段不支持的输入张量类型："
              << tensorTypeToString(input_type_) << std::endl;
    return false;
}

bool RknnYoloInferContext::fetchOutputs(std::vector<OutputBlob>& outputs) {
    std::vector<rknn_output> rknn_outputs(output_attrs_.size());
    for (auto& out : rknn_outputs) {
        std::memset(&out, 0, sizeof(out));
        out.want_float = 0;
    }

    int ret = rknn_outputs_get(ctx_, static_cast<uint32_t>(rknn_outputs.size()),
                               rknn_outputs.data(), nullptr);
    if (ret < 0) {
        std::cerr << "rknn_outputs_get 失败：" << ret << std::endl;
        return false;
    }

    outputs.resize(output_attrs_.size());
    bool ok = true;
    for (size_t i = 0; i < output_attrs_.size(); ++i) {
        outputs[i].attr = output_attrs_[i];
        const size_t count = elementCount(output_attrs_[i]);
        outputs[i].values.resize(count);
        if (!rknn_outputs[i].buf || count == 0) {
            std::cerr << "输出缓冲区为空，序号 " << i << std::endl;
            ok = false;
            break;
        }

        const auto type = output_attrs_[i].type;
        if (type != RKNN_TENSOR_FLOAT32 &&
            type != RKNN_TENSOR_FLOAT16 &&
            type != RKNN_TENSOR_INT8 &&
            type != RKNN_TENSOR_UINT8) {
            std::cerr << "不支持的输出张量类型，序号 " << i
                      << "：" << tensorTypeToString(type) << std::endl;
            ok = false;
            break;
        }

        for (size_t j = 0; j < count; ++j) {
            outputs[i].values[j] = dequantizeValue(rknn_outputs[i].buf, j, output_attrs_[i]);
        }
    }

    if (ok && config_.debug && shouldPrintOutputDebugSample()) {
        for (size_t i = 0; i < outputs.size(); ++i) {
            const auto& values = outputs[i].values;
            if (values.empty()) continue;
            const auto [min_it, max_it] = std::minmax_element(values.begin(), values.end());
            std::cout << "YOLO 输出调试[" << i << "]：元素=" << values.size()
                      << "，min=" << *min_it
                      << "，max=" << *max_it
                      << "，前几个值=";
            const size_t sample_count = std::min<size_t>(values.size(), 10);
            for (size_t j = 0; j < sample_count; ++j) {
                if (j) std::cout << ",";
                std::cout << values[j];
            }
            std::cout << std::endl;

            const auto& attr = outputs[i].attr;
            if (attr.n_dims == 3 && attr.dims[1] == 5 && attr.dims[2] > 0) {
                const int rows = static_cast<int>(attr.dims[2]);
                for (int c = 0; c < 5; ++c) {
                    const auto begin = values.begin() + static_cast<size_t>(c) * rows;
                    const auto end = begin + rows;
                    const auto [ch_min, ch_max] = std::minmax_element(begin, end);
                    const double ch_sum = std::accumulate(begin, end, 0.0);
                    std::cout << "  通道" << c
                              << "：min=" << *ch_min
                              << "，max=" << *ch_max
                              << "，mean=" << ch_sum / rows
                              << std::endl;
                }
            }
        }
    }

    rknn_outputs_release(ctx_, static_cast<uint32_t>(rknn_outputs.size()), rknn_outputs.data());
    return ok;
}

bool RknnYoloInferContext::decodeOutputs(const std::vector<OutputBlob>& outputs,
                                     int orig_w, int orig_h,
                                     std::vector<DetectionResult>& result) {
    std::vector<Candidate> candidates;
    if (output_mode_ == OutputMode::END_TO_END_XYXY ||
        output_mode_ == OutputMode::COMBINED_NXC || output_mode_ == OutputMode::COMBINED_CXN) {
        if (combined_output_index_ < 0 ||
            combined_output_index_ >= static_cast<int>(outputs.size())) {
            std::cerr << "合并输出序号无效" << std::endl;
            return false;
        }
        if (output_mode_ == OutputMode::END_TO_END_XYXY) {
            decodeEndToEndXyxy(outputs[combined_output_index_], candidates);
        } else {
            decodeCombined(outputs[combined_output_index_],
                           output_mode_ == OutputMode::COMBINED_NXC,
                           candidates);
        }
    } else if (output_mode_ == OutputMode::YOLO_HEADS) {
        decodeYoloHeads(outputs, candidates);
    } else {
        std::cerr << "不支持的输出模式" << std::endl;
        return false;
    }

    const size_t decoded_count = candidates.size();

    std::vector<cv::Rect> boxes;
    std::vector<float> scores;
    std::vector<int> class_ids;
    boxes.reserve(candidates.size());
    scores.reserve(candidates.size());
    class_ids.reserve(candidates.size());

    const float scale_x = static_cast<float>(orig_w) / static_cast<float>(input_w_);
    const float scale_y = static_cast<float>(orig_h) / static_cast<float>(input_h_);

    for (const auto& c : candidates) {
        if (c.score < config_.confidence_threshold) continue;

        float x1 = (c.cx - c.w * 0.5f) * scale_x;
        float y1 = (c.cy - c.h * 0.5f) * scale_y;
        float x2 = (c.cx + c.w * 0.5f) * scale_x;
        float y2 = (c.cy + c.h * 0.5f) * scale_y;

        x1 = clampFloat(x1, 0.0f, static_cast<float>(orig_w - 1));
        y1 = clampFloat(y1, 0.0f, static_cast<float>(orig_h - 1));
        x2 = clampFloat(x2, 0.0f, static_cast<float>(orig_w - 1));
        y2 = clampFloat(y2, 0.0f, static_cast<float>(orig_h - 1));

        const int left = static_cast<int>(std::round(x1));
        const int top = static_cast<int>(std::round(y1));
        const int width = static_cast<int>(std::round(x2 - x1));
        const int height = static_cast<int>(std::round(y2 - y1));
        if (width <= 1 || height <= 1) continue;

        boxes.emplace_back(left, top, width, height);
        scores.push_back(c.score);
        class_ids.push_back(c.class_id);
    }

    std::vector<int> keep;
    cv::dnn::NMSBoxes(boxes, scores,
                      config_.confidence_threshold,
                      config_.nms_threshold,
                      keep);

    if (config_.debug && shouldPrintDecodeDebugSample()) {
        std::cout << "YOLO 解码调试：候选=" << decoded_count
                  << "，置信度/尺寸过滤后=" << boxes.size()
                  << "，NMS 后=" << keep.size() << std::endl;
        const size_t sample_count = std::min<size_t>(boxes.size(), 3);
        for (size_t i = 0; i < sample_count; ++i) {
            const auto& box = boxes[i];
            std::cout << "  样本框" << i
                      << "：x=" << box.x
                      << "，y=" << box.y
                      << "，w=" << box.width
                      << "，h=" << box.height
                      << "，score=" << scores[i]
                      << "，class=" << className(class_ids[i])
                      << std::endl;
        }
    }

    result.reserve(keep.size());
    for (int idx : keep) {
        if (idx < 0 || idx >= static_cast<int>(boxes.size())) continue;
        DetectionResult det;
        det.bbox = boxes[idx];
        det.confidence = scores[idx];
        det.class_id = class_ids[idx];
        det.class_name = className(det.class_id);
        result.push_back(det);
    }
    return true;
}

void RknnYoloInferContext::decodeCombined(const OutputBlob& output,
                                      bool layout_nxc,
                                      std::vector<Candidate>& candidates) const {
    const auto& a = output.attr;
    const int n = layout_nxc ? static_cast<int>(a.dims[1]) : static_cast<int>(a.dims[2]);
    const int fields = layout_nxc ? static_cast<int>(a.dims[2]) : static_cast<int>(a.dims[1]);
    if (n <= 0 || fields < 5) return;

    auto at = [&](int row, int field) -> float {
        if (layout_nxc) {
            return output.values[static_cast<size_t>(row) * fields + field];
        }
        return output.values[static_cast<size_t>(field) * n + row];
    };

    if (fields == 5) {
        for (int i = 0; i < n; ++i) {
            addCandidate(at(i, 0), at(i, 1), at(i, 2), at(i, 3), normalizeScore(at(i, 4)),
                         nullptr, 0,
                         0, 0, 1, 1, false,
                         candidates);
        }
        return;
    }

    std::vector<float> class_scores(std::max(0, fields - 5));
    for (int i = 0; i < n; ++i) {
        const float x = at(i, 0);
        const float y = at(i, 1);
        const float w = at(i, 2);
        const float h = at(i, 3);
        const float objectness = at(i, 4);

        for (int c = 5; c < fields; ++c) {
            class_scores[c - 5] = at(i, c);
        }

        addCandidate(x, y, w, h, objectness,
                     class_scores.empty() ? nullptr : class_scores.data(),
                     static_cast<int>(class_scores.size()),
                     0, 0, 1, 1, false,
                     candidates);
    }
}

void RknnYoloInferContext::decodeEndToEndXyxy(const OutputBlob& output,
                                               std::vector<Candidate>& candidates) const {
    const auto& a = output.attr;
    if (a.n_dims != 3 || a.dims[1] != 300 || a.dims[2] != 6) return;

    constexpr int kRows = 300;
    constexpr int kFields = 6;
    for (int row = 0; row < kRows; ++row) {
        const size_t base = static_cast<size_t>(row) * kFields;
        const float x1 = output.values[base + 0];
        const float y1 = output.values[base + 1];
        const float x2 = output.values[base + 2];
        const float y2 = output.values[base + 3];
        const float score = normalizeScore(output.values[base + 4]);
        const int class_id = static_cast<int>(std::round(output.values[base + 5]));

        const float width = x2 - x1;
        const float height = y2 - y1;
        if (score < config_.confidence_threshold || width <= 1.0f || height <= 1.0f) continue;

        candidates.push_back({
            (x1 + x2) * 0.5f,
            (y1 + y2) * 0.5f,
            width,
            height,
            score,
            class_id,
        });
    }
}

void RknnYoloInferContext::decodeYoloHeads(const std::vector<OutputBlob>& outputs,
                                       std::vector<Candidate>& candidates) const {
    for (const auto& output : outputs) {
        const auto& a = output.attr;
        if (a.n_dims == 5) {
            const int anchor_count = static_cast<int>(a.dims[1]);
            const int h = static_cast<int>(a.dims[2]);
            const int w = static_cast<int>(a.dims[3]);
            const int fields = static_cast<int>(a.dims[4]);
            if (anchor_count <= 0 || h <= 0 || w <= 0 || fields < 5) continue;

            std::vector<float> class_scores(std::max(0, fields - 5));
            for (int aidx = 0; aidx < anchor_count; ++aidx) {
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const size_t base =
                            (((static_cast<size_t>(aidx) * h + y) * w + x) * fields);
                        for (int c = 5; c < fields; ++c) {
                            class_scores[c - 5] = output.values[base + c];
                        }
                        addCandidate(output.values[base + 0],
                                     output.values[base + 1],
                                     output.values[base + 2],
                                     output.values[base + 3],
                                     output.values[base + 4],
                                     class_scores.empty() ? nullptr : class_scores.data(),
                                     static_cast<int>(class_scores.size()),
                                     x, y, w, h, true,
                                     candidates);
                    }
                }
            }
        } else if (a.n_dims == 4) {
            const int channels = static_cast<int>(a.dims[1]);
            const int h = static_cast<int>(a.dims[2]);
            const int w = static_cast<int>(a.dims[3]);
            const int anchor_count = 3;
            if (channels % anchor_count != 0 || h <= 0 || w <= 0) continue;
            const int fields = channels / anchor_count;
            if (fields < 5) continue;

            auto at = [&](int anchor, int field, int yy, int xx) -> float {
                const int c = anchor * fields + field;
                return output.values[(static_cast<size_t>(c) * h + yy) * w + xx];
            };

            std::vector<float> class_scores(std::max(0, fields - 5));
            for (int aidx = 0; aidx < anchor_count; ++aidx) {
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        for (int c = 5; c < fields; ++c) {
                            class_scores[c - 5] = at(aidx, c, y, x);
                        }
                        addCandidate(at(aidx, 0, y, x),
                                     at(aidx, 1, y, x),
                                     at(aidx, 2, y, x),
                                     at(aidx, 3, y, x),
                                     at(aidx, 4, y, x),
                                     class_scores.empty() ? nullptr : class_scores.data(),
                                     static_cast<int>(class_scores.size()),
                                     x, y, w, h, true,
                                     candidates);
                    }
                }
            }
        }
    }
}

void RknnYoloInferContext::addCandidate(float x, float y, float w, float h,
                                    float objectness,
                                    const float* class_scores,
                                    int class_count,
                                    int grid_x,
                                    int grid_y,
                                    int grid_w,
                                    int grid_h,
                                    bool from_grid_head,
                                    std::vector<Candidate>& candidates) const {
    float cls_score = 1.0f;
    int class_id = 0;
    if (class_count > 0 && class_scores) {
        cls_score = -std::numeric_limits<float>::infinity();
        for (int i = 0; i < class_count; ++i) {
            float s = normalizeScore(class_scores[i]);
            if (s > cls_score) {
                cls_score = s;
                class_id = i;
            }
        }
    }

    const float obj = normalizeScore(objectness);
    const float score = obj * cls_score;
    if (score < config_.confidence_threshold) return;

    const bool looks_normalized =
        std::fabs(x) <= 2.0f && std::fabs(y) <= 2.0f &&
        std::fabs(w) <= 2.0f && std::fabs(h) <= 2.0f;

    float cx = x;
    float cy = y;
    float bw = w;
    float bh = h;

    if (from_grid_head && looks_normalized) {
        float ox = x;
        float oy = y;
        if (ox < 0.0f || ox > 1.0f) ox = sigmoid(ox);
        if (oy < 0.0f || oy > 1.0f) oy = sigmoid(oy);
        cx = (static_cast<float>(grid_x) + ox) / static_cast<float>(grid_w) * input_w_;
        cy = (static_cast<float>(grid_y) + oy) / static_cast<float>(grid_h) * input_h_;
        bw = clampFloat(std::fabs(w), 0.0f, 1.0f) * input_w_;
        bh = clampFloat(std::fabs(h), 0.0f, 1.0f) * input_h_;
    } else if (looks_normalized) {
        cx = x * input_w_;
        cy = y * input_h_;
        bw = std::fabs(w) * input_w_;
        bh = std::fabs(h) * input_h_;
    }

    if (bw <= 1.0f || bh <= 1.0f) return;

    candidates.push_back({cx, cy, bw, bh, score, class_id});
}

float RknnYoloInferContext::normalizeScore(float v) const {
    if (v >= 0.0f && v <= 1.0f) return v;
    return sigmoid(v);
}

float RknnYoloInferContext::dequantizeValue(const void* data, size_t index,
                                        const rknn_tensor_attr& attr) const {
    if (attr.type == RKNN_TENSOR_FLOAT32) {
        return reinterpret_cast<const float*>(data)[index];
    }
    if (attr.type == RKNN_TENSOR_FLOAT16) {
        return rknn_fp16::halfToFloat(reinterpret_cast<const uint16_t*>(data)[index]);
    }
    if (attr.type == RKNN_TENSOR_INT8) {
        const int q = static_cast<int>(reinterpret_cast<const int8_t*>(data)[index]);
        if (attr.scale > 0.0f) {
            return (static_cast<float>(q - attr.zp)) * attr.scale;
        }
        return static_cast<float>(q);
    }
    if (attr.type == RKNN_TENSOR_UINT8) {
        const int q = static_cast<int>(reinterpret_cast<const uint8_t*>(data)[index]);
        if (attr.scale > 0.0f) {
            return (static_cast<float>(q - attr.zp)) * attr.scale;
        }
        return static_cast<float>(q);
    }
    return 0.0f;
}

size_t RknnYoloInferContext::elementCount(const rknn_tensor_attr& attr) const {
    if (attr.n_dims == 0) return 0;
    size_t count = 1;
    for (uint32_t i = 0; i < attr.n_dims; ++i) {
        count *= static_cast<size_t>(attr.dims[i]);
    }
    return count;
}

std::string RknnYoloInferContext::className(int class_id) const {
    if (class_id >= 0 && class_id < static_cast<int>(labels_.size())) {
        return labels_[class_id];
    }
    std::ostringstream oss;
    oss << "class_" << class_id;
    return oss.str();
}

void RknnYoloInferContext::printTensorAttr(const char* prefix, const rknn_tensor_attr& attr) const {
    std::cout << "[" << prefix << " " << attr.index << "]"
              << " 名称=" << attr.name
              << "，维度数量=" << attr.n_dims
              << "，维度=[";
    for (uint32_t i = 0; i < attr.n_dims; ++i) {
        if (i) std::cout << ",";
        std::cout << attr.dims[i];
    }
    std::cout << "]"
              << "，类型=" << tensorTypeToString(attr.type)
              << "，格式=" << tensorFormatToString(attr.fmt)
              << "，量化类型=" << tensorQntToString(attr.qnt_type)
              << "，zp=" << attr.zp
              << "，scale=" << attr.scale
              << std::endl;
}
