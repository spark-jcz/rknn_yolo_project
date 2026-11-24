#pragma once

#include "detection_types.h"
#include "rknn_api.h"

#include <opencv2/core.hpp>

#include <cstdint>
#include <string>
#include <vector>

class RknnYoloInferContext {
public:
    RknnYoloInferContext();
    ~RknnYoloInferContext();

    bool init(const ModelConfig& config);
    bool detect(const cv::Mat& frame, std::vector<DetectionResult>& result);
    bool validateInputFrame(const cv::Mat& frame) const;
    void release();

private:
    struct OutputBlob {
        rknn_tensor_attr attr{};
        std::vector<float> values;
    };

    struct Candidate {
        float cx = 0.0f;
        float cy = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        float score = 0.0f;
        int class_id = 0;
    };

    enum class OutputMode {
        UNSUPPORTED,
        END_TO_END_XYXY,
        COMBINED_NXC,
        COMBINED_CXN,
        YOLO_HEADS
    };

    bool loadModelFile(const std::string& model_path, std::vector<uint8_t>& data) const;
    bool queryTensorAttrs();
    bool setupInputInfo();
    bool setupOutputMode();
    bool loadLabels(const std::string& path);
    bool setCore(InferCoreNo core_no);

    bool preprocess(const cv::Mat& frame, std::vector<uint8_t>& input_buffer,
                    rknn_tensor_type& input_type, rknn_tensor_format& input_fmt);
    bool fetchOutputs(std::vector<OutputBlob>& outputs);
    bool decodeOutputs(const std::vector<OutputBlob>& outputs,
                       int orig_w, int orig_h,
                       std::vector<DetectionResult>& result);

    void decodeCombined(const OutputBlob& output, bool layout_nxc,
                        std::vector<Candidate>& candidates) const;
    void decodeEndToEndXyxy(const OutputBlob& output,
                            std::vector<Candidate>& candidates) const;
    void decodeYoloHeads(const std::vector<OutputBlob>& outputs,
                         std::vector<Candidate>& candidates) const;
    void addCandidate(float x, float y, float w, float h,
                      float objectness,
                      const float* class_scores,
                      int class_count,
                      int grid_x,
                      int grid_y,
                      int grid_w,
                      int grid_h,
                      bool from_grid_head,
                      std::vector<Candidate>& candidates) const;

    float normalizeScore(float v) const;
    float dequantizeValue(const void* data, size_t index, const rknn_tensor_attr& attr) const;
    size_t elementCount(const rknn_tensor_attr& attr) const;
    std::string className(int class_id) const;
    void printTensorAttr(const char* prefix, const rknn_tensor_attr& attr) const;

private:
    ModelConfig config_;
    rknn_context ctx_ = 0;
    rknn_input_output_num io_num_{};
    std::vector<rknn_tensor_attr> input_attrs_;
    std::vector<rknn_tensor_attr> output_attrs_;
    std::vector<std::string> labels_;

    int input_w_ = 0;
    int input_h_ = 0;
    int input_c_ = 0;
    rknn_tensor_format input_fmt_ = RKNN_TENSOR_NHWC;
    rknn_tensor_type input_type_ = RKNN_TENSOR_UINT8;
    bool initialized_ = false;

    OutputMode output_mode_ = OutputMode::UNSUPPORTED;
    int combined_output_index_ = -1;
};

