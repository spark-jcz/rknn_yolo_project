#include "opencv_frame_source.h"
#include "rknn_yolo_infer.h"
#include "rknn_support_utils.h"

#include <opencv2/highgui.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <csignal>

static std::atomic<bool>* g_stop_flag_ptr = nullptr;

static void signalHandler(int) {
    if (g_stop_flag_ptr) g_stop_flag_ptr->store(true);
}

namespace {

constexpr size_t kInputQueueSize = 10;
constexpr size_t kResultQueueSize = 10;
constexpr uint64_t kDebugInterval = 1;

// 串口全局状态
std::string g_serial_port;
int g_serial_baud = 115200;
int g_serial_interval = 30;
int g_serial_fd = -1;

// 输出模式：0=字符，1=字节流
std::atomic<int> g_output_mode{0};

// 无帧看门狗：stream_timeout_sec 秒未收到新帧即判定断流
int g_stream_timeout_sec = 5;
std::atomic<int64_t> g_last_frame_ms{0};

int64_t nowSteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct FrameData {
    uint64_t id = 0;
    cv::Mat frame;
    double capture_ms = 0.0;
};

struct YoloFrameResult {
    uint64_t id = 0;
    cv::Mat vis;
    std::vector<DetectionResult> detections;
    size_t det_count = 0;
    double det_fps = 0.0;
};

struct WorkerInitState {
    std::mutex mutex;
    std::condition_variable cond;
    int ready_count = 0;
    int failed_count = 0;
};

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t max_size) : max_size_(max_size) {}

    bool push(T value) {
        std::lock_guard<std::mutex> lock(mutex_);
        bool dropped = false;
        if (queue_.size() >= max_size_) {
            queue_.pop();
            ++dropped_count_;
            dropped = true;
        }
        queue_.push(std::move(value));
        cond_.notify_one();
        return dropped;
    }

    bool waitPop(T& value, const std::atomic<bool>& stop_flag) {
        std::unique_lock<std::mutex> lock(mutex_);
        cond_.wait(lock, [&]() { return stop_flag.load() || !queue_.empty(); });
        if (queue_.empty()) return false;
        value = std::move(queue_.front());
        queue_.pop();
        return true;
    }

    bool tryPopLatest(T& value) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return false;
        while (queue_.size() > 1) {
            queue_.pop();
            ++dropped_count_;
        }
        value = std::move(queue_.front());
        queue_.pop();
        return true;
    }

    uint64_t droppedCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_count_;
    }

    void notifyAll() {
        cond_.notify_all();
    }

private:
    size_t max_size_ = 1;
    mutable std::mutex mutex_;
    std::condition_variable cond_;
    std::queue<T> queue_;
    uint64_t dropped_count_ = 0;
};

class RollingFpsCounter {
public:
    double tick() {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(mutex_);
        history_.push_back(now);
        while (!history_.empty() &&
               std::chrono::duration<double>(now - history_.front()).count() > 1.0) {
            history_.pop_front();
        }
        if (history_.size() < 2) return 0.0;
        const double span = std::chrono::duration<double>(now - history_.front()).count();
        return span > 0.0 ? static_cast<double>(history_.size() - 1) / span : 0.0;
    }

private:
    std::mutex mutex_;
    std::deque<std::chrono::steady_clock::time_point> history_;
};

std::string trim(const std::string& s);
bool readConfig(ModelConfig& model_config,
                OpenCvFrameSourceConfig& source_config,
                bool& no_show);
void initDisplay(bool no_show);
void releaseDisplay(bool no_show);

bool parseCoreSequence(const std::string& value, std::vector<InferCoreNo>& cores);
bool parseCoreToken(const std::string& token, InferCoreNo& core);
bool parseBool(const std::string& value);
std::string coreToString(InferCoreNo core);
std::string coreSequenceToString(const std::vector<InferCoreNo>& cores);
void printDebugConfig(const ModelConfig& model_config,
                      const OpenCvFrameSourceConfig& source_config,
                      bool no_show);
