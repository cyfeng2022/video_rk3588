/*
 * DvsenseSdkAdapter.cpp - Dvsense DVS 相机 SDK 适配器实现
 *
 * 高事件率优化（百万事件/秒）：
 *
 * 异步模式缓冲区策略（vector + read_offset_ 模拟环形缓冲区）：
 *   - OnEventsReceived: 追加事件到 write_buf_ 尾部，超限时推进 read_offset_ 丢弃最旧事件
 *   - PollEventsAsync: 从 read_offset_ 处 memcpy 读取，定期 compact（memmove 未读部分到头部）
 *   - 持锁时间仅为 memcpy/memmove，ConvertEvents 在锁外执行
 *   - max_buf_events_ 控制缓冲区上限，防止内存暴涨
 *
 * 同步模式：
 *   PollEvents → getNextBatch (SDK 阻塞等待 batch_time) → 直接转换输出
 */
#include "DvsenseSdkAdapter.h"
#include "Logger.h"

#include <algorithm>
#include <cstring>
#include <chrono>
#include <thread>

DvsenseSdkAdapter::DvsenseSdkAdapter() {
    write_buf_.reserve(65536);  // 预分配减少动态扩容
}

DvsenseSdkAdapter::~DvsenseSdkAdapter() {
    Close();
}

