#include <opencv2/highgui.hpp>
#include <opencv2/imgproc.hpp>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <sys/stat.h>

int main(int argc, char** argv) {
    std::string output_dir = "captured_images";
    if (argc > 1) output_dir = argv[1];
    mkdir(output_dir.c_str(), 0755);

    cv::VideoCapture cap("/dev/video59", cv::CAP_V4L2);
    cap.set(cv::CAP_PROP_FOURCC, cv::VideoWriter::fourcc('M','J','P','G'));
    cap.set(cv::CAP_PROP_FRAME_WIDTH, 1920);
    cap.set(cv::CAP_PROP_FRAME_HEIGHT, 1080);
    cap.set(cv::CAP_PROP_FPS, 30);

    if (!cap.isOpened()) {
        std::cerr << "无法打开摄像头 /dev/video59" << std::endl;
        return -1;
    }

    int actual_w = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_WIDTH));
    int actual_h = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_HEIGHT));
    double actual_fps = cap.get(cv::CAP_PROP_FPS);
    int fourcc = static_cast<int>(cap.get(cv::CAP_PROP_FOURCC));
    char fc[5] = {static_cast<char>(fourcc & 0xFF),
                  static_cast<char>((fourcc >> 8) & 0xFF),
                  static_cast<char>((fourcc >> 16) & 0xFF),
                  static_cast<char>((fourcc >> 24) & 0xFF), 0};

    std::cout << "采集程序已启动" << std::endl;
    std::cout << "实际分辨率: " << actual_w << "x" << actual_h
              << "  FPS: " << actual_fps
              << "  编码: " << fc << std::endl;
    std::cout << "操作方式（请用鼠标点击预览窗口后再按键）：" << std::endl;
    std::cout << "  按 空格 保存当前帧" << std::endl;
    std::cout << "  按 s    连续保存（每10帧保存1张）" << std::endl;
    std::cout << "  按 q 或 ESC 退出" << std::endl;

    int count = 0;
    bool auto_save = false;
    int frame_counter = 0;

    cv::namedWindow("Capture", cv::WINDOW_NORMAL);
    cv::resizeWindow("Capture", 960, 540);

    while (true) {
        cv::Mat frame;
        cap >> frame;
        if (frame.empty()) break;

        frame_counter++;

        cv::Mat vis = frame.clone();
        std::ostringstream info;
        info << "saved:" << count
             << " " << actual_w << "x" << actual_h
             << " " << (auto_save ? "AUTO" : "MANUAL");
        cv::putText(vis, info.str(), cv::Point(10, 30),
                    cv::FONT_HERSHEY_SIMPLEX, 0.8, cv::Scalar(0, 255, 0), 2);
        cv::imshow("Capture", vis);

        if (auto_save && frame_counter % 10 == 0) {
            std::ostringstream oss;
            oss << output_dir << "/car_" << std::setw(5) << std::setfill('0') << count << ".png";
            cv::imwrite(oss.str(), frame);
            std::cout << "已保存: " << oss.str() << std::endl;
            count++;
        }

        int key = cv::waitKey(1) & 0xFF;
        if (key == ' ') {
            std::ostringstream oss;
            oss << output_dir << "/car_" << std::setw(5) << std::setfill('0') << count << ".png";
            cv::imwrite(oss.str(), frame);
            std::cout << "已保存: " << oss.str() << std::endl;
            count++;
        } else if (key == 's') {
            auto_save = !auto_save;
            std::cout << "自动保存: " << (auto_save ? "开启" : "关闭") << std::endl;
        } else if (key == 'q' || key == 27) {
            break;
        }
    }

    cap.release();
    cv::destroyAllWindows();
    std::cout << "采集结束，共保存 " << count << " 张图片" << std::endl;
    return 0;
}
