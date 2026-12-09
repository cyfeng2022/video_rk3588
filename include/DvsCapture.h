/*
 * DvsCapture.h - DVS 事件相机数据采集类
 *
 * 兼容非标准 Linux 摄像头（DVS/DAS 事件相机）：
 *   1. 通过厂商 SDK 获取事件流（非 V4L2）
 *   2. 累积事件并渲染为 BGR/NV12 图像帧
 *   3. 渲染目标直接写入预分配的 dma-buf mmap 地址，保持零拷贝
 *
 * 零拷贝路径：
 *   厂商SDK事件 → 事件累积器 → 渲染写入 dma-buf mmap 内存 → fd 传给 RGA
 *
 * 厂商 SDK 通过 IDvsSdk 抽象接口接入，用户实现具体绑定。
 */
#ifndef VIDEO_PIPELINE_DVS_CAPTURE_H
#define VIDEO_PIPELINE_DVS_CAPTURE_H

#include "IVideoSource.h"
#include "DmaHeap.h"
#include <thread>
#include <atomic>
#include <vector>
#include <memory>
#include <functional>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <algorithm>

// DVS 事件数据结构（与多数厂商 SDK 兼容的通用定义）
// 极性语义与 SDK Event2D 一致：0=亮度下降, 1=亮度上升
// 字段顺序与 SDK Event2D 完全一致，sizeof=16B，可直接按视图读取/原地修改
struct DvsEvent {
    uint16_t x;             // 像素列坐标
    uint16_t y;             // 像素行坐标
    uint8_t  polarity;      // 极性：1=亮度上升 / 0=亮度下降 (与 SDK 一致)
    uint64_t timestamp;     // 事件时间戳（微秒）
};

// 事件渲染配色模式
//   RED_GREEN  : 纯黑底 + 鲜艳红/绿（多通道饱和度，高对比度）
//   BLUE_WHITE : 石板灰蓝底 + 同色系增量
//   GRAY       : 黑底 + 灰度 |v|
//   GRAY_REVERSE: 中灰底 + 正事件白 + 负事件黑
//   DARK       : 纯黑底 + 正事件白 + 负事件亮蓝（多通道饱和度）
// 注：仅对 BGR888 输出生效；NV12 为单亮度通道，恒为灰度
enum class RenderMode {
    RED_GREEN,
    BLUE_WHITE,
    GRAY,
    GRAY_REVERSE,
    DARK,
};

// 事件渲染器接口：负责累积事件并渲染为图像帧
// 用户可继承实现自定义渲染算法（伪彩色/灰度/运动轨迹等）
class IEventRenderer {
public:
    virtual ~IEventRenderer() = default;
    // 初始化渲染器（分辨率、输出格式）
    virtual void Init(int width, int height, PixelFmt fmt) = 0;
    // 重置累积状态（每帧渲染后调用）
    virtual void Reset() = 0;
    // 累积一批事件
    virtual void Accumulate(const DvsEvent* events, size_t count) = 0;
    // 将累积结果渲染到目标缓冲区（dma-buf 的 mmap 地址）
    virtual void Render(void* dst) = 0;
    // 设置配色模式（默认实现忽略，自定义 renderer 可不实现）
    virtual void SetRenderMode(RenderMode /*mode*/) {}
    // 设置亮度增益倍数（默认实现忽略，范围 1~16）
    virtual void SetBrightness(int /*b*/) {}
};

// 厂商 SDK 抽象接口：用户实现具体 SDK 绑定
// 典型实现：在 OpenEventStream 中初始化设备，在 PollEvents 中调用 SDK 读取事件
class IDvsSdk {
public:
    virtual ~IDvsSdk() = default;
    // 打开设备并初始化 SDK（返回传感器分辨率）
    virtual bool Open(int& out_width, int& out_height) = 0;
    // 轮询一批事件（非阻塞，返回事件数；0 表示无事件）
    // out_events 返回内部缓冲区视图（所有权归实现方），避免整批拷贝到调用方缓冲。
    // 指针在下一次 PollEvents 调用前有效；调用方可只读或原地修改，但不得释放。
    virtual size_t PollEvents(DvsEvent** out_events) = 0;
    // 关闭设备
    virtual void Close() = 0;

