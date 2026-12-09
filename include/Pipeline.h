/*
 * Pipeline.h - 流水线管理类
 * 串联 数据源 → RGA转换 → MPP编码 → 网络发送 四个阶段，
 * 通过线程安全队列连接，实现多线程并行流水线以保障实时性。
 *
 * 数据源通过 IVideoSource 抽象接口注入，支持：
 *   - VideoCapture: 标准 V4L2 摄像头（YUYV/BGR）
 *   - DvsCapture:   DVS 事件相机（厂商 SDK + 事件渲染）
 */
#ifndef VIDEO_PIPELINE_PIPELINE_H
#define VIDEO_PIPELINE_PIPELINE_H

#include "common.h"
#include "IVideoSource.h"
#include "DvsCapture.h"   // DvsConfig（PipelineConfig.dvs_cfg 需要）
#include "RGAConverter.h"
#include "MPPEncoder.h"
#include "IStreamSender.h"
#include <vector>
#include "StreamSender.h"
#include "GstSender.h"
#include <functional>

// 数据源类型
enum class SourceType {
    V4L2_CAMERA,    // 标准 Linux 摄像头
    DVS_CAMERA,     // DVS 事件相机
};

// Transport 枚举定义在 StreamSender.h 中（避免循环依赖）

// 流水线配置
struct PipelineConfig {
    // 通道名称（用于日志标识，如 "usb_camera"、"dvs_camera"）
    std::string name        = "ch";

    // 数据源类型
    SourceType source_type = SourceType::V4L2_CAMERA;

    // V4L2 摄像头配置
    std::string device    = "/dev/video0";
    int     cap_width     = 1920;
    int     cap_height    = 1080;
    int     cap_fps       = 30;
    PixelFmt cap_format   = PixelFmt::YUYV;

    // DVS 事件相机配置
    DvsConfig dvs_cfg     {};

    // 编码
    int     bitrate       = 4000000;
    int     gop           = 60;
    int     profile       = 100;     // 66=Baseline, 77=Main, 100=High
    int     level         = 41;      // H.264 Level ×10 (41 = 4.1)
    int     rc_mode       = 0;       // 0=CBR, 1=VBR
    int     qp_init       = 26;      // 初始 QP (10-51)
    bool    low_latency   = true;    // 低延迟模式（无 B 帧）

    // 网络
    std::string server_ip  = "192.168.1.100";
    std::string server_ip2;                 // 兼容字段：镜像目标（= servers[1]）
    std::vector<std::string> servers;        // 推流目标（1..N，优先于 server_ip/server_ip2）
    int     server_port    = 8080;
    Transport transport   = Transport::TCP;  // 传输协议: TCP / UDP
    // 发送后端：socket=自研私有协议；gst=GStreamer RTP/UDP（标准播放器可拉流）
    std::string backend   = "socket";

    // 队列容量（控制延迟与内存）
    // 值越小延时越低：1=流水线同步（~40ms延时），2=平衡（~70ms），10=默认（~330ms）
    // 增大队列容量防止快速运动时 buffer 耗尽导致的帧丢失
    int     queue_cap     = 10;
};

class Pipeline {
public:
    Pipeline();
    ~Pipeline();

    // 注入外部数据源（可选，不注入则按 source_type 内部创建）
    void SetVideoSource(std::unique_ptr<IVideoSource> source);

    // 两阶段启动：
    //   Prepare       - Open + 各模块 Init + 启动下游(sender/encoder/converter)，不启动采集线程
    //   StartSources  - 启动数据源采集线程（多通道可在同一时刻调用，保证首帧对齐）
    // 兼容用法：直接调用 Start() = Prepare() + StartSources()
    bool Prepare(const PipelineConfig& cfg);
    bool StartSources();
    bool Start(const PipelineConfig& cfg);
    void Stop();

    // 设置看门狗喂狗回调（传递给数据源）
    void SetWatchdogFeed(std::function<void()> cb) { watchdog_feed_ = std::move(cb); }

    bool IsRunning() const { return running_; }
    void ForceKeyFrame() { encoder_.ForceKeyFrame(); }

    // 暂停采集线程(不推 EOS,下游保持 idle 等待)
    // 用于检测门控:无目标时 V4L2 暂停采集,设备 fd 保持 open,下游 ~0 CPU
    // 恢复时调用 StartSources() 即可(已 Prepare 的通道)
    bool PauseSources();

private:
    PipelineConfig  cfg_;
    std::atomic<bool> running_{false};        // 采集线程是否在运行（Pause 后为 false）
    std::atomic<bool> prepared_{false};       // Prepare() 是否已成功完成
    std::atomic<bool> prepare_called_{false}; // Prepare 只允许调用一次（队列不可重建）
    std::atomic<bool> torn_down_{false};      // Stop 是否已完成，防止重复清理

    // Prepare 失败时逆序停止已启动的下游并关闭队列
    void AbortPrepare();

    // 数据源（由 SourceFactory 创建并经 SetVideoSource 注入）
    // Pipeline 不感知具体类型，仅持有 IVideoSource 抽象接口
    std::unique_ptr<IVideoSource> source_;
    IVideoSource* source_ptr_ = nullptr;   // Prepare 后保存数据源指针，StartSources 复用

    // 三个连接队列
    std::unique_ptr<BlockingQueue<Frame>>      cap_queue_;
    std::unique_ptr<BlockingQueue<Frame>>      nv12_queue_;
    std::unique_ptr<BlockingQueue<EncPacket>>  enc_queue_;

    // 下游处理模块
    RGAConverter   converter_;
    MPPEncoder     encoder_;
    std::unique_ptr<IStreamSender> sender_;   // 按 backend 在 Start 中实例化

    std::function<void()> watchdog_feed_;
};

#endif // VIDEO_PIPELINE_PIPELINE_H
