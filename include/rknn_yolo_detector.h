#pragma once

#include "detection_types.h"

#include <opencv2/core.hpp>

#include <memory>
#include <vector>

class RknnYoloDetector {
public:
    RknnYoloDetector();
    ~RknnYoloDetector();

    bool init(const ModelConfig& config);
    bool detect(const cv::Mat& frame, std::vector<DetectionResult>& result);
    bool validateInputFrame(const cv::Mat& frame) const;
    void release();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