    // SDK 统计信息（带宽、事件率），由 SDK 回调更新
    // 返回 false 表示 SDK 不支持统计
    struct StatInfo {
        uint64_t bandwidth_byte = 0;  // 带宽（字节/秒）
        uint64_t events_count   = 0;  // 事件率（事件数/秒）
    };
    virtual bool GetStatistic(StatInfo& out) { (void)out; return false; }

    // 获取累计丢弃事件数（缓冲区满时丢弃的旧事件）
    // 返回 false 表示 SDK 无丢弃统计
    virtual bool GetDroppedCount(uint64_t& out) { (void)out; return false; }

    // 获取异步缓冲区中尚未消费的事件数（backlog）
    // 返回 false 表示 SDK 无内部缓冲（如同步模式）
    virtual bool GetAvailableEvents(size_t& out) { (void)out; return false; }

    // 录制原始数据流到 raw 文件（可选实现）
    // 典型实现：调用 DvsCamera::startRecording/stopRecording
    // 默认空实现，MockDvsSdk/DummyDvsSdk 不需要录制
    virtual void SetRecording(bool /*enabled*/, const std::string& /*path*/) {}
};

// DVS 采集配置
struct DvsConfig {
    int         width       = 1280;     // 传感器分辨率（SDK Open 后可能更新）
    int         height      = 720;
    int         fps         = 30;       // 渲染输出帧率
    PixelFmt    out_format  = PixelFmt::BGR888;  // 渲染输出格式
    int         pool_size   = 4;        // dma-buf 池大小
    size_t      event_batch = 65536;    // 已废弃：保留仅为兼容旧配置，限流请改用 max_buffer_events
    std::string output_mode = "rendered";  // 输出模式: rendered(可视化) / raw_map(算法用)
    RenderMode  render_mode = RenderMode::RED_GREEN;  // 渲染配色（仅 BGR888 生效）
    int         render_brightness = 8;  // 渲染亮度增益（1~32，默认8，越大越亮越饱和）
    std::string vid;                    // USB Vendor ID（16进制字符串如 "046d"，USB 断流重置定位用）
    std::string pid;                    // USB Product ID（16进制字符串如 "0825"，USB 断流重置定位用）
    double      event_rate_threshold = 0.0;  // 事件率阈值(MEv/s)；>0 时低于此值视为无数据触发重连
    // === 矩阵变换（DVS→IR 事件坐标正向映射） ===
    // 启用后：Accumulate 前对每个事件 (x,y) 做 3x3 矩阵变换，
    // 画布/dma-buf/下游全部切换为 IR 输出尺寸，保持零拷贝、不引入 OpenCV
    bool        enable_transform = false;  // 是否启用矩阵变换
    std::string calib_path;                // 标定 JSON 路径（格式同 dvs_transform_cpp: direction/matrix/dvs_size/ir_size）
};

// DVS→IR 3x3 透视变换参数（正向映射：事件坐标空间变换）
struct DvsTransform {
    double m[3][3] = {{1,0,0},{0,1,0},{0,0,1}};  // DVS→IR 正向矩阵
    int    dvs_w   = 0;  // 标定 DVS 输入宽（校验用）
    int    dvs_h   = 0;  // 标定 DVS 输入高（校验用）
    int    out_w   = 0;  // IR 输出宽度
    int    out_h   = 0;  // IR 输出高度
};

class DvsCapture : public IVideoSource {
public:
    DvsCapture();
    ~DvsCapture();

    void SetLogTag(const std::string& tag) { log_tag_ = tag; }

    // 注入厂商 SDK 实例（必须在 Open 前调用）
    void SetSdk(std::unique_ptr<IDvsSdk> sdk);

    // 注入自定义事件渲染器（可选，默认使用 BGR 伪彩色渲染）
    void SetRenderer(std::unique_ptr<IEventRenderer> renderer);

    // 配置参数
    void SetConfig(const DvsConfig& cfg);

