#include "com_proto.h"
#include "json_lite.h"
#include "opencv_frame_source.h"
#include "rknn_yolo_infer.h"
#include "rknn_support_utils.h"

#include <opencv2/highgui.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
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
#include <poll.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>

static std::atomic<bool>* g_stop_flag_ptr = nullptr;

static void signalHandler(int) {
    if (g_stop_flag_ptr) g_stop_flag_ptr->store(true);
}

namespace {

constexpr size_t kInputQueueSize = 10;
constexpr size_t kResultQueueSize = 10;
constexpr uint64_t kDebugInterval = 1;
// 串口属性自愈的巡检周期。termios 是设备级共享的，任何进程都能改；
// 最常见的破坏是把 c_cflag 的 CSIZE 位清零（stty 显示 cs5），
// 此后每个字节只发出低 5 位，对端全部校验失败而本进程毫不知情。
// 一次 tcgetattr 的开销可忽略，5 秒足够在「静默失效」变得难以排查之前抓到。
constexpr int64_t kSerialCheckMs = 5000;

// 串口全局状态
std::string g_serial_port;
int g_serial_baud = 115200;
int g_serial_fd = -1;
// openSerial 成功时设置下去的完整属性，作为自愈的比对基准与还原目标。
// 只有 c_cflag 里 CSIZE/PARENB/CSTOPB/CRTSCTS、c_oflag 的 OPOST、
// 以及波特率被外部改动才需要还原 —— 其余项改动不影响帧内的位格式。
struct termios g_serial_expected {};
bool g_serial_expected_valid = false;
// 单实例锁的 fd：只用来持有 flock，故意不关闭，进程退出时由内核释放
int g_lock_fd = -1;

// ---- 协议 v1.1 全局状态 ----
// 帧内 ts_ms 的起点：程序启动时刻，之后单调递增
int64_t g_t0_ms = 0;
// 串口写锁：心跳线程、图像帧、航迹帧三个写者共用，保证一帧 COM_FRAME_LEN 字节不被交错
std::mutex g_wr_mutex;
// 心跳 status 里由其它模块维护的位（bit1 航迹装订 / bit3 有目标），
// bit0 与 bit2 由心跳线程每轮实时计算
std::atomic<uint8_t> g_status{COM_ST_VISION_ALIVE};
std::atomic<uint64_t> g_hb_sent{0};

// bit2 判据：500ms 内有帧才算视频有效
constexpr int64_t kVideoValidMs = 500;

// ---- 运行参数（detector_config.txt 可覆盖，代码里只留兜底默认值）----
// 这些原本是 constexpr，改一个数字就要重编译；现在全部走配置项，
// 板上就地改 detector_config.txt、重启进程即可生效。
// readConfig 之后只读，不再被任何线程写入，所以不必加锁。
struct RuntimeParams {
    // 图像帧（0x03）发送频率，跟随相机固定时基
    double frame_hz = 13.8;
    // 检测结果超过这个时长没更新，就认为目标已丢失，发 valid=0 而不是重发旧坐标
    int64_t target_stale_ms = 200;
    // 无帧看门狗：这么多秒没收到新帧即判定断流，清 status.bit2/bit3（心跳继续）；
    // 与下面的 stream_exit_ms 分工不同 —— 这里只判「断流」，那里决定要不要退进程
    int64_t stream_timeout_sec = 5;
    // 断流持续超过这个时长才退出进程（给守护脚本留重启入口）；0 表示永不退出
    int64_t stream_exit_ms = 60 * 1000;
    // 航迹帧（0x02）UDP 接收端口
    uint16_t wp_udp_port = 5005;
    // 航迹发送策略自 v1.2 起固定为「纯事件触发」：首次装订发 1 帧、内容变化发 1 帧，
    // 其余情况不发，因此不再有重发周期参数（wp_repeat_ms 仅作兼容解析后忽略）。
};
RuntimeParams g_rt;

// 协议常量：属于帧格式定义的一部分，不随部署环境变化，保持 constexpr。
// 总控机下发的 UDP 报文：0x06 + uint32 LE len + UTF-8 JSON
constexpr uint8_t kWpUdpType = 0x06;
// 单包上限：16 点航迹的 JSON 约 600 字节，留足余量又不吃栈
constexpr size_t kWpRxMax = 4096;

std::atomic<uint64_t> g_wp_sent{0};

// FNV-1a 64：与 tx_test.c 的判定一致，用于判断航迹内容是否真的变化
uint64_t fnv1a64(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// 无帧看门狗的判据参数见 RuntimeParams::stream_timeout_sec
std::atomic<int64_t> g_last_frame_ms{0};
// 是否真的收到过帧。区分「刚启动还没来帧」与「曾经有帧后来断了」，
// 否则启动后 500ms 内会误报 VIDEO_VALID。
std::atomic<bool> g_have_frame{false};

int64_t nowSteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 帧协议用的时间戳：从启动时刻起算的毫秒数。
// 与 nowSteadyMs() 同源，避免调度基准和时间戳基准不一致带来漂移。
uint32_t nowMs() {
    const int64_t d = nowSteadyMs() - g_t0_ms;
    return d > 0 ? static_cast<uint32_t>(d) : 0u;
}

// 图像帧节拍用微秒，避免 72.5ms 周期被毫秒取整后累积漂移
int64_t nowSteadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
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
void printRunConfig(const ModelConfig& model_config,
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
// 串口属性自愈：比对当前 termios 与 openSerial 时设置的值，被外部改坏就拉回。
// 心跳线程每 kSerialCheckMs 调一次，平时只多一次 tcgetattr。
void verifySerialAttributes();
// 单实例锁：拿不到锁说明已有检测器在写同一个串口，直接退出
bool acquireInstanceLock();
// 完整写入，内部处理 EAGAIN/EINTR；返回 false 表示本帧没能完整发出
bool write_all(int fd, const uint8_t* data, size_t n);
// 心跳线程：5Hz 发送 0x01 帧，status 每轮实时计算
void heartbeatLoop(std::atomic<bool>& stop_flag);
// 航迹线程：UDP 收总控机下发的 0x06 报文，去重后连发 3 帧 0x02。
// 与视频链完全独立：视频断了航迹照样重发。
void waypointLoop(std::atomic<bool>& stop_flag);
// 检测框坐标系转换：图像左上角原点 -> 画面中心原点、y 向下为正
com_box toComBox(const DetectionResult& det, int frame_w, int frame_h);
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

}  // 匿名命名空间

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    cv::setNumThreads(1);

    // 1. 读取配置。
    ModelConfig model_config;
    OpenCvFrameSourceConfig source_config;
    // 板子不配显示屏，headless 是安全默认：no_show=0 才会 opencv namedWindow。
    bool no_show = true;
    if (!readConfig(model_config, source_config, no_show)) {
        return -1;
    }
    // 必须在开串口、起线程之前拿锁：第二个实例连 ttyS9 都不该碰
    if (!acquireInstanceLock()) {
        return 1;
    }
    printRunConfig(model_config, source_config, no_show);

    // 生效参数一行打印，机器可读，方便板上核对「我到底按什么在跑」。
    // 不受 debug 开关影响：这是运行契约，不是调试信息。
    std::cout << "[CONFIG] frame_hz=" << g_rt.frame_hz
              << " target_stale_ms=" << g_rt.target_stale_ms
              << " stream_timeout_sec=" << g_rt.stream_timeout_sec
              << " stream_exit_ms=" << g_rt.stream_exit_ms
              << " wp_udp_port=" << g_rt.wp_udp_port
              << " wp_send=event-only"
              << " no_show=" << (no_show ? 1 : 0)
              << " debug=" << (model_config.debug ? 1 : 0)
              << std::endl;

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

    // 协议时钟起点：心跳与图像帧的 ts_ms 都从这里起算
    g_t0_ms = nowSteadyMs();

    // 初始化串口
    if (!g_serial_port.empty()) {
        g_serial_fd = openSerial(g_serial_port, g_serial_baud);
    }
    if (g_serial_fd < 0) {
        std::cerr << "[SERIAL] 串口未就绪，心跳帧不会发出" << std::endl;
    }

    g_last_frame_ms.store(nowSteadyMs());   // 从启动就开始计「多久没帧」
    std::thread heartbeat_thread(heartbeatLoop, std::ref(stop_flag));
    std::cout << "[HB] 心跳线程已启动：" << (1000 / COM_HB_PERIOD_MS)
              << "Hz（空闲填充：有目标时让位给 0x03），status 随视频流实时变化；"
              << "串口属性每 " << (kSerialCheckMs / 1000) << " 秒自检一次" << std::endl;

    // 航迹线程与视频链独立：即使视频源没就绪也照常收报、装订航迹
    std::thread waypoint_thread(waypointLoop, std::ref(stop_flag));

    std::thread capture_thread(captureLoop,
                               std::cref(source_config),
                               std::ref(input_queue),
                               std::ref(stop_flag));

    // 无帧看门狗 v3（守护线程，detach，常驻）：
    // 1) stream_timeout_sec 秒未收到新帧 → 判定断流，清 status.bit2/bit3，
    //    进程继续运行等待流恢复。这样飞控能区分「视觉端死了」（心跳停）
    //    与「只是没视频」（心跳在、bit2=0）。
    // 2) 断流累计到 stream_exit_ms 才退出进程，给守护脚本留重启入口。
    // 3) 收到退出请求后 2 秒仍未退完（join/串口收尾卡住）→ 强制结束进程。
    std::thread([&stop_flag]() {
        bool stream_lost = false;
        int64_t lost_since_ms = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            const int64_t now = nowSteadyMs();
            const int64_t last = g_last_frame_ms.load();
            const bool no_frame =
                last > 0 &&
                now - last > g_rt.stream_timeout_sec * 1000;

            if (no_frame) {
                // bit2 心跳线程 500ms 后本来也会清；这里显式清是为了让 bit3
                // 同时失效——最后一帧算出来的目标坐标已经不可信了。
                g_status.fetch_and(static_cast<uint8_t>(
                    ~COM_ST_VIDEO_VALID & ~COM_ST_TARGET_PRESENT));

                if (!stream_lost) {
                    stream_lost = true;
                    lost_since_ms = now;
                    std::cerr << "[WATCHDOG] " << g_rt.stream_timeout_sec
                              << " 秒未收到新帧，判定视频断流；已清 status.bit2/bit3，"
                                 "心跳继续" << std::endl;
                    std::cerr.flush();
                } else if (g_rt.stream_exit_ms > 0 &&
                           now - lost_since_ms >= g_rt.stream_exit_ms) {
                    std::cerr << "[WATCHDOG] 断流已持续 " << (g_rt.stream_exit_ms / 1000)
                              << " 秒，退出进程等待重启" << std::endl;
                    std::cerr.flush(); std::cout.flush();
                    _exit(0);
                }
            } else if (stream_lost) {
                stream_lost = false;
                std::cout << "[WATCHDOG] 视频流已恢复" << std::endl;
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

    // 图像帧发送状态。只在主循环这一条线程里访问，不需要加锁。
    com_box last_box{};
    uint8_t last_conf = 0;
    bool last_valid = false;
    int64_t last_det_ms = 0;
    int frame_w = source_config.width > 0 ? source_config.width : 1920;
    int frame_h = source_config.height > 0 ? source_config.height : 1080;
    const int64_t img_period_us = static_cast<int64_t>(1000000.0 / g_rt.frame_hz);
    int64_t next_img_us = nowSteadyUs();

    while (!stop_flag.load()) {
        YoloFrameResult result;
        if (result_queue.tryPopLatest(result)) {
            results = std::move(result.detections);
            if (!result.vis.empty()) {
                frame_w = result.vis.cols;   // 以实际推理分辨率为准
                frame_h = result.vis.rows;
            }

            // 多目标时取置信度最高的一个作为上报目标
            const DetectionResult* best = nullptr;
            for (const auto& det : results) {
                if (best == nullptr || det.confidence > best->confidence) {
                    best = &det;
                }
            }
            if (best != nullptr) {
                last_box = toComBox(*best, frame_w, frame_h);
                const float pct = best->confidence * 100.0f;
                last_conf = static_cast<uint8_t>(
                    std::min(100.0f, std::max(0.0f, pct)));   // 向零截断，与 ref_frames 一致
                last_valid = true;
            } else {
                last_valid = false;
            }
            last_det_ms = nowSteadyMs();

            if (!no_show && !result.vis.empty()) {
                cv::imshow("RKNN YOLO Detector", result.vis);
            }
        }

        // ---- 0x03 图像帧：固定 13.8Hz 节拍，发「当前最新目标」----
        const int64_t now_us = nowSteadyUs();
        if (now_us >= next_img_us) {
            const int64_t since_frame = nowSteadyMs() - g_last_frame_ms.load();
            const bool video_ok = g_have_frame.load() && since_frame < kVideoValidMs;

            if (g_serial_fd >= 0 && video_ok) {
                // 检测结果过期就别再喂旧坐标，改发 valid=0
                const bool fresh =
                    last_valid && (nowSteadyMs() - last_det_ms <= g_rt.target_stale_ms) &&
                    (frame_w > 0) && (frame_h > 0);

                uint8_t img_frame[COM_FRAME_LEN];
                com_pack_image(img_frame, nowMs(),
                               fresh ? uint8_t{1} : uint8_t{0},
                               fresh ? last_conf : uint8_t{0},
                               fresh ? &last_box : nullptr);

                {
                    std::lock_guard<std::mutex> lock(g_wr_mutex);
                    (void)write_all(g_serial_fd, img_frame, COM_FRAME_LEN);
                }

                if (fresh) {
                    g_status.fetch_or(COM_ST_TARGET_PRESENT);
                } else {
                    g_status.fetch_and(static_cast<uint8_t>(~COM_ST_TARGET_PRESENT));
                }
            } else if (g_serial_fd >= 0) {
                // 视频已失效：目标坐标必然过期，立刻清 bit3，不必等看门狗 5 秒
                g_status.fetch_and(static_cast<uint8_t>(~COM_ST_TARGET_PRESENT));
            }

            // 节拍推进放在判定之外：断流期间也要走时基，恢复后不会连发补帧
            next_img_us += img_period_us;
            if (next_img_us < now_us) {
                next_img_us = now_us + img_period_us;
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
    // 心跳线程必须在本线程之前停下：它还在写同一个 fd，
    // 先 closeSerial 会出现「关掉 fd 后仍有写入」的竞争
    if (heartbeat_thread.joinable()) {
        heartbeat_thread.join();
    }
    // 航迹线程也是串口写者，同样要在 closeSerial 之前收尾
    if (waypoint_thread.joinable()) {
        waypoint_thread.join();
    }

    closeSerial();
    std::cout << "[HB] 累计发送心跳 " << g_hb_sent.load() << " 帧" << std::endl;
    std::cout << "[WP] 累计发送航迹 " << g_wp_sent.load() << " 帧" << std::endl;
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

// 运行参数（frame_hz 等）的数值解析：格式不对就判失败，不做静默兜底。
// 用 strtod 而不是 std::stod —— stod 抛异常会直接把进程 terminate 掉，
// 配置文件里多敲一个字符就变成「启动即崩」，排查成本太高。
bool parseConfigNumber(const std::string& key, const std::string& value, double& out) {
    const char* begin = value.c_str();
    char* end = nullptr;
    errno = 0;
    const double parsed = std::strtod(begin, &end);
    if (end == begin || *end != '\0' || errno == ERANGE) {
        std::cerr << "配置项 " << key << " 的值不是有效数字：" << value << std::endl;
        return false;
    }
    out = parsed;
    return true;
}

bool parseConfigInt64(const std::string& key, const std::string& value,
                      double min_value, double max_value, int64_t& out) {
    double parsed = 0.0;
    if (!parseConfigNumber(key, value, parsed)) return false;
    // 先按 double 判范围再转 int64，避免超范围值直接转换是未定义行为
    if (parsed < min_value || parsed > max_value) {
        std::cerr << "配置项 " << key << " 超出允许范围 " << min_value << "~"
                  << max_value << "：" << value << std::endl;
        return false;
    }
    if (parsed != static_cast<double>(static_cast<int64_t>(parsed))) {
        std::cerr << "配置项 " << key << " 必须是整数：" << value << std::endl;
        return false;
    }
    out = static_cast<int64_t>(parsed);
    return true;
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
        } else if (key == "frame_hz") {
            double v = 0.0;
            if (!parseConfigNumber(key, value, v)) return false;
            if (v < 1.0 || v > 120.0) {
                std::cerr << "配置项 frame_hz 超出允许范围 1.0~120.0：" << value << std::endl;
                return false;
            }
            g_rt.frame_hz = v;
        } else if (key == "target_stale_ms") {
            if (!parseConfigInt64(key, value, 1.0, 60000.0, g_rt.target_stale_ms)) return false;
        } else if (key == "stream_exit_ms") {
            // 0 有明确语义：永不因断流退出，交给外部守护策略处理
            if (!parseConfigInt64(key, value, 0.0, 86400000.0, g_rt.stream_exit_ms)) return false;
        } else if (key == "wp_udp_port") {
            int64_t port = g_rt.wp_udp_port;
            if (!parseConfigInt64(key, value, 1.0, 65535.0, port)) return false;
            g_rt.wp_udp_port = static_cast<uint16_t>(port);
        } else if (key == "wp_repeat_ms") {
            // v1.2 起废弃：航迹改成纯事件触发（首次装订 + 内容变化各发 1 帧），
            // 不再有「内容未变也每 N 秒重发」的窗口。保留分支只为兼容板上
            // 已有的 detector_config.txt —— 否则会命中「未知配置项」直接启动失败。
            std::cerr << "[CONFIG] wp_repeat_ms 已废弃（航迹改为事件触发，不重发），忽略该项"
                      << std::endl;
        } else if (key == "serial_interval") {
            // v1.1 起废弃：帧按固定节拍发送，不再有「字符间隔」概念。
            // 保留分支只为兼容板上可能残留的旧配置副本 —— 否则会命中
            // 下面的「未知配置项」分支直接启动失败。
            std::cerr << "[CONFIG] serial_interval 已废弃，忽略该项" << std::endl;
        } else if (key == "stream_timeout_sec") {
            // 判定断流的阈值，与 stream_exit_ms（决定是否退进程）是两件事：
            // 默认 5 秒断流、60 秒才退出，中间飞控看到的是「心跳在、bit2=0」
            if (!parseConfigInt64(key, value, 1.0, 60000.0, g_rt.stream_timeout_sec)) return false;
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

void printRunConfig(const ModelConfig& model_config,
                    const OpenCvFrameSourceConfig& source_config,
                    bool no_show) {
    std::cout << "[YOLO] 运行配置 model=" << model_config.model_path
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
    // 下面 4 个量此刻只做统计、未进调试输出，但接口要保留给后续打印用，
    // 显式标注已使用，避免 -Wunused-parameter 每轮编译刷 4 行噪音。
    (void)infer_ms;
    (void)capture_ms;
    (void)input_drops;
    (void)result_drops;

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
    // 视频源可能比检测器晚就绪：中转终端拉流、相机节点枚举都要几秒。
    // 这里绝不能一失败就退出——退出会连带停掉心跳，飞控直接判定视觉端离线，
    // 而实际只是「视频还没来」。每 2 秒重试一次，直到源就绪或被要求退出。
    int open_fails = 0;
    while (!stop_flag.load()) {
        if (source.open(source_config)) {
            break;
        }
        ++open_fails;
        if (open_fails == 1 || open_fails % 15 == 0) {
            std::cerr << "[CAPTURE] 视频源打开失败，每 2 秒重试（第 " << open_fails
                      << " 次）；心跳与串口保持在线" << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    if (stop_flag.load()) {
        input_queue.notifyAll();
        return;
    }
    std::cout << "[CAPTURE] 视频源已就绪：" << source_config.video_source << std::endl;

    // 指定 FPS 时进行帧间节流（视频文件场景）
    const double target_fps = source_config.fps;
    auto next_frame_time = std::chrono::steady_clock::now();

    uint64_t frame_id = 0;
    int64_t last_empty_log_ms = 0;   // 空帧日志节流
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
            // 断流时 GStreamer 会持续返回空帧。这里不能退出：一旦退出，
            // 心跳线程也会跟着停，飞控就分不清「视觉端死了」和「只是没视频」。
            // 统一交给看门狗判定，连续无帧超过 stream_exit_ms 才真正退出进程。
            const int64_t now = nowSteadyMs();
            if (now - last_empty_log_ms >= 5000) {
                last_empty_log_ms = now;
                std::cerr << "[CAPTURE] 读到空帧，等待视频流恢复…" << std::endl;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        g_last_frame_ms.store(nowSteadyMs());   // 成功取帧才刷新
        g_have_frame.store(true);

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

// 完整写入 n 字节。
// fd 是 O_NONBLOCK，发送缓冲区满时 write 返回 EAGAIN，必须等可写后重试；
// 否则会只写进半帧，飞控侧整帧校验必然失败。
bool write_all(int fd, const uint8_t* data, size_t n) {
    size_t off = 0;
    while (off < n) {
        const ssize_t w = ::write(fd, data + off, n - off);
        if (w > 0) {
            off += static_cast<size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, 100) <= 0) {
                return false;   // 100ms 仍写不进去，放弃本帧
            }
            continue;
        }
        return false;
    }
    return true;
}

// 检测框坐标系转换。
// 图像坐标原点在左上角、y 向下；协议要求原点在画面中心、x 右为正、y 下为正。
// 注意 y 这里**不做翻转**——与 printYoloDebugFrame 里给人看的「上为正」相反，
// 别把那段代码的 cy_origin - img_cy 照搬过来。
com_box toComBox(const DetectionResult& det, int frame_w, int frame_h) {
    const double cx = frame_w / 2.0;
    const double cy = frame_h / 2.0;
    const double left   = det.bbox.x;
    const double top    = det.bbox.y;
    const double right  = det.bbox.x + det.bbox.width;
    const double bottom = det.bbox.y + det.bbox.height;

    const auto x_of = [cx](double v) { return static_cast<int16_t>(std::lround(v - cx)); };
    const auto y_of = [cy](double v) { return static_cast<int16_t>(std::lround(v - cy)); };

    com_box box;
    box.tl.x = x_of(left);   box.tl.y = y_of(top);
    box.tr.x = x_of(right);  box.tr.y = y_of(top);
    box.br.x = x_of(right);  box.br.y = y_of(bottom);
    box.bl.x = x_of(left);   box.bl.y = y_of(bottom);
    return box;
}

// 心跳线程：按 200ms 周期把 0x01 帧送上串口，但它是「空闲填充」，不是硬定时。
// 三类帧的优先级：0x02 航迹（事件，插入）> 0x03 目标框（有目标时 13.8Hz 独占）> 0x01 心跳。
// 所以只在「没有目标」时才发心跳；一旦 0x03 送出 valid=1，心跳让位，
// 串口上同一时刻只有一种有信息量的帧，互不挤占。
// status 每轮重新算，所以飞控看到的位始终反映「此刻」的视觉端状态，
// 而不是某个线程上一次写进去的陈旧值。
void heartbeatLoop(std::atomic<bool>& stop_flag) {
    uint8_t frame[COM_FRAME_LEN];
    uint16_t seq = 0;
    bool hb_muted = false;   // true = 目标框接管中，心跳暂停（只改发送，不改时基）
    int64_t next = nowSteadyMs();
    int64_t next_attr_check = nowSteadyMs() + kSerialCheckMs;

    while (!stop_flag.load()) {
        // 串口属性巡检：termios 是设备级共享的，别的进程改坏帧格式之后，
        // 本进程照旧往 TX 写，对端却整段校验失败，且日志里看不到任何异常。
        // 这里自己发现并拉回，最坏情况数据中断一个巡检周期。
        if (g_serial_fd >= 0 && nowSteadyMs() >= next_attr_check) {
            verifySerialAttributes();
            next_attr_check = nowSteadyMs() + kSerialCheckMs;
        }

        // bit0 ALIVE：能执行到这里就说明进程活着，无条件置位
        g_status.fetch_or(COM_ST_VISION_ALIVE);

        // bit2 VIDEO_VALID：真的收到过帧，且最近一帧距今不到 500ms。
        // 用 fetch_or / fetch_and 而不是 load+store 整体回写，
        // 否则会把其它线程刚置上的 bit1（航迹）/ bit3（目标）冲掉。
        const int64_t last = g_last_frame_ms.load();
        if (g_have_frame.load() && last > 0 && nowSteadyMs() - last < kVideoValidMs) {
            g_status.fetch_or(COM_ST_VIDEO_VALID);
        } else {
            g_status.fetch_and(static_cast<uint8_t>(~COM_ST_VIDEO_VALID));
        }
        const uint8_t st = g_status.load();

        // 目标框接管判定：直接复用 bit3（它就是 0x03 里 valid=1 的那一拍置上的位），
        // 不另设「置信度更高」的第二套门限，避免两处判据各说各话。
        // 暂停期间仍然走时基（见函数末尾），所以恢复时不会补发、也不会打乱 5Hz 节奏。
        // seq 只在真正发送时自增，因此暂停再恢复后 seq 对飞控是连续的，
        // 不会被误判成「中间丢了 N 帧心跳」。
        if ((st & COM_ST_TARGET_PRESENT) != 0) {
            if (!hb_muted) {
                hb_muted = true;
                std::cout << "[HB] 目标框已接管，暂停心跳（串口仅 0x03）" << std::endl;
            }
        } else {
            if (hb_muted) {
                hb_muted = false;
                std::cout << "[HB] 目标丢失，恢复心跳 " << (1000 / COM_HB_PERIOD_MS)
                          << "Hz" << std::endl;
            }

            com_pack_heartbeat(frame, nowMs(), st, seq++);

            if (g_serial_fd >= 0) {
                std::lock_guard<std::mutex> lock(g_wr_mutex);
                // 写失败不重试：心跳可丢弃，下一轮 200ms 后自然补上
                (void)write_all(g_serial_fd, frame, COM_FRAME_LEN);
            }
            ++g_hb_sent;
        }

        // next 的单位是毫秒，直接加周期即可。
        // 不要写成 COM_HB_PERIOD_MS * 1000 —— 那是 tx_test.c 里微秒变量的写法，
        // 照搬过来会变成 200 秒发一帧。
        next += static_cast<int64_t>(COM_HB_PERIOD_MS);
        if (next < nowSteadyMs()) {
            next = nowSteadyMs() + static_cast<int64_t>(COM_HB_PERIOD_MS);
        }
        std::this_thread::sleep_until(
            std::chrono::steady_clock::time_point(
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::milliseconds(next))));
    }
}

// 事件触发时写 COM_WP_BURST 帧 0x02（=1）：整段持锁写，保证中间不插入图像帧。
// 只在「首次装订」与「航迹内容变化」两种事件下调用，不做周期重发、不做补发。
void sendWaypointBurst(uint16_t speed_cms, const com_vec3f* wp, int n_wp) {
    if (g_serial_fd < 0) {
        return;
    }
    uint8_t frame[COM_FRAME_LEN];
    com_pack_waypoints(frame, nowMs(), speed_cms, wp, n_wp);
    {
        std::lock_guard<std::mutex> lock(g_wr_mutex);
        for (int i = 0; i < COM_WP_BURST; ++i) {
            (void)write_all(g_serial_fd, frame, COM_FRAME_LEN);
        }
    }
    // 只有真正写出去了才算装订成功
    g_status.fetch_or(COM_ST_WAYPOINT_LOADED);
    g_wp_sent.fetch_add(COM_WP_BURST);
}

// 航迹发出的唯一出口：发送、打日志两件事绑死在一起，避免以后再加一条发送路径时
// 措辞与统计分叉。reason 用两个固定字面量，「首次装订」= 起飞装订那一次，
// 「航迹更新」= 内容变化那一次，现场 grep 这两个词就能数清到底发了几次。
// 点数进日志：现场只看 n= 就能判断总控机实际发了几段，不必抓包。
void emitWaypoint(const char* reason, const char* trigger, uint16_t speed_cms,
                  const com_vec3f* wp, int n_wp) {
    sendWaypointBurst(speed_cms, wp, n_wp);
    std::cout << "[WP] t=" << (nowMs() / 1000.0) << "s " << reason
              << "，发送 " << COM_WP_BURST << " 帧（n=" << n_wp << "/" << COM_WP_MAX
              << "）| speed=" << speed_cms
              << " cm/s | wp0=(" << wp[0].x << "," << wp[0].y << "," << wp[0].z
              << ") wp" << (n_wp - 1) << "=(" << wp[n_wp - 1].x << ","
              << wp[n_wp - 1].y << "," << wp[n_wp - 1].z
              << ") | trigger=" << trigger << std::endl;
}

void waypointLoop(std::atomic<bool>& stop_flag) {
    const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::cerr << "[WP] 创建 UDP socket 失败：" << std::strerror(errno) << std::endl;
        return;
    }
    int reuse = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(g_rt.wp_udp_port);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        // 端口被占绝不能影响心跳与图像帧，线程自行退出即可
        std::cerr << "[WP] 绑定 UDP " << g_rt.wp_udp_port << " 失败：" << std::strerror(errno)
                  << "；航迹功能不可用（心跳与图像帧不受影响）" << std::endl;
        ::close(sock);
        return;
    }
    std::cout << "[WP] 航迹接收已就绪：udp://0.0.0.0:" << g_rt.wp_udp_port
              << "（首次收到装订一次、内容变化再发一次，其余情况不发送）" << std::endl;

    uint64_t last_hash = 0;
    bool have_hash = false;
    int odd_type_pkts = 0;   // 非航迹报文才节流：第 1、21、41… 条打印

    while (!stop_flag.load()) {
        pollfd pfd{};
        pfd.fd = sock;
        pfd.events = POLLIN;
        // 200ms 一跳：只用来及时收报文，不再有重发窗口需要对齐
        const int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (pr > 0 && (pfd.revents & POLLIN)) {
            uint8_t rx[kWpRxMax];
            const ssize_t n = ::recv(sock, rx, sizeof(rx), 0);
            if (n > 5) {
                const uint8_t type = rx[0];
                // 小端解析，不依赖主机字节序
                const uint32_t len = static_cast<uint32_t>(rx[1]) |
                                     (static_cast<uint32_t>(rx[2]) << 8) |
                                     (static_cast<uint32_t>(rx[3]) << 16) |
                                     (static_cast<uint32_t>(rx[4]) << 24);
                const size_t avail = static_cast<size_t>(n) - 5;

                if (type != kWpUdpType) {
                    // 端口上可能被别的程序扫到，这类报文只节流不刷屏
                    if (++odd_type_pkts % 20 == 1) {
                        std::cerr << "[WP] 忽略非航迹报文 type=0x" << std::hex
                                  << static_cast<int>(type) << std::dec << std::endl;
                    }
                } else if (len == 0 || len > avail || 5 + len >= kWpRxMax) {
                    // 长度不符、解析失败、点数不符都是人工触发的偶发事件，
                    // 必须每条都打印，否则连续两种错误时后一种会被静默吞掉
                    std::cerr << "[WP] 报文长度不符：声明 " << len << " 实际 " << avail
                              << "，丢弃" << std::endl;
                } else {
                    rx[5 + len] = '\0';
                    jl_waypoints jw;
                    char err[128];
                    if (jl_parse_waypoints(reinterpret_cast<const char*>(&rx[5]), &jw,
                                           err, sizeof(err)) != 0) {
                        std::cerr << "[WP] JSON 解析失败：" << err
                                  << "（保留上一份航迹）" << std::endl;
                    } else if (jw.n_wp < 1 || jw.n_wp > COM_WP_MAX) {
                        // 不截断也不补点：点数越界说明总控机与协议不一致，
                        // 静默裁剪会让飞控执行一条和指令不同的航线
                        std::cerr << "[WP] 航迹点数 " << jw.n_wp << " 超出 1.."
                                  << COM_WP_MAX << "，拒绝本次（保留上一份航迹）"
                                  << std::endl;
                    } else {
                        double sp = jw.has_speed ? jw.speed : 2.0;
                        if (sp < 0.0) {
                            sp = 0.0;
                        }
                        // JSON 的 speed 按 m/s 解释，协议里是 cm/s
                        const uint16_t sc = static_cast<uint16_t>(sp * 100.0 + 0.5);

                        com_vec3f tmp[COM_WP_MAX] = {};
                        for (int i = 0; i < jw.n_wp; ++i) {
                            tmp[i].x = static_cast<float>(jw.wp[i][0]);
                            tmp[i].y = static_cast<float>(jw.wp[i][1]);
                            tmp[i].z = static_cast<float>(jw.wp[i][2]);
                        }

                        // 哈希只覆盖真正参与编码的字节（speed + n_pts + 12×n 点），
                        // ts 传 0 不参与。范围必须随点数收放：按整段 payload 哈希
                        // 时补 0 区会掩盖「点数变了但点数区恰好相同」的差异。
                        uint8_t probe[COM_FRAME_LEN];
                        com_pack_waypoints(probe, 0, sc, tmp, jw.n_wp);
                        const size_t hlen = (COM_WP_OFF_POINTS - COM_WP_OFF_SPEED) +
                                            static_cast<size_t>(jw.n_wp) * COM_WP_BYTES;
                        const uint64_t h = fnv1a64(&probe[COM_WP_OFF_SPEED], hlen);

                        // 首次收到 = 起飞装订（总控机在起飞前才下发第一份航迹）；
                        // 之后只有内容变化才发。相同内容一律不占用串口，
                        // 既不发第二遍，也不因「到期」而重发。
                        const bool first_time = !have_hash;
                        if (!first_time && h == last_hash) {
                            continue;
                        }

                        last_hash = h;
                        have_hash = true;

                        emitWaypoint(first_time ? "首次装订" : "航迹更新",
                                     "rx", sc, tmp, jw.n_wp);
                    }
                }
            }
        }

    }

    ::close(sock);
}

// 单实例锁。两个检测器同时写 ttyS9，飞控收到的是两路交错的帧，现象是
// 「校验随机失败」，没有这条日志几乎归因不到。用 flock 而不是 TIOCEXCL：
// TIOCEXCL 会连带挡住只读的 serial_capture.py，诊断时反而碍事；同一个
// 二进制的重复启动已被 flock 拦住，这才是真正要防的场景。
bool acquireInstanceLock() {
    const char* path = "/tmp/rknn_yolo_detector.lock";
    const int fd = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        // 锁文件不可用不该阻断生产启动，退化成「无保护」并明确告知
        std::cerr << "[LOCK] 无法打开锁文件 " << path << "：" << std::strerror(errno)
                  << "；本次跳过单实例检查" << std::endl;
        return true;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        char buf[32] = {0};
        const ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
        std::string owner;
        if (n > 0) owner = trim(std::string(buf, static_cast<size_t>(n)));
        std::cerr << "[LOCK] 已有实例在运行";
        if (!owner.empty()) std::cerr << "（pid=" << owner << "）";
        std::cerr << "，本实例退出：两个实例同写 " << g_serial_port
                  << " 会让飞控收到交错数据。先 pkill -f rknn_yolo_detector 再启动。"
                  << std::endl;
        ::close(fd);
        return false;
    }
    // 记下自己的 pid，第二次启动时能直接告诉你是谁占着锁
    char pid[32];
    const int len = std::snprintf(pid, sizeof(pid), "%d\n", static_cast<int>(::getpid()));
    if (len > 0 && ::ftruncate(fd, 0) == 0) {
        // 写 pid 只影响「下一个实例能否看到占用者是谁」，失败不影响互斥本身
        if (::pwrite(fd, pid, static_cast<size_t>(len), 0) != static_cast<ssize_t>(len)) {
            std::cerr << "[LOCK] 写入 pid 失败（不影响加锁）：" << std::strerror(errno)
                      << std::endl;
        }
    }
    g_lock_fd = fd;   // 持有到进程结束，flock 由内核在退出时自动释放
    return true;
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

// 反向映射只用于日志，没覆盖到的速度返回 -1 而不是猜一个值
int constantToBaud(speed_t speed) {
    switch (speed) {
        case B9600:   return 9600;
        case B19200:  return 19200;
        case B38400:  return 38400;
        case B57600:  return 57600;
        case B115200: return 115200;
        case B230400: return 230400;
        case B460800: return 460800;
        case B921600: return 921600;
        default:      return -1;
    }
}

// 把 c_cflag 的 CSIZE 两位翻译成 stty 的写法，日志里能和 `stty -a` 直接对上。
// CSIZE 全清就是 CS5（编码值 0），这正是「清位后忘记置回 CS8」的典型结果。
const char* csizeName(tcflag_t cflag) {
    switch (cflag & CSIZE) {
        case CS5: return "cs5";
        case CS6: return "cs6";
        case CS7: return "cs7";
        case CS8: return "cs8";
        default:  return "cs?";
    }
}

void verifySerialAttributes() {
    if (g_serial_fd < 0 || !g_serial_expected_valid) {
        return;
    }
    struct termios cur {};
    if (tcgetattr(g_serial_fd, &cur) != 0) {
        // 端口被关掉或设备消失，写路径自己会发现问题，这里不重复报错
        return;
    }

    const tcflag_t want_c = g_serial_expected.c_cflag;
    const tcflag_t got_c  = cur.c_cflag;
    const bool csize_bad  = (got_c & CSIZE) != (want_c & CSIZE);
    const bool framing_bad = (got_c & (PARENB | CSTOPB)) != (want_c & (PARENB | CSTOPB));
    const bool flow_bad   = (got_c & CRTSCTS) != (want_c & CRTSCTS);
    const bool opost_bad  = (cur.c_oflag & OPOST) != (g_serial_expected.c_oflag & OPOST);
    const speed_t want_speed = cfgetospeed(&g_serial_expected);
    const speed_t got_speed  = cfgetospeed(&cur);
    const bool speed_bad  = want_speed != got_speed;

    if (!csize_bad && !framing_bad && !flow_bad && !opost_bad && !speed_bad) {
        return;
    }

    // 逐项列出差异，避免只说「属性不对」还要人再跑一次 stty 才知道哪不对
    std::cerr << "[SERIAL] 检测到端口属性被外部修改：";
    bool first = true;
    if (csize_bad) {
        std::cerr << "字符长度 " << csizeName(got_c) << "（应为 " << csizeName(want_c) << "）";
        first = false;
    }
    if (framing_bad) {
        std::cerr << (first ? "" : "，") << "校验/停止位被改动";
        first = false;
    }
    if (flow_bad) {
        std::cerr << (first ? "" : "，") << "硬件流控被改动";
        first = false;
    }
    if (opost_bad) {
        std::cerr << (first ? "" : "，") << "输出处理 OPOST 被"
                  << ((cur.c_oflag & OPOST) ? "打开" : "关闭");
        first = false;
    }
    if (speed_bad) {
        std::cerr << (first ? "" : "，") << "波特率 " << constantToBaud(got_speed)
                  << "（应为 " << constantToBaud(want_speed) << "）";
        first = false;
    }
    std::cerr << "；已恢复为 " << csizeName(want_c) << " @ " << constantToBaud(want_speed)
              << "bps。异常期间发出的帧对端会全部校验失败，请检查谁动过这个 tty。"
              << std::endl;

    // TCSANOW 不冲洗输出队列：已在移位中的字节照旧发完，只有后续字符按新属性编码
    std::lock_guard<std::mutex> lock(g_wr_mutex);
    if (tcsetattr(g_serial_fd, TCSANOW, &g_serial_expected) != 0) {
        std::cerr << "[SERIAL][FATAL] 恢复串口属性失败：" << strerror(errno)
                  << "；后续帧可能仍然不可用，建议重启进程" << std::endl;
        return;
    }
    std::cout << "[SERIAL] 端口属性已恢复：" << g_serial_port << " @" << g_serial_baud
              << "bps 8N1" << std::endl;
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

    // 记为自愈基准：之后任何外部进程改动了帧格式，心跳线程都会比对出来并还原
    g_serial_expected = tty;
    g_serial_expected_valid = true;

    tcflush(fd, TCOFLUSH);
    std::cout << "[SERIAL] 串口打开成功：" << port
              << " @ " << baud << "bps" << std::endl;
    return fd;
}

void closeSerial() {
    if (g_serial_fd >= 0) {
        tcdrain(g_serial_fd);   // 等最后一帧移位完成再关，避免尾部被截断
        ::close(g_serial_fd);
        g_serial_fd = -1;
        std::cout << "[SERIAL] 串口已关闭" << std::endl;
    }
}

}  // 匿名命名空间