void printYoloDebugFrame(uint64_t frame_id,
                         double det_fps,
                         double infer_ms,
                         double capture_ms,
                         uint64_t input_drops,
                         uint64_t result_drops,
                         const cv::Mat& frame,
                         const std::vector<DetectionResult>& results);
// ---- 串口 ----
speed_t baudToConstant(int baud);
int openSerial(const std::string& port, int baud);
void closeSerial();
void writeSerialLine(const std::string& line);
void writeSerialDetection(const cv::Mat& frame,
                          const std::vector<DetectionResult>& results);
void captureLoop(const OpenCvFrameSourceConfig& source_config,
                 BoundedQueue<FrameData>& input_queue,
                 std::atomic<bool>& stop_flag);
void detectorLoop(int worker_id,
                  const ModelConfig& model_config,
                  BoundedQueue<FrameData>& input_queue,
                  BoundedQueue<YoloFrameResult>& result_queue,
                  RollingFpsCounter& det_fps_counter,
                  std::atomic<bool>& stop_flag,
                  std::atomic<uint64_t>& completed_count,
                  WorkerInitState& init_state,
                  bool debug,
                  int thread_num);
void drawDetections(cv::Mat& frame, const std::vector<DetectionResult>& results);
void drawFpsPanel(cv::Mat& frame, double display_fps, int thread_num, size_t det_count);
void drawTextBox(cv::Mat& frame,
                 const std::string& text,
                 cv::Point origin,
                 double scale,
                 const cv::Scalar& fg,
                 const cv::Scalar& bg);
bool shouldExitWindow();