    // 配置重连/超时参数（Open 前调用，可选；缺省用内置默认值）
    //   strategy           : "auto"/"sdk"(源内自愈) 或 "reboot"(检测到断连直接系统重启)
    //   no_event_threshold : 连续无事件帧数阈值，超过触发重连
    //   max_reconnect      : 源内自愈次数上限（超过则退出线程，交由 watchdog 重建）
    //   reconnect_delay_s  : 重连基础延迟(s)（strategy="reboot" 时不生效）
    void SetReconnectParams(const std::string& strategy, int no_event_threshold,
                            int max_reconnect, int reconnect_delay_s) {
        strategy_           = (strategy == "reboot") ? Strategy::kReboot : Strategy::kSdk;
        no_event_threshold_ = std::max(1, no_event_threshold);
        max_reconnect_      = std::max(0, max_reconnect);
        reconnect_delay_s_  = std::max(0, reconnect_delay_s);
    }

    // === IVideoSource 接口 ===
    bool Open() override;
    bool Start(BlockingQueue<Frame>* out_queue) override;
    void Stop() override;
    const FrameInfo& GetFrameInfo() const override { return info_; }
    void SetWatchdogFeed(std::function<void()> cb) override { watchdog_feed_ = std::move(cb); }

    // === 检测门控扩展 ===
    // 设置检测帧输出队列：CaptureLoop 每帧同时喂入此队列(非阻塞,满则丢)
    void SetDetectionQueue(BlockingQueue<Frame>* q) override { det_queue_ = q; }
    // 设置推流门控：true=向 cap_queue Push(推流)，false=跳过 Push(下游 idle)
    void SetStreamGate(std::atomic<bool>* gate) override { stream_gate_ = gate; }

private:
    void CaptureLoop();

    // 渲染线程：从任务队列取冻结槽，完成 Render + 输出帧，再 Reset 释放槽
    void RenderLoop();
    // 组装并投递一帧到检测队列/推流队列；返回 false 表示下游已停止
    bool EmitFrame(const std::shared_ptr<DmaBuffer>& buf, uint64_t pts,
                   bool has_stat, uint32_t event_count);

    // 获取一个空闲的渲染目标 buffer
    std::shared_ptr<DmaBuffer> AcquireBuffer();
    void ReleaseBuffer(int fd);

    // SDK 重连：USB 软件重置 → Close → 等待 → 重新 Open
    // 返回 true 表示重连成功
    bool ReconnectSdk();

    // USB 软件重置：通过 VID/PID 反查 USB 设备路径，写 authorized 0→1
    // 与 VideoCapture::ResetUsbDevice 原理相同，但通过 VID/PID 查找而非 V4L2 设备节点
    bool ResetUsbDevice();

    // 通过 VID/PID 查找 USB sysfs 路径
    // 遍历 /sys/bus/usb/devices/*/idVendor 和 idProduct，匹配目标 VID:PID
    std::string FindUsbSysPathByVidPid(const std::string& target_vid,
                                        const std::string& target_pid);

    // 读取 sysfs 文件内容（单行，去尾部空白）
    static std::string ReadSysFile(const std::string& path);

    DvsConfig                            cfg_;
    FrameInfo                            info_;
    std::unique_ptr<IDvsSdk>             sdk_;
    std::unique_ptr<IEventRenderer>      renderer_;

    // 重连策略
    enum class Strategy { kSdk, kReboot };
    Strategy strategy_               = Strategy::kSdk;

    // SDK 重连状态
    int     no_event_frames_    = 0;     // 连续无事件帧数
    int     reconnect_count_    = 0;      // SDK 重连尝试次数
    int     low_bw_count_       = 0;      // 带宽过低连续次数(每3s统计一次,5次=15s)
    // 陈旧缓存检测：断连后 GetStatistic 返回最后缓存值，计数不再增长
    // 停滞按"连续时长(秒)"判定，任何有事件的帧都会清零，保证停滞必须连续
    uint64_t last_events_count_  = 0;      // 上一帧 SDK 统计事件计数
    bool     stat_stall_active_  = false;  // 是否正在累计停滞时长
    std::chrono::steady_clock::time_point stat_stall_begin_{};  // 停滞计时起点
    double   stat_stall_s_       = 0.0;    // 当前已连续停滞秒数（判定与日志用）
    double   stat_stall_timeout_s_ = 2.0;  // 停滞判定阈值(s)：连续停滞达到它才触发
    // 可配置的重连/超时参数（默认值；由 SetReconnectParams 覆盖）
    int     no_event_threshold_  = 150;  // 连续无事件帧数阈值（150帧 ≈ 3s@50fps）
    int     max_reconnect_       = 3;     // 最大 SDK 重连次数
    int     reconnect_delay_s_   = 2;     // 重连基础延迟(s)，实际 = base + 已重试次数

