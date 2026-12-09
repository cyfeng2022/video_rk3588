/*
 * MPPEncoder.h - MPP 硬件 H.264 编码类
 * 接收 NV12 dma-buf 帧，调用 Rockchip MPP 进行硬件 H.264 编码，
 * 输出 H.264 码流包。通过 mpp_buffer_import 导入 dma-buf 实现零拷贝。
 */
#ifndef VIDEO_PIPELINE_MPP_ENCODER_H
#define VIDEO_PIPELINE_MPP_ENCODER_H

#include "common.h"
#include <thread>
#include <atomic>
#include <unordered_map>

#include "rk_mpi.h"          // MppCtx, MppApi
#include "mpp_packet.h"      // MppPacket（零拷贝输出包装）
#include "rk_venc_cfg.h"     // MppEncCfg
#include "mpp_buffer.h"      // MppBuffer / MppBufferGroup

// 编码配置参数
struct EncoderConfig {
    int     width       = 1920;
    int     height      = 1080;
    int     fps         = 30;
    int     gop         = 60;       // GOP 长度
    int     bitrate     = 4000000;  // 目标码率（bps）
    int     rc_mode     = 0;        // 0=VBR, 1=CBR, 2=FIXQP, 3=AVBR
    int     profile     = 100;      // H264: 66=Baseline, 77=Main, 100=High
    int     level       = 41;       // H264 level 4.1
    int     qp_init     = 26;       // 初始 QP
    bool    low_latency = false;    // 保留字段：MPP 默认单参考无 B 帧，已是低延迟结构
};

class MPPEncoder {
public:
    MPPEncoder();
    ~MPPEncoder();

    void SetLogTag(const std::string& tag) { log_tag_ = tag; }

    // 初始化编码器
    bool Init(const EncoderConfig& cfg);

    // 启动编码线程
    bool Start(BlockingQueue<Frame>* in_queue,
               BlockingQueue<EncPacket>* out_queue);

    void Stop();

    // 等待编码线程处理完 EOS（flush）后自然退出（优雅停机）。
    // 返回 false 表示超时，调用方应继续 Stop() 强制中断。
    bool WaitFinished(int timeout_ms);

    // 请求下一帧为关键帧
    void ForceKeyFrame();

private:
    void EncodeLoop();
    bool ConfigureEncoder();

    // 按 fd 缓存导入的 MppBuffer（RGA 输出 fd 池固定，避免每帧 import/put）
    MppBuffer GetImportedBuffer(int fd, size_t size);
    void ReleaseBufferCache();

    // 将 MPP 输出 packet 转成 EncPacket 并推入输出队列。
    // 所有权转移：返回后调用方不得再 deinit 该 packet。
    // 返回 false 表示下游已停止。
    bool EmitPacket(MppPacket packet, uint64_t fallback_pts);

    // 送 EOS 帧给编码器并排空剩余 packet
    void FlushEncoder();
    // 向下游转发 EOS（有界等待，避免 Stop 永久阻塞）
    void PushEosPacket();

    EncoderConfig                cfg_;
    FrameInfo                    frame_info_;     // 输入帧信息

    MppCtx                       ctx_       = nullptr;
    MppApi*                      mpi_       = nullptr;
    MppEncCfg                    enc_cfg_   = nullptr;

    // 输入 dma-buf 导入缓存（仅在编码线程访问，Stop 后析构时统一释放）
    std::unordered_map<int, MppBuffer> buf_cache_;

    std::thread                  thread_;
    std::atomic<bool>            running_{false};
    std::atomic<bool>            finished_{true};   // 线程是否已退出（未启动时为 true）
    std::atomic<bool>            force_keyframe_{false};
    BlockingQueue<Frame>*        in_queue_  = nullptr;
    BlockingQueue<EncPacket>*    out_queue_ = nullptr;

    // 性能统计
    uint64_t                     stat_encode_us_ = 0;        // 编码路径（不含 import/背压）
    uint64_t                     stat_import_us_ = 0;        // dma-buf import
    uint64_t                     stat_backpressure_us_ = 0;  // 输出队列背压等待
    uint64_t                     stat_frames_ = 0;
    uint64_t                     invalid_frame_count_ = 0;
    uint64_t                     import_fail_count_ = 0;
    std::chrono::steady_clock::time_point stat_last_;
    std::string                  log_tag_ = "MPP";
};

#endif // VIDEO_PIPELINE_MPP_ENCODER_H