void serialReadLoop(std::atomic<bool>& stop_flag);
void writeSerialBinary(const cv::Mat& frame, const std::vector<DetectionResult>& results);

}  // 匿名命名空间

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    cv::setNumThreads(1);

    // 1. 读取配置。
    ModelConfig model_config;
    OpenCvFrameSourceConfig source_config;
    bool no_show = false;
    if (!readConfig(model_config, source_config, no_show)) {
        return -1;
    }
    // if (model_config.debug) {
    //     printDebugConfig(model_config, source_config, no_show);
    // }
    printDebugConfig(model_config, source_config, no_show);

    source_config.debug = model_config.debug;

    BoundedQueue<FrameData> input_queue(kInputQueueSize);
    BoundedQueue<YoloFrameResult> result_queue(kResultQueueSize);
    RollingFpsCounter det_fps_counter;
    std::atomic<bool> stop_flag(false);
    
    // Ctrl+C 优雅退出
    g_stop_flag_ptr = &stop_flag;
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    std::atomic<uint64_t> completed_count(0);
    WorkerInitState init_state;

    std::vector<std::thread> detector_threads;
    detector_threads.reserve(static_cast<size_t>(model_config.inference_thread_num));
    for (int i = 0; i < model_config.inference_thread_num; ++i) {
        detector_threads.emplace_back(detectorLoop,
                                      i,
                                      std::cref(model_config),
                                      std::ref(input_queue),
                                      std::ref(result_queue),
                                      std::ref(det_fps_counter),
                                      std::ref(stop_flag),
                                      std::ref(completed_count),
                                      std::ref(init_state),
                                      model_config.debug,
                                      model_config.inference_thread_num);
    }

    {
        std::unique_lock<std::mutex> lock(init_state.mutex);
        init_state.cond.wait(lock, [&]() {
            return init_state.ready_count + init_state.failed_count ==
                   model_config.inference_thread_num;
        });
    }
    if (init_state.failed_count > 0) {
        std::cerr << "YOLO 推理工作线程初始化失败" << std::endl;
        stop_flag.store(true);
        input_queue.notifyAll();
        result_queue.notifyAll();
        for (auto& t : detector_threads) {
            if (t.joinable()) {
                t.join();
            }
        }
        return -1;
    }
    std::cout << "YOLO 推理线程池初始化完成，线程数：" << detector_threads.size() << std::endl;

    initDisplay(no_show);

    // 初始化串口
    std::thread serial_read_thread;
    if (!g_serial_port.empty()) {
        g_serial_fd = openSerial(g_serial_port, g_serial_baud);
        if (g_serial_fd >= 0) {
            serial_read_thread = std::thread(serialReadLoop, std::ref(stop_flag));
            std::cout << "[SERIAL] 默认输出模式：字符（发送 0x11 切换为字节流，0x10 切换回字符）" << std::endl;
        }
    }

    g_last_frame_ms.store(nowSteadyMs());   // 从启动就开始计「多久没帧」
    std::thread capture_thread(captureLoop,
                               std::cref(source_config),
                               std::ref(input_queue),
                               std::ref(stop_flag));

    // 无帧看门狗 v2（守护线程，detach，常驻）：
    // 1) stream_timeout_sec 秒未收到新帧（含首帧/首帧前的 open 阻塞）→ 判定断流，强制退出；
    // 2) 收到退出请求后 2 秒仍未退完（join/串口收尾卡住）→ 强制结束进程。
    std::thread([&stop_flag]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const int64_t last = g_last_frame_ms.load();
            if (last > 0 &&
                nowSteadyMs() - last > static_cast<int64_t>(g_stream_timeout_sec) * 1000) {
                std::cerr << "[WATCHDOG] " << g_stream_timeout_sec
                          << " 秒未收到新帧，判定视频流断开，强制退出" << std::endl;
                std::cerr.flush(); std::cout.flush();
                _exit(0);
            }
            if (stop_flag.load()) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                std::cerr << "[WATCHDOG] 退出超时，强制结束进程" << std::endl;
                std::cerr.flush(); std::cout.flush();
                _exit(0);
            }
        }
    }).detach();


    std::vector<DetectionResult> results;
    uint64_t serial_frame_count = 0;
    while (!stop_flag.load()) {
        YoloFrameResult result;
        if (result_queue.tryPopLatest(result)) {
            results = std::move(result.detections);
            if (!no_show && !result.vis.empty()) {
                cv::imshow("RKNN YOLO Detector", result.vis);
            }

            // 串口输出（每 g_serial_interval 帧输出一条）
            ++serial_frame_count;
            if (g_serial_fd >= 0 && serial_frame_count % g_serial_interval == 0) {
                writeSerialDetection(result.vis, results);
            }
        }

        if (!no_show) {
            if (shouldExitWindow()) {
                stop_flag.store(true);
                break;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    input_queue.notifyAll();
    result_queue.notifyAll();

    if (capture_thread.joinable()) {
        capture_thread.join();
    }
    for (auto& t : detector_threads) {
        if (t.joinable()) {
            t.join();
        }
    }

    if (serial_read_thread.joinable()) {
        serial_read_thread.join();
    }
    closeSerial();
    releaseDisplay(no_show);
    return 0;
}

namespace {

std::string trim(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

bool readConfig(ModelConfig& model_config,
                OpenCvFrameSourceConfig& source_config,
                bool& no_show) {
    std::ifstream config_file("detector_config.txt");
    if (!config_file.is_open()) {
        config_file.clear();
        config_file.open("../detector_config.txt");
    }
    if (!config_file.is_open()) {
        std::cerr << "打开 detector_config.txt 失败" << std::endl;
        return false;
    }

    bool explicit_core_sequence = false;
    std::string line;
    while (std::getline(config_file, line)) {
        const size_t comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        line = trim(line);
        if (line.empty()) continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            std::cerr << "配置行无效：" << line << std::endl;
            return false;
        }

        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));

        if (key == "model_path") {
            model_config.model_path = value;
        } else if (key == "labelName_path" || key == "labels_path") {
            model_config.labelName_path = value;
        } else if (key == "video_source" || key == "camera_source") {
            source_config.video_source = value;
        } else if (key == "confidence_threshold" || key == "conf") {
            model_config.confidence_threshold = std::stof(value);
        } else if (key == "nms_threshold" || key == "nms") {
            model_config.nms_threshold = std::stof(value);
        } else if (key == "camera_width" || key == "cam_width") {
            source_config.width = std::stoi(value);
        } else if (key == "camera_height" || key == "cam_height") {
            source_config.height = std::stoi(value);
        } else if (key == "camera_backend" || key == "backend") {
            source_config.backend = value;
        } else if (key == "camera_fourcc" || key == "fourcc") {
            source_config.fourcc = value;
        } else if (key == "camera_fps" || key == "fps") {
            source_config.fps = std::stod(value);
        } else if (key == "no_show") {
            no_show = parseBool(value);
        } else if (key == "debug") {
            model_config.debug = parseBool(value);
        } else if (key == "yolo_thread_num") {
            model_config.inference_thread_num = std::stoi(value);
        } else if (key == "yolo_core_sequence") {
            if (!parseCoreSequence(value, model_config.core_sequence)) return false;
            explicit_core_sequence = true;
        } else if (key == "serial_port") {
            g_serial_port = value;
        } else if (key == "serial_baud") {
            g_serial_baud = std::stoi(value);
        } else if (key == "serial_interval") {
            g_serial_interval = std::stoi(value);
            if (g_serial_interval < 1) g_serial_interval = 1;
        } else if (key == "stream_timeout_sec") {
            g_stream_timeout_sec = std::stoi(value);
            if (g_stream_timeout_sec < 1) g_stream_timeout_sec = 1;
        } else if (key == "core_no" || key == "core") {
            if (!parseCoreToken(value, model_config.core_no)) {
                std::cerr << "核心配置值无效：" << value << std::endl;
                return false;
            }
        } else {
            std::cerr << "未知配置项：" << key << std::endl;
            return false;
        }
    }

    if (model_config.model_path.empty() || source_config.video_source.empty()) {
        std::cerr << "缺少必需配置项：model_path 和 video_source" << std::endl;
        return false;
    }
    if (model_config.inference_thread_num <= 0) {
        std::cerr << "yolo_thread_num 必须为正数" << std::endl;
        return false;
    }

    if (!explicit_core_sequence) {
        const InferCoreNo default_core =
            model_config.core_no == InferCoreNo::AUTO ? InferCoreNo::CORE_2 : model_config.core_no;
        model_config.core_sequence.assign(static_cast<size_t>(model_config.inference_thread_num), default_core);
    }
    if (static_cast<int>(model_config.core_sequence.size()) != model_config.inference_thread_num) {
        std::cerr << "yolo_core_sequence 长度必须等于 yolo_thread_num" << std::endl;
        return false;
    }

    return true;
}

void initDisplay(bool no_show) {
    if (!no_show) {
        cv::namedWindow("RKNN YOLO Detector", cv::WINDOW_NORMAL);
        cv::resizeWindow("RKNN YOLO Detector", 960, 540);
    }
}

void releaseDisplay(bool no_show) {
    if (!no_show) {
        cv::destroyAllWindows();
    }
}

bool parseCoreSequence(const std::string& value, std::vector<InferCoreNo>& cores) {
    std::vector<InferCoreNo> parsed;
    std::stringstream ss(value);
    std::string token;
    while (std::getline(ss, token, ',')) {
        token = trim(token);
        InferCoreNo core = InferCoreNo::AUTO;
        if (!parseCoreToken(token, core)) {
            std::cerr << "yolo_core_sequence 中存在无效值：" << token << std::endl;
            return false;
        }
        parsed.push_back(core);
    }
    if (parsed.empty()) {
        std::cerr << "yolo_core_sequence 为空" << std::endl;
        return false;
    }
    cores.swap(parsed);
    return true;
}

bool parseCoreToken(const std::string& token, InferCoreNo& core) {
    return rknn_support::parseCoreToken(token, core);
}

bool parseBool(const std::string& value) {
    return value == "1" || value == "true" || value == "yes" || value == "on";
}

std::string coreToString(InferCoreNo core) {
    return rknn_support::coreToString(core);
}

std::string coreSequenceToString(const std::vector<InferCoreNo>& cores) {
    std::ostringstream oss;
    for (size_t i = 0; i < cores.size(); ++i) {
        if (i) oss << ",";
        oss << coreToString(cores[i]);
    }
    return oss.str();
}

void printDebugConfig(const ModelConfig& model_config,
                      const OpenCvFrameSourceConfig& source_config,
                      bool no_show) {
    std::cout << "[YOLO][debug] model=" << model_config.model_path
              << " source=" << source_config.video_source
              << " camera=" << source_config.width << "x" << source_config.height
              << " backend=" << source_config.backend
              << " fourcc=" << (source_config.fourcc.empty() ? "default" : source_config.fourcc)
              << " camera_fps=" << source_config.fps
              << " threads=" << model_config.inference_thread_num
              << " cores=" << coreSequenceToString(model_config.core_sequence)
              << " conf=" << model_config.confidence_threshold
              << " nms=" << model_config.nms_threshold
              << " no_show=" << (no_show ? 1 : 0)
              << std::endl;
}

void printYoloDebugFrame(uint64_t frame_id,
                         double det_fps,
                         double infer_ms,
                         double capture_ms,
                         uint64_t input_drops,
                         uint64_t result_drops,
                         const cv::Mat& frame,
                         const std::vector<DetectionResult>& results) {
    // 视场中心作为坐标原点
    const double cx_origin = frame.cols / 2.0;
    const double cy_origin = frame.rows / 2.0;

    std::cout << "========================================" << std::endl;
    std::cout << "[DET] frame=" << frame_id
              << " 检测数量=" << results.size()
              << " FPS=" << std::fixed << std::setprecision(1) << det_fps
              << std::endl;

    if (results.empty()) {
        std::cout << "  (无检测目标)" << std::endl;
    }

    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];

        // 物体框中心（图像坐标系，原点左上角）
        double img_cx = r.bbox.x + r.bbox.width / 2.0;
        double img_cy = r.bbox.y + r.bbox.height / 2.0;

        // 转换到以视场中心为原点的平面直角坐标系
        // x轴：右为正，左为负
        // y轴：上为正，下为负（图像y轴向下，需要翻转）
        double coord_x = img_cx - cx_origin;
        double coord_y = cy_origin - img_cy;

        std::cout << std::fixed << std::setprecision(1)
                  << "  [" << i << "] 物体: " << r.class_name
                  << "  置信度: " << r.confidence
                  << "  中心坐标: (" << coord_x << ", " << coord_y << ")"
                  << std::endl;
    }
}

