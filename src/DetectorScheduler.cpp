/*
 * DetectorScheduler.cpp - 检测调度器实现
 *
 * 独立线程:Pop DVS 帧 → 检测 → 滞回判定 → 更新门控 → 触发回调
 */
#include "DetectorScheduler.h"
#include "Logger.h"

#include <chrono>

namespace {
constexpr double kDvsIdleWarnSec   = 5.0;   // 检测队列连续无帧达到该秒数 → 告警
constexpr double kDvsIdleRewarnSec = 30.0;  // 告警重复间隔，避免刷屏
}

DetectorScheduler::DetectorScheduler() {}

DetectorScheduler::~DetectorScheduler() {
    Stop();
}

void DetectorScheduler::SetDetector(std::unique_ptr<IDetector> d) {
    detector_ = std::move(d);
}

void DetectorScheduler::SetFrameInfo(int w, int h, int stride) {
    frame_w_      = w;
    frame_h_      = h;
    frame_stride_ = stride;
}

void DetectorScheduler::Start() {
    if (mode_ == DetMode::RKNN && !detector_) {
        LOG_ERROR("DetectorScheduler: RKNN mode requires detector, cannot start");
        return;
    }
    running_ = true;
    last_frame_ts_ = std::chrono::steady_clock::now();  // DVS 无输出计时起点
    thread_  = std::thread(&DetectorScheduler::Loop, this);
    LOG_INFO("DetectorScheduler: started mode={} (target_persist={}s, no_target_persist={}s)",
             mode_ == DetMode::RKNN ? "rknn" : "event_count",
             target_persist_sec_, no_target_persist_sec_);
}

void DetectorScheduler::Stop() {
    if (!running_.exchange(false)) return;
    det_queue.Stop();
    if (thread_.joinable()) thread_.join();
    stream_active = false;
    LOG_INFO("DetectorScheduler: stopped");
}

void DetectorScheduler::Loop() {
    bool was_active = false;
    uint64_t stat_detected = 0, stat_total = 0;
    auto last_stat = std::chrono::steady_clock::now();

    while (running_) {
        Frame frame;
        // 带超时 Pop,便于检查 running_
        if (!det_queue.Pop(frame, 500)) {
            // 检测源(DVS)长时间无帧输出:告警便于排查(DVS 掉线/SDK 卡死/通道未启动)
            // 门控行为不变,仅增加诊断信息;5s 触发,之后每 30s 重复一次避免刷屏
            auto idle_now = std::chrono::steady_clock::now();
            double idle_s = std::chrono::duration<double>(idle_now - last_frame_ts_).count();
            if (idle_s >= kDvsIdleWarnSec) {
                if (!dvs_idle_warned_ ||
                    std::chrono::duration<double>(idle_now - last_idle_warn_ts_).count()
                        >= kDvsIdleRewarnSec) {
                    LOG_WARN("DetectorScheduler: DVS has no output for {:.1f}s "
                             "(det_queue empty), stream={} - check DVS camera/SDK/USB",
                             idle_s, stream_active.load() ? "ACTIVE" : "INACTIVE");
                    dvs_idle_warned_  = true;
                    last_idle_warn_ts_ = idle_now;
                }
            }
            continue;
        }
        // 检测帧恢复：若之前报过"无输出"，记录恢复耗时
        if (dvs_idle_warned_) {
            double idle_s = std::chrono::duration<double>(
                                std::chrono::steady_clock::now() - last_frame_ts_).count();
            LOG_INFO("DetectorScheduler: DVS output resumed after {:.1f}s idle", idle_s);
            dvs_idle_warned_ = false;
        }
        last_frame_ts_ = std::chrono::steady_clock::now();
        if (frame.eos) break;

        // 检测:按模式选择判断逻辑
        DetResult result;
        if (mode_ == DetMode::RKNN) {
            // RKNN 模式:NPU 推理检测(零拷贝读 dma-buf mmap 的 BGR 数据)
            if (frame.buf && frame.buf->ptr) {
                result = detector_->Detect(frame.buf->ptr,
                                           frame.info.width,
                                           frame.info.height,
                                           frame.info.stride_w);
            }
        } else {
            // event_count 模式:SDK 事件率(events/sec)超过阈值即判定有目标
            result.has_target = (frame.event_count >= event_count_threshold_);
            result.confidence = result.has_target
                                ? (float)frame.event_count / event_count_threshold_
                                : 0.0f;
        }

        stat_total++;
        if (result.has_target) stat_detected++;

        // 滞回判定(基于时间持续判断:有目标需持续 target_persist_sec,无目标需持续 no_target_persist_sec)
        uint64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();

        // 检测结果是否与当前连续状态一致;不一致则重置连续状态起始时间
        if (result.has_target != has_target_streak_) {
            has_target_streak_ = result.has_target;
            streak_start_us_   = now_us;
        }

        uint64_t streak_dur_us = now_us - streak_start_us_;
        if (result.has_target) {
            // 有目标:持续达到 target_persist_sec 才开启推流
            if (!stream_active.load() && streak_dur_us >= (uint64_t)target_persist_sec_ * 1000000ULL) {
                stream_active.store(true);
                LOG_INFO("DetectorScheduler: target persisted {:.1f}s (conf={:.3f}), stream ACTIVE",
                         streak_dur_us / 1e6, result.confidence);
            }
        } else {
            // 无目标:持续达到 no_target_persist_sec 才关闭推流
            if (stream_active.load() && streak_dur_us >= (uint64_t)no_target_persist_sec_ * 1000000ULL) {
                stream_active.store(false);
                LOG_INFO("DetectorScheduler: no target for {:.1f}s, stream INACTIVE",
                         streak_dur_us / 1e6);
            }
        }

        // 门控状态变化 → 触发回调
        bool now_active = stream_active.load();
        if (now_active && !was_active) {
            was_active = true;
            if (on_stream_start) on_stream_start();
        } else if (!now_active && was_active) {
            was_active = false;
            if (on_stream_stop) on_stream_stop();
        }

        // 每 3 秒统计
        auto now = std::chrono::steady_clock::now();
        if (now - last_stat >= std::chrono::seconds(3)) {
            LOG_INFO("DetectorScheduler: {} detected / {} frames, stream={}",
                     stat_detected, stat_total,
                     stream_active.load() ? "ACTIVE" : "INACTIVE");
            stat_detected = 0;
            stat_total = 0;
            last_stat = now;
        }
    }
}