    // === 矩阵变换（DVS→IR 事件坐标正向映射） ===
    // 加载标定 JSON（格式同 dvs_transform_cpp）；校验 dvs_size 与传感器尺寸一致
    bool LoadTransform(const std::string& path);
    // 对事件批次做正向坐标变换（原位压缩，返回有效事件数；越界/退化事件丢弃）
    size_t ApplyTransform(DvsEvent* events, size_t count);
    bool          transform_enabled_ = false;
    DvsTransform  transform_;

    // dma-buf 池（预分配 + mmap，循环复用）
    struct PoolEntry {
        std::unique_ptr<MappedDmaBuffer> buf;
        bool in_use = false;
    };
    std::vector<PoolEntry>   pool_;
    std::mutex               pool_mtx_;

    // 引用计数化的归还器：解耦 DvsCapture 对象生命周期
    // Stop()/析构后 alive=false，后续 DmaBuffer 析构时跳过 ReleaseBuffer，
    // 避免 use-after-free（编码线程可能还持有 DmaBuffer shared_ptr）
    struct PoolReleaser {
        DvsCapture*         owner = nullptr;
        int                 fd = -1;
        std::atomic<bool>   alive{true};
    };
    std::vector<std::shared_ptr<PoolReleaser>> releasers_;

    // === 双累积器 + 渲染线程 ===
    // 默认渲染器创建两份实例：采集线程累积到 active 槽，渲染线程渲染冻结槽，
    // 使 Render 不再占用事件轮询时间。注入自定义渲染器时退回单线程路径。
    struct RenderJob {
        int                        slot = 0;
        std::shared_ptr<DmaBuffer> buf;
        uint64_t                   pts = 0;
        bool                       has_stat = false;
        uint32_t                   event_count = 0;
    };

    std::unique_ptr<IEventRenderer> renderers_[2];
    int                 active_slot_    = 0;
    bool                double_buffer_  = false;

    std::thread              render_thread_;
    std::mutex               render_mtx_;
    std::condition_variable  render_cv_;       // 通知渲染线程有新任务
    std::condition_variable  render_free_cv_;  // 通知采集线程某槽已空
    std::deque<RenderJob>    render_jobs_;
    bool                     slot_free_[2] = {true, true};
    bool                     render_stop_  = false;
    std::atomic<bool>        downstream_stopped_{false};
    std::atomic<uint64_t>    stat_render_us_{0};
    std::atomic<uint64_t>    stat_sync_us_{0};
    std::atomic<uint64_t>    stat_render_frames_{0};

    std::thread              thread_;
    std::atomic<bool>        running_{false};
    BlockingQueue<Frame>*    out_queue_ = nullptr;
    std::string              log_tag_ = "DVS";

    std::function<void()>    watchdog_feed_;

    // === 检测门控成员 ===
    BlockingQueue<Frame>*    det_queue_   = nullptr;  // 检测帧输出队列(可选)
    std::atomic<bool>*       stream_gate_ = nullptr;  // 推流门控(可选)
};