void captureLoop(const OpenCvFrameSourceConfig& source_config,
                 BoundedQueue<FrameData>& input_queue,
                 std::atomic<bool>& stop_flag) {
    OpenCvFrameSource source;
    if (!source.open(source_config)) {
        stop_flag.store(true);
        input_queue.notifyAll();
        //g_last_frame_ms.store(nowSteadyMs());  
        return;
    }

    // 指定 FPS 时进行帧间节流（视频文件场景）
    const double target_fps = source_config.fps;
    auto next_frame_time = std::chrono::steady_clock::now();

    uint64_t frame_id = 0;
    while (!stop_flag.load()) {
        if (target_fps > 0.0) {
            std::this_thread::sleep_until(next_frame_time);
            next_frame_time += std::chrono::microseconds(
                static_cast<int64_t>(1000000.0 / target_fps));
        }

        const auto start = std::chrono::steady_clock::now();
        cv::Mat frame = source.captureFrame();
        const auto end = std::chrono::steady_clock::now();
        if (frame.empty()) {
            std::cerr << "读取到空图像，YOLO 采集线程退出" << std::endl;
            stop_flag.store(true);
            break;
        }
        g_last_frame_ms.store(nowSteadyMs());   // 成功取帧才刷新

        FrameData data;
        data.id = ++frame_id;
        data.capture_ms = std::chrono::duration<double, std::milli>(end - start).count();
        data.frame = frame.clone();
        input_queue.push(std::move(data));
    }

    source.close();
    input_queue.notifyAll();
}

