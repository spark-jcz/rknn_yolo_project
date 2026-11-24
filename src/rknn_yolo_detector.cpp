#include "rknn_yolo_detector.h"

#include "rknn_yolo_infer.h"
#include "rknn_support_utils.h"

#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>

namespace {

std::string coreToString(InferCoreNo core) {
    return rknn_support::coreToString(core);
}

}  // 匿名命名空间

struct RknnYoloDetector::Impl {
    struct Task {
        cv::Mat frame;
        std::vector<DetectionResult> result;
        bool ok = false;
        bool done = false;
        std::mutex mutex;
        std::condition_variable cond;
    };

    ~Impl() {
        release();
    }

    bool init(const ModelConfig& config);
    bool detect(const cv::Mat& frame, std::vector<DetectionResult>& result);
    bool validateInputFrame(const cv::Mat& frame) const;
    void release();

    void workerLoop(int worker_id, InferCoreNo core);
    void finishTask(const std::shared_ptr<Task>& task,
                    bool ok,
                    std::vector<DetectionResult> result);

    ModelConfig config_;
    std::vector<InferCoreNo> core_sequence_;
    std::vector<std::thread> workers_;

    std::queue<std::shared_ptr<Task>> tasks_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cond_;

    std::mutex init_mutex_;
    std::condition_variable init_cond_;
    int ready_count_ = 0;
    int failed_count_ = 0;

    bool initialized_ = false;
    bool stop_ = false;
};

RknnYoloDetector::RknnYoloDetector()
    : impl_(std::make_unique<Impl>()) {}

RknnYoloDetector::~RknnYoloDetector() {
    release();
}

bool RknnYoloDetector::init(const ModelConfig& config) {
    return impl_->init(config);
}

bool RknnYoloDetector::detect(const cv::Mat& frame, std::vector<DetectionResult>& result) {
    return impl_->detect(frame, result);
}

bool RknnYoloDetector::validateInputFrame(const cv::Mat& frame) const {
    return impl_->validateInputFrame(frame);
}

void RknnYoloDetector::release() {
    if (impl_) {
        impl_->release();
    }
}

bool RknnYoloDetector::Impl::init(const ModelConfig& config) {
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
    if (config_.inference_thread_num <= 0) {
        std::cerr << "inference_thread_num 必须为正数" << std::endl;
        return false;
    }

    core_sequence_ = config_.core_sequence;
    if (core_sequence_.empty()) {
        core_sequence_.assign(static_cast<size_t>(config_.inference_thread_num), config_.core_no);
    }
    if (static_cast<int>(core_sequence_.size()) != config_.inference_thread_num) {
        std::cerr << "core_sequence 长度必须等于 inference_thread_num" << std::endl;
        return false;
    }

    stop_ = false;
    ready_count_ = 0;
    failed_count_ = 0;

    workers_.reserve(static_cast<size_t>(config_.inference_thread_num));
    for (int i = 0; i < config_.inference_thread_num; ++i) {
        workers_.emplace_back(&Impl::workerLoop,
                              this,
                              i,
                              core_sequence_[static_cast<size_t>(i)]);
    }

    {
        std::unique_lock<std::mutex> lock(init_mutex_);
        init_cond_.wait(lock, [this]() {
            return ready_count_ + failed_count_ == static_cast<int>(workers_.size());
        });
    }

    if (failed_count_ > 0) {
        std::cerr << "YOLO 推理工作线程初始化失败" << std::endl;
        release();
        return false;
    }

    initialized_ = true;
    std::cout << "YOLO 推理线程池初始化完成，线程数：" << workers_.size() << std::endl;
    return true;
}

bool RknnYoloDetector::Impl::detect(const cv::Mat& frame,
                                    std::vector<DetectionResult>& result) {
    result.clear();

    if (!initialized_) {
        std::cerr << "YOLO 检测器尚未初始化" << std::endl;
        return false;
    }
    if (!validateInputFrame(frame)) {
        return false;
    }

    auto task = std::make_shared<Task>();
    task->frame = frame.clone();

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (stop_) {
            std::cerr << "YOLO 推理线程池已经停止" << std::endl;
            return false;
        }
        tasks_.push(task);
    }
    queue_cond_.notify_one();

    {
        std::unique_lock<std::mutex> lock(task->mutex);
        task->cond.wait(lock, [&task]() { return task->done; });
        if (!task->ok) {
            return false;
        }
        result = std::move(task->result);
    }

    return true;
}

bool RknnYoloDetector::Impl::validateInputFrame(const cv::Mat& frame) const {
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

void RknnYoloDetector::Impl::release() {
    std::queue<std::shared_ptr<Task>> pending;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        stop_ = true;
        pending.swap(tasks_);
    }
    queue_cond_.notify_all();

    while (!pending.empty()) {
        finishTask(pending.front(), false, {});
        pending.pop();
    }

    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();

    initialized_ = false;
    ready_count_ = 0;
    failed_count_ = 0;
}

void RknnYoloDetector::Impl::workerLoop(int worker_id, InferCoreNo core) {
    ModelConfig worker_config = config_;
    worker_config.core_no = core;
    worker_config.inference_thread_num = 1;
    worker_config.core_sequence.clear();

    std::cout << "[YOLO] 推理工作线程 " << worker_id
              << " 初始化，绑定 NPU 核心 " << coreToString(core) << std::endl;

    RknnYoloInferContext infer;
    const bool init_ok = infer.init(worker_config);
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        if (init_ok) {
            ++ready_count_;
        } else {
            ++failed_count_;
        }
    }
    init_cond_.notify_all();

    if (!init_ok) {
        std::cerr << "[YOLO] 推理工作线程 " << worker_id << " 初始化失败" << std::endl;
        return;
    }

    while (true) {
        std::shared_ptr<Task> task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cond_.wait(lock, [this]() { return stop_ || !tasks_.empty(); });
            if (stop_ && tasks_.empty()) {
                break;
            }
            task = tasks_.front();
            tasks_.pop();
        }

        std::vector<DetectionResult> result;
        const bool ok = infer.detect(task->frame, result);
        finishTask(task, ok, std::move(result));
    }

    infer.release();
    std::cout << "[YOLO] 推理工作线程 " << worker_id << " 退出" << std::endl;
}

void RknnYoloDetector::Impl::finishTask(const std::shared_ptr<Task>& task,
                                        bool ok,
                                        std::vector<DetectionResult> result) {
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->ok = ok;
        task->result = std::move(result);
        task->done = true;
    }
    task->cond.notify_one();
}