// === 默认事件渲染器：BGR 伪彩色 ===
// 配色模式（通过 SetRenderMode 切换，仅 BGR888 输出生效）：
//   RED_GREEN  : 纯黑底 + 鲜艳红/绿（多通道饱和度，高对比度）
//   BLUE_WHITE : 石板灰蓝底 + 同色系增量
//   GRAY       : 黑底 + 灰度 |v|
//   GRAY_REVERSE: 中灰底 + 正事件白 + 负事件黑
//   DARK       : 纯黑底 + 正事件白 + 负事件亮蓝（多通道饱和度）
// 每帧独立：Render 后 Reset 完全清空累积器，无跨帧残影
//
// 性能优化：脏行跟踪
//   Accumulate 记录本帧事件覆盖的行范围 [dirty_min_y_, dirty_max_y_]
//   Render 只渲染脏行区域的非零像素，非脏行保持零值跳过
//   低事件率时性能提升可达 10-100 倍
class DefaultBgrRenderer : public IEventRenderer {
public:
    void Init(int width, int height, PixelFmt fmt) override;
    void Reset() override;
    void Accumulate(const DvsEvent* events, size_t count) override;
    void Render(void* dst) override;
    void SetRenderMode(RenderMode mode) override { mode_ = mode; lut_dirty_ = true; }
    void SetBrightness(int b) { brightness_ = std::max(1, std::min(32, b)); lut_dirty_ = true; }

private:
    void RebuildLut();  // 按 mode_/brightness_ 重建 LUT(仅 dirty 时调用)

    int         w_ = 0, h_ = 0;
    PixelFmt    fmt_ = PixelFmt::BGR888;
    RenderMode  mode_ = RenderMode::RED_GREEN;
    int         brightness_ = 8;
    std::vector<int8_t> accum_;
    int dirty_min_y_ = 0x7FFFFFFF;
    int dirty_max_y_ = -1;

    // LUT 缓存:仅依赖 mode_ 与 brightness_,dirty 时重建
    // 标量 fallback 路径使用;NEON 算术路径不查表
    uint8_t b_lut_[256] = {};
    uint8_t g_lut_[256] = {};
    uint8_t r_lut_[256] = {};
    bool    lut_dirty_ = true;
};

// === Mock DVS SDK（模拟事件源） ===
// 用于验证工程代码是否存在 CMA 泄漏：
//   1. 不依赖真实 DVS 硬件和 SDK
//   2. 按指定事件率（默认 9M events/s）产生随机事件
//   3. 通过 config.json "dvs.mock": true 启用
//
// 验证方法：
//   - 启用 mock 模式运行，观察 CMA 消耗 vs process dma-buf
//   - 如果 CMA 消耗 ≈ process dma-buf（约 30MB），说明工程无泄漏
//   - 如果 CMA 消耗 >> process dma-buf，说明有外部泄漏（SDK/内核）
class MockDvsSdk : public IDvsSdk {
public:
    MockDvsSdk(int width, int height, int target_events_per_sec = 9000000)
        : width_(width), height_(height), target_eps_(target_events_per_sec) {}

    bool Open(int& out_width, int& out_height) override {
        out_width  = width_;
        out_height = height_;
        last_call_ = std::chrono::steady_clock::now();
        return true;
    }

    size_t PollEvents(DvsEvent** out_events) override {
        auto now = std::chrono::steady_clock::now();
        auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            now - last_call_).count();
        last_call_ = now;

        // 根据时间间隔计算应产生的事件数（上限 1M，避免长时间未轮询时暴涨）
        size_t target = (size_t)((double)target_eps_ * elapsed_us / 1000000.0);
        size_t count = std::min(target, (size_t)1 << 20);

        // 产生随机事件（位置随机，极性随机）
        buf_.resize(count);
        for (size_t i = 0; i < count; ++i) {
            buf_[i].x = rand() % width_;
            buf_[i].y = rand() % height_;
            buf_[i].polarity = rand() % 2;  // 0/1, 与 SDK 一致
            buf_[i].timestamp = last_ts_++;
        }
        *out_events = buf_.data();
        return count;
    }

    void Close() override {}

    bool GetStatistic(StatInfo& out) override {
        out.events_count = target_eps_;
        out.bandwidth_byte = (uint64_t)target_eps_ * 16;  // 每事件约 16 字节
        return true;
    }

    bool GetDroppedCount(uint64_t& out) override {
        out = 0;  // Mock 模式无缓冲区，不丢事件
        return true;
    }

private:
    int width_;
    int height_;
    int target_eps_;
    uint64_t last_ts_ = 0;
    std::chrono::steady_clock::time_point last_call_;
    std::vector<DvsEvent> buf_;  // 内部事件缓冲，PollEvents 返回其视图
};

#endif // VIDEO_PIPELINE_DVS_CAPTURE_H