void detectorLoop(int worker_id,
                  const ModelConfig& model_config,
                  BoundedQueue<FrameData>& input_queue,
                  BoundedQueue<YoloFrameResult>& result_queue,
                  RollingFpsCounter& det_fps_counter,
                  std::atomic<bool>& stop_flag,
                  std::atomic<uint64_t>& completed_count,
                  WorkerInitState& init_state,
                  bool debug,
                  int thread_num) {
    ModelConfig worker_config = model_config;
    worker_config.inference_thread_num = 1;
    worker_config.core_no =
        model_config.core_sequence[static_cast<size_t>(worker_id)];
    worker_config.core_sequence.clear();

    std::cout << "[YOLO] 推理工作线程 " << worker_id
              << " 初始化，绑定 NPU 核心 " << coreToString(worker_config.core_no)
              << std::endl;

    RknnYoloInferContext infer;
    const bool init_ok = infer.init(worker_config);
    {
        std::lock_guard<std::mutex> lock(init_state.mutex);
        if (init_ok) {
            ++init_state.ready_count;
        } else {
            ++init_state.failed_count;
        }
    }
    init_state.cond.notify_all();

    if (!init_ok) {
        std::cerr << "[YOLO] 推理工作线程 " << worker_id << " 初始化失败" << std::endl;
        stop_flag.store(true);
        input_queue.notifyAll();
        return;
    }

    while (!stop_flag.load()) {
        FrameData frame_data;
        if (!input_queue.waitPop(frame_data, stop_flag)) {
            continue;
        }
        if (frame_data.frame.empty()) {
            continue;
        }

        std::vector<DetectionResult> results;
        const auto infer_start = std::chrono::steady_clock::now();
        const bool ok = infer.detect(frame_data.frame, results);
        const auto infer_end = std::chrono::steady_clock::now();
        if (!ok) {
            continue;
        }

        const double infer_ms =
            std::chrono::duration<double, std::milli>(infer_end - infer_start).count();
        const double det_fps = det_fps_counter.tick();
        const uint64_t done = ++completed_count;

        if (debug && done % kDebugInterval == 0) {
            printYoloDebugFrame(frame_data.id,
                                det_fps,
                                infer_ms,
                                frame_data.capture_ms,
                                input_queue.droppedCount(),
                                result_queue.droppedCount(),
                                frame_data.frame,
                                results);
        }

        cv::Mat vis = frame_data.frame.clone();
        drawDetections(vis, results);
        drawFpsPanel(vis, det_fps, thread_num, results.size());

        YoloFrameResult output;
        output.id = frame_data.id;
        output.vis = std::move(vis);
        output.det_count = results.size();
        output.detections = std::move(results);
        output.det_fps = det_fps;
        result_queue.push(std::move(output));
    }

    infer.release();
    std::cout << "[YOLO] 推理工作线程 " << worker_id << " 退出" << std::endl;
}

