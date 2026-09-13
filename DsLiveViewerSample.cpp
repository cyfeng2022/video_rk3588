firefly@firefly:~/dvsense/DvsenseLiveViewerSample/build$ cat ../DsLiveViewerSample.cpp
/*
 * 版权所有 (c) 2024 Dvsense
 *
 * 本软件及其相关文档文件（以下简称“软件”）的所有权利均归 Dvsense 所有。
 * 未经 Dvsense 明确书面许可，任何人不得以任何形式使用、复制、修改、合并、发布、分发、转授权及/或销售本软件的副本。
 *
 * 本软件按“现状”提供，不附带任何形式的明示或暗示保证，包括但不限于适销性、适合特定目的和不侵权的保证。在任何情况下，Dvsense 均不对任何索赔、损害或其他责任负责，无论是合同行为、侵权行为还是其他行为，均与软件或使用软件有关。
 */

/*
 * Copyright (c) 2024 Dvsense
 *
 * All rights to this software and associated documentation files (hereinafter referred to as "the Software") are owned by Dvsense.
 * No one may use, reproduce, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software in any form without explicit written permission from Dvsense.
 *
 * The Software is provided "as is," without warranty of any kind, express or implied, including but not limited to the warranties of merchantability, fitness for a particular purpose, and non-infringement. In no event shall Dvsense be liable for any claim, damages, or other liability, whether in an action of contract, tort, or otherwise, arising from, out of, or in connection with the Software or the use or other dealings in the Software.
 */

#include <thread>
#include <opencv2/opencv.hpp>
#include "DvsenseDriver/camera/DvsCameraManager.hpp"
#include "DvsenseBase/logging/logger.hh"
#include "DvsenseBase/Utils/Json/nlohmann/json.hpp"
#include <fstream>
class EventAnalyzer {
public:
    cv::Mat img, img_swap;
    std::mutex m;

    // Gray
    cv::Vec3b color_bg = cv::Vec3b(0x70, 0x70, 0x70);
    cv::Vec3b color_on = cv::Vec3b(0xff, 0xff, 0xff);
    cv::Vec3b color_off = cv::Vec3b(0x00, 0x00, 0x00);

    void setup_display(const int width, const int height) {
        img = cv::Mat(height, width, CV_8UC3);
        img_swap = cv::Mat(height, width, CV_8UC3);
        img.setTo(color_bg);
    }

    // Called from main Thread
        void get_display_frame(cv::Mat& display) {
                // Swap images
        {
            std::unique_lock<std::mutex> lock(m);
            std::swap(img, img_swap);
            img.setTo(color_bg);
        }
        img_swap.copyTo(display);
    }

    // Called from decoding Thread
        void process_events(const dvsense::Event2D* begin, const dvsense::Event2D* end) {
        std::unique_lock<std::mutex> lock(m);
        static uint64_t last_time = 0;
                for (auto it = begin; it != end; ++it)
                {
                        if (it->x >= 1280 || it->y >= 720)
                        {
                continue;
            }
            img.at<cv::Vec3b>(it->y, it->x) = (it->polarity) ? color_on : color_off;
                        // if (it->timestamp - last_time > 1000)
                        // {
                        //      LOG_WARN("Time lose diff: %d cur ts:%llu, last ts: %llu", it->timestamp - last_time, it->timestamp, last_time);
                        // }
            last_time = it->timestamp;
        }
    }
};