bool DvsenseSdkAdapter::Open(int& out_width, int& out_height) {
    // 1. 查找相机
    std::vector<dvsense::CameraDescription> descs = manager_.getCameraDescs();
    if (descs.empty()) {
        LOG_ERROR("No Dvsense camera found");
        return false;
    }

    // 选择相机：匹配序列号或使用第一个
    int selected = 0;
    if (!serial_.empty()) {
        for (size_t i = 0; i < descs.size(); ++i) {
            if (descs[i].serial == serial_) {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    LOG_INFO("Dvsense camera found: {} (serial: {})",
             descs[selected].manufacturer, descs[selected].serial);

    // 2. 打开相机
    camera_ = manager_.openCamera(descs[selected].serial);
    if (!camera_) {
        LOG_ERROR("Failed to open Dvsense camera");
        return false;
    }

    camera_->loadCameraConfigParams(config_params_path_);
    camera_->exportCameraConfigParams(export_config_path_);

    // 3. 获取传感器分辨率
    out_width  = camera_->getWidth();
    out_height = camera_->getHeight();
    LOG_INFO("Dvsense camera opened: {}x{}", out_width, out_height);

    // 4. 根据模式初始化
    if (mode_ == DvsMode::ASYNC) {
        callback_id_ = camera_->addEventsStreamHandleCallback(
            [this](const dvsense::Event2D* begin, const dvsense::Event2D* end) {
                OnEventsReceived(begin, end);
            });
        LOG_INFO("Dvsense mode: ASYNC (callback, buf_max={})", max_buf_events_);
    } else {
        camera_->setBatchEventsTime(sync_batch_time_us_);
        LOG_INFO("Dvsense mode: SYNC (batch_time={}us)", sync_batch_time_us_);
    }

    // 4.5 注册统计信息回调（带宽、事件率）
    camera_->setStatisticInfoCallback([this](const dvsense::DsStatisticInfo info) {
        std::lock_guard<std::mutex> lk(stat_mtx_);
        stat_info_.bandwidth_byte = info.bandwidth_byte;
        stat_info_.events_count   = info.events_count;
        stat_available_ = true;
    });

    // 5. 开始取流
    if (camera_->start() != 0) {
        LOG_ERROR("Dvsense camera start failed");
        if (mode_ == DvsMode::ASYNC && callback_id_ > 0) {
            camera_->removeEventsStreamHandleCallback(callback_id_);
            callback_id_ = 0;
        }
        camera_.reset();
        return false;
    }

    LOG_INFO("Dvsense camera streaming started");

    // 5.5 预热：丢弃启动后 300ms 内的不稳定事件
    // DVS 传感器刚启动时事件率可能波动（USB 带宽协商、固件初始化、偏置稳定），
    // 预热可避免首几帧画面异常（事件稀疏或噪声密集）
    // 改进 4：与改进 1（并行 Prepare）配合，预热时间与其他通道初始化重叠
    LOG_INFO("Dvsense camera warming up for 300ms...");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    if (mode_ == DvsMode::ASYNC) {
        // 异步模式：清空预热期间回调写入的不稳定事件
        std::lock_guard<std::mutex> lk(event_mtx_);
        size_t discarded = write_buf_.size() - read_offset_;
        write_buf_.clear();
        read_offset_ = 0;
        if (discarded > 0) {
            LOG_INFO("Dvsense warmup discarded {} events (async)", discarded);
        }
    } else {
        // 同步模式：主动读取并丢弃预热期间 SDK 缓冲的事件
        dvsense::Event2DVector ev;
        size_t discarded = 0;
        while (camera_->getNextBatch(ev) && !ev.empty()) {
            discarded += ev.size();
        }
        if (discarded > 0) {
            LOG_INFO("Dvsense warmup discarded {} events (sync)", discarded);
        }
    }
    LOG_INFO("Dvsense camera warmup complete");

    // 6. 开始录制（必须在 start() 之后，预热之后确保录制稳定数据）
    if (record_enabled_ && !record_path_.empty()) {
        // 追加时间戳避免覆盖：path_YYYYMMDD_HHMMSS.raw
        auto now = std::chrono::system_clock::now();
        auto time_t_now = std::chrono::system_clock::to_time_t(now);
        std::tm tm_info;
        localtime_r(&time_t_now, &tm_info);
        char ts[32];
        std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_info);
        std::string rec_file = record_path_ + "_" + ts + ".raw";

        if (camera_->startRecording(rec_file) == 0) {
            LOG_INFO("Dvsense recording started: {}", rec_file);
        } else {
            LOG_ERROR("Dvsense startRecording failed: {}", rec_file);
        }
    }

    return true;
}

// ===== 异步模式 =====

void DvsenseSdkAdapter::OnEventsReceived(const dvsense::Event2D* begin,
                                          const dvsense::Event2D* end) {
    size_t count = end - begin;

    std::lock_guard<std::mutex> lk(event_mtx_);
    size_t available = write_buf_.size() - read_offset_;

    // 容量保护：超限时丢弃最旧事件（实时性优先，旧事件已被新运动覆盖）
    if (available + count > max_buf_events_) {
        if (count >= max_buf_events_) {
            // 新事件本身就超容量：只保留最新的 max_buf_events_ 个
            size_t skip = count - max_buf_events_;
            begin += skip;
            count = max_buf_events_;
            dropped_count_.fetch_add(available + skip, std::memory_order_relaxed);
            read_offset_ = 0;
            write_buf_.clear();
        } else {
            // 丢弃部分最旧的未读事件，腾出空间
            size_t need_drop = available + count - max_buf_events_;
            read_offset_ += need_drop;
            dropped_count_.fetch_add(need_drop, std::memory_order_relaxed);
        }
    }

    write_buf_.insert(write_buf_.end(), begin, end);
}

size_t DvsenseSdkAdapter::PollEventsAsync(DvsEvent* events, size_t max_count) {
    // 从队列中取事件（批量）
    // DvsEvent 与 Event2D 字段布局完全一致（已 static_assert 保证），
    // 可直接 memcpy 到调用方缓冲区，无需中间转换缓冲区。
    std::lock_guard<std::mutex> lk(event_mtx_);
    size_t available = write_buf_.size() - read_offset_;
    if (available == 0) return 0;

    size_t n = std::min(available, max_count);
    const dvsense::Event2D* src = write_buf_.data() + read_offset_;

    // 单次拷贝：write_buf_ → 调用方 events
    // 字段布局完全一致: {x, y, polarity, timestamp}
    std::memcpy(events, src, n * sizeof(DvsEvent));
    read_offset_ += n;

    // compact 优化：已读部分超过一半时，搬移未读部分到头部
    if (read_offset_ > write_buf_.size() / 2) {
        size_t remaining = write_buf_.size() - read_offset_;
        if (remaining > 0) {
            std::memmove(write_buf_.data(),
                         write_buf_.data() + read_offset_,
                         remaining * sizeof(dvsense::Event2D));
        }
        write_buf_.resize(remaining);
        read_offset_ = 0;
    }

    return n;
}

// ===== 同步模式 =====

size_t DvsenseSdkAdapter::PollEventsSync(DvsEvent* events, size_t max_count) {
    dvsense::Event2DVector event_vec;
    if (!camera_->getNextBatch(event_vec) || event_vec.empty()) {
        return 0;
    }

    size_t total = event_vec.size();
    size_t n = ConvertEvents(event_vec.data(), total, events, max_count);

    // SDK 返回的事件超过调用方缓冲区容量，记录丢弃数
    if (total > n) {
        dropped_count_.fetch_add(total - n, std::memory_order_relaxed);
    }

    return n;
}

// ===== 公共方法 =====

size_t DvsenseSdkAdapter::ConvertEvents(const dvsense::Event2D* src, size_t count,
                                         DvsEvent* dst, size_t max_count) {
    // DvsEvent 字段顺序与 SDK Event2D 完全一致 (x,y,polarity,timestamp)
    // sizeof(DvsEvent) == sizeof(Event2D) == 16B，可直接 memcpy
    static_assert(sizeof(DvsEvent) == sizeof(dvsense::Event2D),
                  "DvsEvent must match SDK Event2D layout for memcpy");
    static_assert(alignof(DvsEvent) == alignof(dvsense::Event2D),
                  "DvsEvent alignment must match SDK Event2D");

    size_t n = std::min(count, max_count);
    std::memcpy(dst, src, n * sizeof(DvsEvent));
    return n;
}

size_t DvsenseSdkAdapter::PollEvents(DvsEvent* events, size_t max_count) {
    if (mode_ == DvsMode::ASYNC) {
        return PollEventsAsync(events, max_count);
    }
    return PollEventsSync(events, max_count);
}

bool DvsenseSdkAdapter::GetStatistic(StatInfo& out) {
    std::lock_guard<std::mutex> lk(stat_mtx_);
    if (!stat_available_) return false;
    out = stat_info_;
    return true;
}

bool DvsenseSdkAdapter::GetDroppedCount(uint64_t& out) {
    out = dropped_count_.load(std::memory_order_relaxed);
    return true;
}

void DvsenseSdkAdapter::Close() {
    if (camera_) {
        // 先停止录制（必须在 stop() 之前）
        if (record_enabled_) {
            camera_->stopRecording();
            LOG_INFO("Dvsense recording stopped");
        }
        camera_->stop();
        if (mode_ == DvsMode::ASYNC && callback_id_ > 0) {
            camera_->removeEventsStreamHandleCallback(callback_id_);
            callback_id_ = 0;
        }
        if (dropped_count_ > 0) {
            LOG_WARN("Dvsense total dropped events: {}", dropped_count_.load());
            if (mode_ == DvsMode::SYNC) {
                LOG_WARN("  Sync mode: consider reducing sync_batch_time_us "
                         "or increasing event_batch");
            } else {
                LOG_WARN("  Async mode: consider increasing max_buffer_events "
                         "or event_batch");
            }
        }
        camera_.reset();
        LOG_INFO("Dvsense camera closed");
    }
    std::lock_guard<std::mutex> lk(event_mtx_);
    write_buf_.clear();
    read_offset_ = 0;
}
