/*
 * VideoCapture.h - V4L2 视频采集类
 * 基于 V4L2 MMAP 模式采集视频，并通过 VIDIOC_EXPBUF 导出 dma-buf fd，
 * 实现后续 RGA/MPP 的零拷贝数据传递。
 */
#ifndef VIDEO_PIPELINE_VIDEO_CAPTURE_H
#define VIDEO_PIPELINE_VIDEO_CAPTURE_H

#include "IVideoSource.h"
#include <thread>
#include <atomic>
#include <vector>
#include <string>
#include <functional>
#include <algorithm>
#include <unistd.h>
#include <sys/mman.h>

class VideoCapture : public IVideoSource {
public:
    VideoCapture();
    ~VideoCapture();

    void SetLogTag(const std::string& tag) { log_tag_ = tag; }

    // 配置采集参数（Open 前调用）
    void SetConfig(const std::string& device, int width, int height,
                   PixelFmt fmt, int fps = 30);

    // 配置重连/超时参数（Open 前调用，可选；缺省用内置默认值）
    //   strategy           : "sdk"(SDK 级重连) 或 "reboot"(检测到断连直接系统重启)
    //   select_timeout_ms : V4L2 select 超时(ms)，缩短可加速线程退出
    //   timeout_threshold  : 连续超时几次触发重连
    //   max_reconnect      : 最大重连次数（strategy="reboot" 时不生效）
    //   reconnect_delay_s  : 重连基础延迟(s)（strategy="reboot" 时不生效）
    void SetReconnectParams(const std::string& strategy, int select_timeout_ms,
                            int timeout_threshold, int max_reconnect,
                            int reconnect_delay_s) {
        strategy_          = (strategy == "reboot") ? Strategy::kReboot : Strategy::kSdk;
        select_timeout_ms_ = std::max(50, select_timeout_ms);
        timeout_threshold_ = std::max(1, timeout_threshold);
        max_reconnect_     = std::max(0, max_reconnect);
        reconnect_delay_s_ = std::max(0, reconnect_delay_s);
    }

    // === IVideoSource 接口 ===
    bool Open() override;
    bool Start(BlockingQueue<Frame>* out_queue) override;
    void Stop() override;
    const FrameInfo& GetFrameInfo() const override { return info_; }
    void SetWatchdogFeed(std::function<void()> cb) override { watchdog_feed_ = std::move(cb); }
    // 推流门控：检测门控关闭时跳过 Push，但相机仍持续 DQBUF→QBUF 保持活跃
    void SetStreamGate(std::atomic<bool>* gate) override { stream_gate_ = gate; }

    // === 错误监控接口 ===
    // 检查是否有 QBUF 错误（任一 buffer 的连续失败超过阈值）
    bool HasQbufError() const;
    // 获取 QBUF 总失败次数（所有 buffer 累计）
    uint64_t GetTotalQbufFailCount() const;
    // 获取单个 buffer 的 QBUF 错误详情
    uint32_t GetQbufFailCount(int buffer_index) const;
    int GetLastQbufErrno(int buffer_index) const;

private:
    // 采集线程主循环
    void CaptureLoop();

    // V4L2 MMAP 初始化
    bool InitMmap();

    // 导出 dma-buf fd
    int  ExportDmaBuf(int buffer_index);

    // 归还缓冲区给 V4L2（回收复用）
    void QueueBuffer(int index);

    // 设置帧格式与流参数
    bool SetFormat();

    // === USB 热插拔自动重连 ===
    // 关闭当前设备并清理资源（fd/mmap/dma-buf），为重新 Open 做准备
    void CleanupDevice();
    // 重新打开设备并恢复采集（Open + InitMmap + QBUF + STREAMON）
    // 返回 true 表示重连成功，false 表示失败需重试
    bool Reopen();

    // USB 软件重置：通过 USBDEVFS_RESET ioctl 或 /sys authorized 控制
    // 效果接近物理拔插（触发内核重新枚举设备、重置固件状态）
    // 返回 true 表示重置成功
    bool ResetUsbDevice();

    // 通过 /sys/bus/usb 查找 V4L2 设备对应的 USB 设备路径
    // 例如 /dev/video0 → /sys/bus/usb/devices/1-1.2
    std::string FindUsbSysPath();

    // 读取 sysfs 文件内容（单行，去尾部空白）
    static std::string ReadSysFile(const std::string& path);

    int                 fd_         = -1;   // V4L2 设备 fd
    std::string         device_;
    int                 fps_        = 30;
    FrameInfo           info_;              // 实际帧信息

    // 重连策略
    enum class Strategy { kSdk, kReboot };
    Strategy strategy_               = Strategy::kSdk;

    // 重连状态
    int     timeout_count_     = 0;         // 连续 select 超时计数
    int     reconnect_count_   = 0;         // 当前重连尝试次数
    // 可配置的重连/超时参数（默认值；由 SetReconnectParams 覆盖）
    int     max_reconnect_      = 5;         // 最大重连次数（超过则退出线程，由 watchdog 处理）
    int     timeout_threshold_  = 15;        // 连续超时几次触发重连（每次 select 超时 → 默认 15*200ms=3s）
    int     select_timeout_ms_  = 200;        // V4L2 select 超时(ms)
    int     reconnect_delay_s_  = 2;         // 重连基础延迟(s)，实际 = base + 已重试次数

