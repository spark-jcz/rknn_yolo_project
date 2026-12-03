#include "opencv_frame_source.h"

#include <algorithm>
#include <cctype>
#include <iostream>

namespace {

int backendFromString(const std::string& backend) {
    if (backend == "v4l2" || backend == "V4L2") return cv::CAP_V4L2;
    if (backend == "gstreamer" || backend == "GSTREAMER") return cv::CAP_GSTREAMER;
    // 显式指定 ffmpeg：读本地视频文件时用它，绕开 GStreamer 依赖链
    if (backend == "ffmpeg" || backend == "FFMPEG") return cv::CAP_FFMPEG;
    if (backend == "any" || backend == "ANY" || backend.empty()) return cv::CAP_ANY;
    return cv::CAP_ANY;
}

int fourccFromString(const std::string& fourcc) {
    if (fourcc.size() != 4) return 0;
    return cv::VideoWriter::fourcc(fourcc[0], fourcc[1], fourcc[2], fourcc[3]);
}

std::string fourccToString(double value) {
    const int code = static_cast<int>(value);
    std::string s(4, ' ');
    s[0] = static_cast<char>(code & 0xFF);
    s[1] = static_cast<char>((code >> 8) & 0xFF);
    s[2] = static_cast<char>((code >> 16) & 0xFF);
    s[3] = static_cast<char>((code >> 24) & 0xFF);
    return s;
}

}  // namespace

bool OpenCvFrameSource::open(const OpenCvFrameSourceConfig& config) {
    close();

    camera_input_ = isDigitsOnly(config.video_source);
    const int backend = backendFromString(config.backend);
    const bool opened = camera_input_
                            ? cap_.open(std::stoi(config.video_source), backend)
                            : cap_.open(config.video_source, backend);
    if (!opened) {
        std::cerr << "打开视频输入源失败：" << config.video_source << std::endl;
        return false;
    }

    // const int fourcc = fourccFromString(config.fourcc);
    // if (fourcc != 0) {
    //     cap_.set(cv::CAP_PROP_FOURCC, fourcc);
    // }
    // cap_.set(cv::CAP_PROP_FRAME_WIDTH, config.width);
    // cap_.set(cv::CAP_PROP_FRAME_HEIGHT, config.height);
    // if (config.fps > 0.0) {
    //     cap_.set(cv::CAP_PROP_FPS, config.fps);
    // }
    // actual_fps_ = cap_.get(cv::CAP_PROP_FPS);

    // 管道源（GStreamer 管道字符串）不做任何 set：
    // 实测 set 会被拒绝（返回 False）甚至卡死管道（caps 协商失败，取不到帧）
    const bool is_pipeline = config.video_source.find('!') != std::string::npos;

    const int fourcc = fourccFromString(config.fourcc);
    if (fourcc != 0 && !is_pipeline) {
        cap_.set(cv::CAP_PROP_FOURCC, fourcc);
    }
    if (!is_pipeline) {
        if (config.width > 0) {
            cap_.set(cv::CAP_PROP_FRAME_WIDTH, config.width);
        }
        if (config.height > 0) {
            cap_.set(cv::CAP_PROP_FRAME_HEIGHT, config.height);
        }
        if (config.fps > 0.0) {
            cap_.set(cv::CAP_PROP_FPS, config.fps);
        }
    }
    actual_fps_ = cap_.get(cv::CAP_PROP_FPS);

    //以上为改动部分

    if (config.debug) {
        std::cout << "[OpenCV][debug] source=" << config.video_source
                  << " backend=" << config.backend
                  << " request=" << config.width << "x" << config.height
                  << " fourcc=" << (config.fourcc.empty() ? "default" : config.fourcc)
                  << " fps=" << config.fps
                  << " actual=" << cap_.get(cv::CAP_PROP_FRAME_WIDTH)
                  << "x" << cap_.get(cv::CAP_PROP_FRAME_HEIGHT)
                  << " actual_fourcc=" << fourccToString(cap_.get(cv::CAP_PROP_FOURCC))
                  << " actual_fps=" << actual_fps_
                  << std::endl;
    }
    return true;
}

cv::Mat OpenCvFrameSource::captureFrame() {
    cv::Mat frame;
    cap_.read(frame);
    return frame;
}

bool OpenCvFrameSource::isCameraInput() const {
    return camera_input_;
}

double OpenCvFrameSource::actualFps() const {
    return actual_fps_;
}

void OpenCvFrameSource::close() {
    if (cap_.isOpened()) {
        cap_.release();
    }
    camera_input_ = false;
    actual_fps_ = 0.0;
}

bool OpenCvFrameSource::isDigitsOnly(const std::string& s) const {
    if (s.empty()) return false;
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char ch) { return std::isdigit(ch) != 0; });
}