int main(int argc, char* argv[]) {
        // LOGGER.setLogLevel(dvsense::LogLevelType::FATAL);
        // ----------------- Program description -----------------

        const std::string short_program_desc(
                "Simple viewer to stream events from device, using the SDK driver API.\n");
    std::string long_program_desc(short_program_desc +
                                  "Press 'q' or Escape key to leave the program.\n"
                "Press 'Space' key to start/stop recording events to a raw file.\n");

    if (argc > 1 && (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help")) {
        std::cout << "Usage: " << argv[0] << " [output_file_path]" << std::endl;
        std::cout << "Default output file path: ./default_file_name.raw" << std::endl << std::endl;
        std::cout << long_program_desc << std::endl;
        return 0;
    }

    std::string out_file_path = "./default_file_name.raw";
        if (argc == 2 && std::string(argv[1]) != "-h" && std::string(argv[1]) != "--help")
        {
        out_file_path = argv[1];
        }
        else
        {
        std::cout << "The current file path is not entered, "
                        << "and the default file name is used to save the file. "
                        << "If you need to set the file name,"
                        << "use the input parameters to set it." << std::endl << std::endl;
    }

    std::cout << long_program_desc << std::endl;

        // ----------------- Camera initialization -----------------
    dvsense::DvsCameraManager cameraManager;
    dvsense::CameraDevice camera;

        const int fps = 25; // event-based cameras do not have a frame rate, but we need one for visualization
        const int wait_time = static_cast<int>(std::round(1.f / fps * 1000)); // how much we should wait between two frames
        cv::Mat display;                                                      // frame where events will be accumulated
    const std::string window_name = "DVSense Camera Viewer";
    cv::namedWindow(window_name, cv::WINDOW_GUI_EXPANDED);
    dvsense::DsStatisticInfo statistic_info;
    EventAnalyzer event_analyzer;
    bool is_recording = false;
    bool stop_application = false;
    bool is_streaming = false;
    bool roi_enabled = false;

    do {
                if (!camera || !camera->isConnected())
                {
                        // If the camera is not connected, reconnect it.
            const std::vector<dvsense::CameraDescription> camera_descs = cameraManager.getCameraDescs();
                        // Print all cameras found
                        for (auto& cameraDesc : camera_descs) {
                LOG_INFO("Camera found: %s : %s", cameraDesc.manufacturer.c_str(), cameraDesc.serial.c_str());
            }
                        if (camera_descs.size() > 0)
                        {
                                // Open the first camera found
                camera = cameraManager.openCamera(camera_descs[0].serial);
                                if (camera)
                                {
                    LOG_INFO("Camera open success.");

                    event_analyzer.setup_display(camera->getWidth(), camera->getHeight());

                                        // Start a thread to get events from the camera
                    camera->setBatchEventsNum(10000);
                                        camera->addEventsStreamHandleCallback([&event_analyzer](const dvsense::Event2D* begin, const dvsense::Event2D* end) {
                        event_analyzer.process_events(begin, end);
                    });
                    camera->addTriggerInCallback([](const dvsense::EventTriggerIn trigger) {
                        LOG_INFO("Trigger info: id: %d, p: %d, time: %d", trigger.id, trigger.polarity, trigger.timestamp);
                    });
                    cv::resizeWindow(window_name, camera->getWidth(), camera->getHeight());
                                        camera->setStatisticInfoCallback([&statistic_info](const dvsense::DsStatisticInfo info)
                                                                                                         { statistic_info = info; });
                                        // camera->setFileCacheTime(5);
                                        // std::shared_ptr<dvsense::CameraTool> bias = camera->getTool(dvsense::ToolType::TOOL_BIAS);
                                        // bias->setParam("bias_diff_on", 30);
                                        // bias->setParam("bias_diff_off", 30);
                                        // camera->exportCameraConfigParams("./dvs_config.json");
                                        // camera->loadCameraConfigParams("./dvs_config.json");
                    camera->start();
                    is_streaming = true;
                }
                        }
                        else
                        {
                LOG_INFO("Watting camera connect...");
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            }
        }
        event_analyzer.get_display_frame(display);
        if (!display.empty()) {
            cv::putText(display, std::to_string(statistic_info.bandwidth_byte / 1024.0 / 1024.0) + " MB/s",
                        cv::Point(10, 15), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 0), 1);
            cv::putText(display, std::to_string(statistic_info.events_count / 1000000.0) + " MEv/s",
                        cv::Point(10, 30), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 0), 1);
            cv::imshow(window_name, display);
        }

                // If user presses `q` key, exit loop and stop application
                int key = cv::waitKey(wait_time);
                if ((key & 0xff) == 'q' || (key & 0xff) == 27) {
                        stop_application = true;
                        std::cout << "q pressed, exiting." << std::endl;
                        if(camera && camera->isConnected())
                        {
                                camera->stop();
                        }
                }
                else if (((key & 0xff) == ' '))
                {
                        if (is_recording)
                        {
                is_recording = false;
                camera->stopRecording();
                std::cout << "stop save raw file: " << out_file_path << std::endl;
                        }
                        else
                        {
                is_recording = true;
                                if (camera->startRecording(out_file_path) == 0)
                                {
                    std::cout << "start save raw file: " << out_file_path << std::endl;
                }
            }
        } else if ((key & 0xff) == 's') {
            if (camera) {
                try {
                    if (is_streaming) {
                        camera->stop();
                        is_streaming = false;
                        std::cout << "Streaming paused." << std::endl;
                    } else {
                        if (camera->start() == 0) {
                            is_streaming = true;
                            std::cout << "Streaming started." << std::endl;
                        } else {
                            std::cout << "Failed to start streaming." << std::endl;
                        }
                    }
                } catch (const std::exception &e) {
                    std::cout << "Streaming toggle failed: " << e.what() << std::endl;
                }
            }
        } else if ((key & 0xff) == 'r') {
            if (camera) {
                try {
                    auto roi_tool = camera->getTool(dvsense::ToolType::TOOL_ROI);
                    if (!roi_enabled) {
                        constexpr int roi_w = 100;
                        constexpr int roi_h = 100;
                        // ROI center fixed at (160,160) for Genx320
                        constexpr int x0 = 160 - roi_w / 2; // 110
                        constexpr int y0 = 160 - roi_h / 2; // 110
                        roi_tool->setParam("x", x0);
                        roi_tool->setParam("y", y0);
                        roi_tool->setParam("width", roi_w);
                        roi_tool->setParam("height", roi_h);
                        roi_tool->setParam("enable", true);
                        roi_enabled = true;
                        std::cout << "ROI enabled 100x100 centered at (160,160)." << std::endl;
                    } else {
                        // Restore full frame before disabling to ensure hardware goes back to global view.
                        int full_w = camera->getWidth();
                        int full_h = camera->getHeight();
                        roi_tool->setParam("x", 0);
                        roi_tool->setParam("y", 0);
                        roi_tool->setParam("width", full_w);
                        roi_tool->setParam("height", full_h);
                        roi_tool->setParam("enable", false);
                        roi_enabled = false;
                        std::cout << "ROI disabled; full frame restored." << std::endl;
                    }
                } catch (const std::exception &e) {
                    std::cout << "ROI toggle failed: " << e.what() << std::endl;
                }
            }
        }
    } while (!stop_application);

    return 0;
}
firefly@firefly:~/dvsense/DvsenseLiveViewerSample/build$