    // MMAP 缓冲区（RAII：析构自动 close dma_fd 和 munmap）
    struct V4l2Buffer {
        void*   start   = nullptr;
        size_t  length  = 0;
        int     dma_fd  = -1;   // 导出的 dma-buf fd
        ~V4l2Buffer() {
            if (dma_fd >= 0) { ::close(dma_fd); dma_fd = -1; }
            if (start != nullptr && start != MAP_FAILED) {
                ::munmap(start, length);
                start = nullptr;
            }
        }
        // 移动语义（避免拷贝导致重复释放）
        V4l2Buffer() = default;
        V4l2Buffer(V4l2Buffer&& o) noexcept
            : start(o.start), length(o.length), dma_fd(o.dma_fd) {
            o.start = nullptr; o.length = 0; o.dma_fd = -1;
        }
        V4l2Buffer& operator=(V4l2Buffer&& o) noexcept {
            if (this != &o) {
                if (dma_fd >= 0) ::close(dma_fd);
                if (start != nullptr && start != MAP_FAILED) ::munmap(start, length);
                start = o.start; length = o.length; dma_fd = o.dma_fd;
                o.start = nullptr; o.length = 0; o.dma_fd = -1;
            }
            return *this;
        }
        V4l2Buffer(const V4l2Buffer&) = delete;
        V4l2Buffer& operator=(const V4l2Buffer&) = delete;
    };
    std::vector<V4l2Buffer> buffers_;
    static constexpr int kBufferCount = 4;

    // buffer 归还器：解耦 VideoCapture 对象生命周期
    // Stop() 时 alive 置 false，后续 DmaBuffer 析构时跳过 QueueBuffer，
    // 避免 VideoCapture 析构后删除器访问已释放的成员
    // QBUF 失败时记录错误，供 VideoCapture 查询并触发故障恢复
    struct BufferReleaser {
        int                     fd = -1;         // V4L2 设备 fd 副本
        int                     index = 0;
        std::atomic<bool>       alive{true};
        // QBUF 错误跟踪
        std::atomic<uint32_t>   qbuf_fail_count{0};   // QBUF 失败次数
        std::atomic<int>        last_errno{0};         // 最近一次失败的 errno
        std::atomic<uint64_t>   last_fail_us{0};       // 最近一次失败的时间戳（us）
        std::atomic<uint32_t>   qbuf_success_count{0}; // QBUF 成功次数
    };
    std::vector<std::shared_ptr<BufferReleaser>> releasers_;

    std::thread             thread_;
    std::atomic<bool>       running_{false};
    BlockingQueue<Frame>*   out_queue_ = nullptr;

    // 性能统计
    uint64_t                stat_dqbuf_us_ = 0;
    uint64_t                stat_frames_ = 0;   // 3s 窗口采集帧数
    uint64_t                stat_pub_    = 0;   // 3s 窗口实际下发帧数（抽帧后）
    std::chrono::steady_clock::time_point stat_last_;

    // 输出帧率限制：源帧率高于目标帧率时按时间累积抽帧。
    // 实测源帧率与配置目标一致（如都 50fps）时完全不启用，保持每帧下发。
    std::chrono::steady_clock::time_point fps_win_ts_{};      // 源帧率测量窗口起点
    std::chrono::steady_clock::time_point fps_pace_ts_{};     // 抽帧节拍上一帧时刻
    uint32_t                            fps_win_count_ = 0;   // 窗口内采集帧数
    int                                 src_fps_measured_ = 0;// 实测源帧率
    bool                                fps_limit_on_ = false;// 是否启用抽帧
    double                              fps_accum_ = 0.0;     // 抽帧累积量
    std::string             log_tag_ = "V4L2";

    // 帧诊断（移植自 v4l_capture.cpp）
    //   sequence 检查：V4L2 每帧 sequence += 1，不连续说明内核丢帧（USB 带宽不足/sensor 丢行）
    uint32_t                last_sequence_    = 0;
    bool                    has_last_seq_      = false;
    //   bytesused 检查：小于预期说明 USB 传输不完整，会产生亮条/撕裂
    size_t                  expected_bytesused_ = 0;
    //   诊断计数（每秒统计用）
    uint64_t                stat_dropped_      = 0;  // 内核丢帧累计
    uint64_t                stat_incomplete_   = 0;  // 不完整帧累计
    uint64_t                stat_error_flag_   = 0;  // V4L2_BUF_FLAG_ERROR 帧累计

    std::function<void()>   watchdog_feed_;
    std::atomic<bool>*      stream_gate_ = nullptr;   // 推流门控(可选): null 时始终 Push
};

#endif // VIDEO_PIPELINE_VIDEO_CAPTURE_H
