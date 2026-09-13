/*
 * DvsenseSdkAdapter.h - Dvsense DVS 相机 SDK 适配器
 *
 * 实现 IDvsSdk 接口，封装 DvsenseDriver SDK 的相机管理、事件采集功能。
 *
 * 支持两种事件采集模式（通过 config.json 配置）：
 *
 * 1. 异步模式 (ASYNC)：
 *    SDK 内部线程通过回调推送事件 → 环形缓冲区 → PollEvents 批量读取
 *    容量上限保护：超限时自动丢弃最旧事件（实时性优先）
 *
 * 2. 同步模式 (SYNC)：
 *    PollEvents 调用 getNextBatch 阻塞获取 → 直接转换输出
 *    无内部缓冲，逻辑简单，适合低事件率场景
 *
 * 依赖：DvsenseDriver SDK（libDvsenseDriver.so + libDvsenseBase.a）
 */
#ifndef VIDEO_PIPELINE_DVSENSE_SDK_ADAPTER_H
#define VIDEO_PIPELINE_DVSENSE_SDK_ADAPTER_H

#include "DvsCapture.h"
#include <string>
#include <vector>
#include <mutex>
#include <atomic>

#include "DvsenseDriver/camera/DvsCameraManager.hpp"

// DVS 事件采集模式
enum class DvsMode {
    ASYNC,  // 异步回调模式（默认，实时性最优）
    SYNC,   // 同步轮询模式（逻辑简单，适合低事件率）
};

class DvsenseSdkAdapter : public IDvsSdk {
public:
    DvsenseSdkAdapter();
    ~DvsenseSdkAdapter() override;

    // === 配置方法（Open 前调用） ===
    void SetSerial(const std::string& serial) { serial_ = serial; }
    void SetMode(DvsMode mode) { mode_ = mode; }
    void SetSyncBatchTimeUs(uint32_t us) { sync_batch_time_us_ = us; }

    // 设置异步模式内部缓冲区容量上限（事件数）
    // 超限时丢弃最旧事件，防止内存暴涨。默认 500000
    void SetMaxBufferEvents(size_t max_events) { max_buf_events_ = max_events; }

    // 录制原始数据流到 raw 文件
    // enabled=true 时，Open() 成功后自动调用 camera_->startRecording(path)
    // 文件名会追加时间戳避免覆盖
    void SetRecording(bool enabled, const std::string& path = "dvs_recording") {
        record_enabled_ = enabled;
        record_path_ = path;
    }

    // 相机配置参数文件路径（loadCameraConfigParams）
    void SetConfigParamsPath(const std::string& path) { config_params_path_ = path; }
    // 相机配置导出路径（exportCameraConfigParams）
    void SetExportConfigPath(const std::string& path) { export_config_path_ = path; }

    // === IDvsSdk 接口 ===
    bool Open(int& out_width, int& out_height) override;
    size_t PollEvents(DvsEvent* events, size_t max_count) override;
    void Close() override;
    bool GetStatistic(StatInfo& out) override;
    bool GetDroppedCount(uint64_t& out) override;

private:
    // 异步模式：SDK 回调
    void OnEventsReceived(const dvsense::Event2D* begin,
                          const dvsense::Event2D* end);

    // 异步/同步 PollEvents
    size_t PollEventsAsync(DvsEvent* events, size_t max_count);
    size_t PollEventsSync(DvsEvent* events, size_t max_count);

    // Event2D → DvsEvent 批量转换
    size_t ConvertEvents(const dvsense::Event2D* src, size_t count,
                         DvsEvent* dst, size_t max_count);

    // === 配置 ===
    std::string serial_;
    DvsMode     mode_ = DvsMode::ASYNC;
    uint32_t    sync_batch_time_us_ = 1000;
    size_t      max_buf_events_ = 500000;   // 异步模式缓冲区上限
    bool        record_enabled_ = false;   // 是否录制 raw 数据
    std::string record_path_;              // 录制文件路径（不含后缀）
    std::string config_params_path_ = "./dvs_config_params.json";   // 相机配置参数文件路径
    std::string export_config_path_ = "./read_camera_config.json";  // 相机配置导出路径

    // === SDK 对象 ===
    dvsense::DvsCameraManager manager_;
    dvsense::CameraDevice     camera_;
    uint32_t                  callback_id_ = 0;

    // === 异步模式缓冲区 ===
    // 使用 vector + read_offset_ 模拟环形缓冲区：
    //   - OnEventsReceived 追加到尾部，超限时推进 read_offset_ 丢弃旧事件
    //   - PollEventsAsync 从 read_offset_ 处读取，定期 compact（memmove 到头部）
    std::mutex                     event_mtx_;
    std::vector<dvsense::Event2D>  write_buf_;
    size_t                         read_offset_   = 0;   // 已读位置
    std::atomic<size_t>            dropped_count_{0};   // 累计丢弃事件数（线程安全）

    // === SDK 统计信息（由 setStatisticInfoCallback 回调更新） ===
    std::mutex stat_mtx_;
    StatInfo   stat_info_;
    bool       stat_available_ = false;
};

#endif // VIDEO_PIPELINE_DVSENSE_SDK_ADAPTER_H
