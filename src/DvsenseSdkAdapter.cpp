/*
 * DvsenseSdkAdapter.cpp - Dvsense DVS 相机 SDK 适配器实现
 *
 * 高事件率优化（百万事件/秒）：
 *
 * 异步模式缓冲区策略（双缓冲交换，避免整批拷贝）：
 *   - OnEventsReceived: 追加事件到 write_buf_ 尾部，超限时丢弃最旧事件
 *   - PollEventsAsync: O(1) 交换 write_buf_ 与 consume_buf_，返回消费缓冲视图
 *   - 锁仅覆盖交换与容量检查，不再在锁内做多 MB memcpy
 *   - max_buf_events_ 控制缓冲区上限，防止内存暴涨
 *
 * 同步模式：
 *   PollEvents → getNextBatch (SDK 阻塞等待 batch_time) → 拷入消费缓冲并返回视图
 */
#include "DvsenseSdkAdapter.h"
#include "Logger.h"

#include <algorithm>
#include <cstring>
#include <chrono>
#include <thread>

// PollEvents 零拷贝返回 DvsEvent 视图，要求与 SDK Event2D 布局完全一致
static_assert(sizeof(DvsEvent) == sizeof(dvsense::Event2D),
              "DvsEvent must match SDK Event2D layout");
static_assert(alignof(DvsEvent) == alignof(dvsense::Event2D),
              "DvsEvent alignment must match SDK Event2D");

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
    for (const auto& desc : descs) {
        LOG_INFO("Dvsense camera found: {} (serial: {}) ,product: {}",
                 desc.manufacturer, desc.serial, desc.product);   
    }

    // 选择相机：匹配序列号或使用第一个
    int selected = 0;
    if (!serial_.empty()) {
        for (size_t i = 0; i < descs.size(); ++i) {
            if (descs[i].product == "DVSLume") {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    else {
        for (size_t i = 0; i < descs.size(); ++i) {
            if (descs[i].product == "DVSLume") {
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
        // 异步模式：先清空预热期间回调写入的不稳定事件（独立作用域，锁立即释放）
        size_t warmup_discarded = 0;
        {
            std::lock_guard<std::mutex> lk(event_mtx_);
            warmup_discarded = write_buf_.size();
            write_buf_.clear();
        }
        if (warmup_discarded > 0) {
            LOG_INFO("Dvsense warmup discarded {} events (async)", warmup_discarded);
        }

        // 然后 drain：反复 PollEventsAsync 直到 buffer 真正清空
        // 必须在锁释放之后调 PollEventsAsync（它内部也要加同一把 event_mtx_）
        // — clear 之后 SDK 回调可能瞬间又塞事件进来，需要主动倒干净
        // — SDK init → capture loop 启动之间的 backlog 不清会导致画面永久慢一拍
        DvsEvent* drain_events = nullptr;
        size_t total_drained = warmup_discarded;
        int empty_rounds = 0;
        int drain_rounds = 0;
        while (empty_rounds < 3 && drain_rounds < 100) {
            size_t n = PollEventsAsync(&drain_events);
            drain_rounds++;
            if (n > 0) {
                total_drained += n;
                empty_rounds = 0;
            } else {
                empty_rounds++;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        if (total_drained > warmup_discarded) {
            LOG_INFO("Dvsense startup drain: additional {} events drained beyond warmup (total={})",
                     total_drained - warmup_discarded, total_drained);
        } else {
            LOG_INFO("Dvsense startup drain: buffer clean after warmup clear, no additional events");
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

    // DVS 内部使用系统 libspdlog 的具名 logger，这里把我们的文件 sink 挂上去，
    // 让它的日志也写入同一个 video_streamer.log（重复调用安全）
    Logger::attachToRegisteredLoggers();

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
    if (count == 0) return;

    std::lock_guard<std::mutex> lk(event_mtx_);

    // 容量保护：超限时丢弃最旧事件（实时性优先，旧事件已被新运动覆盖）
    if (count >= max_buf_events_) {
        // 新事件本身就超容量：只保留最新的 max_buf_events_ 个
        size_t skip = count - max_buf_events_;
        begin += skip;
        count = max_buf_events_;
        dropped_count_.fetch_add(write_buf_.size() + skip, std::memory_order_relaxed);
        write_buf_.clear();
    } else if (write_buf_.size() + count > max_buf_events_) {
        // 溢出：直接丢弃全部旧事件（clear 为 O(1)）。
        // 旧实现按 need_drop 精确丢弃，但 erase 会持锁 memmove 最多数十 MB，
        // 在最需要低延迟的时刻造成卡顿；实时性优先时旧事件本就该被新运动覆盖。
        dropped_count_.fetch_add(write_buf_.size(), std::memory_order_relaxed);
        write_buf_.clear();
    }

    write_buf_.insert(write_buf_.end(), begin, end);
}

size_t DvsenseSdkAdapter::PollEventsAsync(DvsEvent** out_events) {
    // 双缓冲交换：O(1) 指针交换替代整批 memcpy，锁持有时间与事件数无关
    std::lock_guard<std::mutex> lk(event_mtx_);
    if (write_buf_.empty()) {
        *out_events = nullptr;
        return 0;
    }

    consume_buf_.swap(write_buf_);
    write_buf_.clear();  // 清掉上一批已消费数据（O(1)，保留容量供回调线程追加）

    *out_events = reinterpret_cast<DvsEvent*>(consume_buf_.data());
    return consume_buf_.size();
}

// ===== 同步模式 =====

size_t DvsenseSdkAdapter::PollEventsSync(DvsEvent** out_events) {
    dvsense::Event2DVector event_vec;
    if (!camera_->getNextBatch(event_vec) || event_vec.empty()) {
        *out_events = nullptr;
        return 0;
    }

    // 同步模式 SDK 返回临时 vector，需拷贝一次到消费缓冲后返回视图
    size_t total = event_vec.size();
    size_t n = std::min(total, max_buf_events_);
    if (total > n) {
        dropped_count_.fetch_add(total - n, std::memory_order_relaxed);
    }

    // assign 直接范围拷贝，避免 resize 的零初始化开销
    consume_buf_.assign(event_vec.begin(), event_vec.begin() + n);

    *out_events = reinterpret_cast<DvsEvent*>(consume_buf_.data());
    return n;
}

// ===== 公共方法 =====

size_t DvsenseSdkAdapter::PollEvents(DvsEvent** out_events) {
    if (mode_ == DvsMode::ASYNC) {
        return PollEventsAsync(out_events);
    }
    return PollEventsSync(out_events);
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

bool DvsenseSdkAdapter::GetAvailableEvents(size_t& out) {
    std::lock_guard<std::mutex> lk(event_mtx_);
    out = write_buf_.size();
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
                         "or increasing max_buffer_events");
            } else {
                LOG_WARN("  Async mode: consider increasing max_buffer_events");
            }
        }
        camera_.reset();
        LOG_INFO("Dvsense camera closed");
    }
    std::lock_guard<std::mutex> lk(event_mtx_);
    write_buf_.clear();
    consume_buf_.clear();
}