void drawDetections(cv::Mat& frame, const std::vector<DetectionResult>& results) {
    for (const auto& result : results) {
        cv::rectangle(frame, result.bbox, cv::Scalar(0, 0, 255), 2);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(3)
            << result.class_name
            << " " << result.confidence
            << " x=" << result.bbox.x
            << " y=" << result.bbox.y
            << " w=" << result.bbox.width
            << " h=" << result.bbox.height;
        const int label_y = result.bbox.y > 60
                                ? result.bbox.y - 6
                                : std::min(frame.rows - 5, result.bbox.y + result.bbox.height + 20);
        drawTextBox(frame,
                    oss.str(),
                    cv::Point(result.bbox.x, label_y),
                    0.55,
                    cv::Scalar(255, 255, 255),
                    cv::Scalar(0, 0, 160));
    }
}

void drawFpsPanel(cv::Mat& frame, double display_fps, int thread_num, size_t det_count) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << "YOLO FPS: " << display_fps
        << " | threads: " << thread_num
        << " | det: " << det_count;
    drawTextBox(frame, oss.str(), cv::Point(10, 26), 0.7,
                cv::Scalar(255, 255, 255), cv::Scalar(30, 30, 30));
}

void drawTextBox(cv::Mat& frame,
                 const std::string& text,
                 cv::Point origin,
                 double scale,
                 const cv::Scalar& fg,
                 const cv::Scalar& bg) {
    int baseline = 0;
    const int thickness = 2;
    const cv::Size text_size =
        cv::getTextSize(text, cv::FONT_HERSHEY_SIMPLEX, scale, thickness, &baseline);
    const int margin = 4;
    origin.x = std::max(margin, std::min(origin.x, frame.cols - text_size.width - margin));
    origin.y = std::max(text_size.height + margin,
                        std::min(origin.y, frame.rows - baseline - margin));

    cv::Rect bg_rect(origin.x - margin,
                     origin.y - text_size.height - margin,
                     text_size.width + margin * 2,
                     text_size.height + baseline + margin * 2);
    bg_rect &= cv::Rect(0, 0, frame.cols, frame.rows);
    cv::rectangle(frame, bg_rect, bg, cv::FILLED);
    cv::putText(frame, text, origin, cv::FONT_HERSHEY_SIMPLEX, scale, fg, thickness);
}

