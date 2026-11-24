#pragma once

#include <opencv2/core.hpp>

#include <string>
#include <vector>

enum class InferCoreNo {
    AUTO,
    CORE_0,
    CORE_1,
    CORE_2,
    CORE_0_1,
    CORE_0_1_2
};

struct DetectionResult {
    cv::Rect bbox;
    float confidence = 0.0f;
    int class_id = 0;
    std::string class_name;

    int area() const {
        return bbox.width * bbox.height;
    }
};

struct ModelConfig {
    std::string model_path = "";
    std::string labelName_path = "";
    float confidence_threshold = 0.5f;
    float nms_threshold = 0.4f;
    InferCoreNo core_no = InferCoreNo::AUTO;
    bool debug = false;

    // 工程扩展字段：用于保持旧 main_v2 的 YOLO 多线程和 NPU 核心分配策略。
    int inference_thread_num = 3;
    std::vector<InferCoreNo> core_sequence = {
        InferCoreNo::CORE_2,
        InferCoreNo::CORE_2,
        InferCoreNo::CORE_2
    };
};
