#pragma once

#include <opencv2/core.hpp>
#include <opencv2/videoio.hpp>

#include <string>

struct OpenCvFrameSourceConfig {
    std::string video_source = "0";
    int width = 1920;
    int height = 1080;
    std::string backend = "any";
    std::string fourcc = "";
    double fps = 0.0;
    bool debug = false;
};

class OpenCvFrameSource {
public:
    bool open(const OpenCvFrameSourceConfig& config);
    cv::Mat captureFrame();
    bool isCameraInput() const;
    double actualFps() const;
    void close();

private:
    bool isDigitsOnly(const std::string& s) const;

    cv::VideoCapture cap_;
    bool camera_input_ = false;
    double actual_fps_ = 0.0;
};