bool shouldExitWindow() {
    const int key = cv::waitKey(1) & 0xFF;
    return key == 'q' || key == 27;
}

void writeSerialBinary(const cv::Mat& frame,
                       const std::vector<DetectionResult>& results) {
    if (g_serial_fd < 0 || frame.empty()) return;

    // 整数形式的视场中心
    const int origin_x = frame.cols / 2;
    const int origin_y = frame.rows / 2;

    auto classToType = [](const std::string& name) -> uint8_t {
        if (name == "person") return 0x01;
        if (name == "dog")    return 0x02;
        if (name == "cat")    return 0x03;
        return 0x00;
    };

    auto packFloat = [](float val, uint8_t* dst) {
        uint32_t bits;
        std::memcpy(&bits, &val, 4);
        dst[0] = static_cast<uint8_t>(bits & 0xFF);
        dst[1] = static_cast<uint8_t>((bits >> 8) & 0xFF);
        dst[2] = static_cast<uint8_t>((bits >> 16) & 0xFF);
        dst[3] = static_cast<uint8_t>((bits >> 24) & 0xFF);
    };

    auto sendFrame = [&](uint8_t obj_type, float coord_x, float coord_y) {
        uint8_t buf[21] = {};
        buf[0]  = 0xA5; buf[1]  = 0xDA; buf[2]  = 0x15; buf[3]  = 0x00;
        buf[4]  = 0x00; buf[5]  = 0x00; buf[6]  = 0x00; buf[7]  = 0x00;
        buf[8]  = 0x01; buf[9]  = 0x02; buf[10] = 0x55;
        buf[11] = obj_type;
        packFloat(coord_x, &buf[12]);
        packFloat(coord_y, &buf[16]);
        uint8_t sum = 0;
        for (int i = 0; i < 20; ++i) sum += buf[i];
        buf[20] = static_cast<uint8_t>(-static_cast<int8_t>(sum));

        ssize_t written = ::write(g_serial_fd, buf, 21);
        if (written < 0) {
            std::cerr << "[SERIAL] 二进制写入失败" << std::endl;
        }
        tcdrain(g_serial_fd);
    };

    if (results.empty()) {
        sendFrame(0x00, 0.0f, 0.0f);
    } else {
        for (const auto& r : results) {
            // 全部用整数计算，最后一步才转 float
            int center_x = r.bbox.x + r.bbox.width / 2;
            int center_y = r.bbox.y + r.bbox.height / 2;
            int offset_x = center_x - origin_x;
            int offset_y = origin_y - center_y;
            float coord_x = static_cast<float>(offset_x);
            float coord_y = static_cast<float>(offset_y);
            sendFrame(classToType(r.class_name), coord_x, coord_y);
        }
    }
}

