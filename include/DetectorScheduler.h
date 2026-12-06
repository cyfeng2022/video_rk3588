/*
 * DetectorScheduler.h - 检测调度器
 *
 * 独立线程从 det_queue 取 DVS 帧 → 跑检测 → 滞回判定 → 更新 stream_active 门控。
 *
 * 滞回防抖:
 *   连续 min_hit_to_start 帧检测到目标 → 开启推流
 *   连续 min_miss_to_stop  帧无目标    → 关闭推流
 *   避免检测抖动导致推流频繁启停
 *
 * 门控联动(通过回调通知 Application):
 *   close→open: on_stream_start()  → Application 启动 V4L2 + ForceKeyFrame 两路
 *   open→close: on_stream_stop()   → Application 暂停 V4L2
 *
 * stream_active(std::atomic<bool>) 由 DvsCapture CaptureLoop 查询:
 *   true  → Push 帧到 cap_queue(推流)
 *   false → 跳过 Push(下游 idle)
 */
#ifndef VIDEO_PIPELINE_DETECTOR_SCHEDULER_H
#define VIDEO_PIPELINE_DETECTOR_SCHEDULER_H

#include "IDetector.h"
#include "common.h"
#include <atomic>
#include <thread>
#include <functional>
#include <memory>
#include <string>
#include <chrono>

// 检测模式
enum class DetMode {
    RKNN,         // NPU 推理检测(IDetector)
    EVENT_COUNT,  // DVS 事件量阈值检测(无模型,纯事件数判断)
};

class DetectorScheduler {
public:
    DetectorScheduler();
    ~DetectorScheduler();

    // 设置检测模式(默认 RKNN)
    void SetMode(DetMode mode) { mode_ = mode; }

    // 注入检测器(RKNN 模式必需,event_count 模式不需要)
    void SetDetector(std::unique_ptr<IDetector> d);

    // 设置 BGR 帧尺寸(用于 RKNN 模式检测器调用)
    void SetFrameInfo(int w, int h, int stride);

    // 设置 event_count 模式的阈值(SDK 事件率 events/sec 超过此值判定有目标)
    void SetEventCountThreshold(uint32_t thresh) { event_count_threshold_ = thresh; }

    // 设置滞回参数(基于时间持续判断,单位:秒)
    void SetHysteresis(int target_persist_sec, int no_target_persist_sec) {
        target_persist_sec_    = std::max(1, target_persist_sec);
        no_target_persist_sec_ = std::max(1, no_target_persist_sec);
    }

    // 启动 / 停止检测线程
    void Start();
    void Stop();

    // DvsCapture 喂入的检测帧队列(cap=2,满则丢,非阻塞 Push)
    BlockingQueue<Frame> det_queue{2};

    // 共享门控:DvsCapture CaptureLoop 查询此标志决定是否推流
    std::atomic<bool> stream_active{false};

    // Application 设置的回调(在检测线程中调用,需注意线程安全)
    std::function<void()> on_stream_start;  // 开启推流:启动 V4L2 + ForceKeyFrame
    std::function<void()> on_stream_stop;   // 关闭推流:暂停 V4L2

private:
    void Loop();

    DetMode               mode_ = DetMode::RKNN;
    std::unique_ptr<IDetector> detector_;
    int    frame_w_     = 0;
    int    frame_h_     = 0;
    int    frame_stride_= 0;

    uint32_t event_count_threshold_ = 50000;  // event_count 模式阈值

    int    target_persist_sec_    = 3;   // 持续有目标 N 秒→开启推流
    int    no_target_persist_sec_ = 30;  // 持续无目标 N 秒→关闭推流

    // 时间持续判断:记录状态切换起始时间戳
    bool     has_target_streak_ = false;  // 当前是否处于"有目标"连续状态
    uint64_t streak_start_us_   = 0;      // 当前连续状态的起始时间戳

    std::thread         thread_;
    std::atomic<bool>   running_{false};

    // DVS 无输出告警：检测队列长时间无帧（DVS 掉线/SDK 卡死/通道未启动）时提示排查
    std::chrono::steady_clock::time_point last_frame_ts_{};    // 最近一次收到检测帧的时刻
    std::chrono::steady_clock::time_point last_idle_warn_ts_{};// 上一次告警时刻（限频用）
    bool                dvs_idle_warned_ = false;              // 当前是否处于"已告警"状态
};

#endif // VIDEO_PIPELINE_DETECTOR_SCHEDULER_H