void serialReadLoop(std::atomic<bool>& stop_flag) {
    uint8_t byte;
    while (!stop_flag.load()) {
        ssize_t n = ::read(g_serial_fd, &byte, 1);
        if (n == 1) {
            if (byte == 0x11) {
                if (g_output_mode.load() == 0) {
                    g_output_mode.store(1);
                    std::cout << "[SERIAL] 输出模式切换为：字节流" << std::endl;
                } else {
                    std::cout << "[SERIAL] 当前已是字节流模式，无需切换" << std::endl;
                }
            } else if (byte == 0x10) {
                if (g_output_mode.load() == 1) {
                    g_output_mode.store(0);
                    std::cout << "[SERIAL] 输出模式切换为：字符" << std::endl;
                } else {
                    std::cout << "[SERIAL] 当前已是字符模式，无需切换" << std::endl;
                }
            }
        }
        if (n <= 0) {
            usleep(10000);
        }
    }
}

speed_t baudToConstant(int baud) {
    switch (baud) {
        case 9600:   return B9600;
        case 19200:  return B19200;
        case 38400:  return B38400;
        case 57600:  return B57600;
        case 115200: return B115200;
        case 230400: return B230400;
        case 460800: return B460800;
        case 921600: return B921600;
        default:     return B115200;
    }
}

int openSerial(const std::string& port, int baud) {
    int fd = ::open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        std::cerr << "[SERIAL] 打开串口失败：" << port
                  << " (" << strerror(errno) << ")" << std::endl;
        return -1;
    }

    struct termios tty {};
    if (tcgetattr(fd, &tty) != 0) {
        std::cerr << "[SERIAL] 获取串口属性失败" << std::endl;
        ::close(fd);
        return -1;
    }

    cfsetospeed(&tty, baudToConstant(baud));
    cfsetispeed(&tty, baudToConstant(baud));

    tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CRTSCTS;
    tty.c_cflag |= CLOCAL;

    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    tty.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP
                    | INLCR | IGNCR | ICRNL);

    tty.c_oflag &= ~OPOST;
    tty.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);

    tty.c_cc[VMIN]  = 0;
    tty.c_cc[VTIME] = 0;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        std::cerr << "[SERIAL] 设置串口属性失败" << std::endl;
        ::close(fd);
        return -1;
    }

    tcflush(fd, TCOFLUSH);
    std::cout << "[SERIAL] 串口打开成功：" << port
              << " @ " << baud << "bps" << std::endl;
    return fd;
}

void closeSerial() {
    if (g_serial_fd >= 0) {
        ::close(g_serial_fd);
        g_serial_fd = -1;
        std::cout << "[SERIAL] 串口已关闭" << std::endl;
    }
}

void writeSerialLine(const std::string& line) {
    if (g_serial_fd < 0) return;
    const std::string data = line + "\r\n";
    ssize_t written = ::write(g_serial_fd, data.c_str(), data.size());
    if (written < 0) {
        std::cerr << "[SERIAL] 写入失败" << std::endl;
    }
    tcdrain(g_serial_fd);
}

void writeSerialDetection(const cv::Mat& frame,
                          const std::vector<DetectionResult>& results) {
    if (g_serial_fd < 0) return;
    if (g_output_mode.load() == 1) {
        writeSerialBinary(frame, results);
        return;
    }
    if (frame.empty() || results.empty()) return;

    const double cx_origin = frame.cols / 2.0;
    const double cy_origin = frame.rows / 2.0;

    for (const auto& r : results) {
        double img_cx = r.bbox.x + r.bbox.width / 2.0;
        double img_cy = r.bbox.y + r.bbox.height / 2.0;
        double coord_x = img_cx - cx_origin;
        double coord_y = cy_origin - img_cy;

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(0);
        oss << "@DET," << r.class_name
            << "," << r.confidence
            << "," << coord_x
            << "," << coord_y;
        writeSerialLine(oss.str());
    }
}

}  // 匿名命名空间
