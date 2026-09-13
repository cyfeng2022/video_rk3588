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

#include "rk_mpi.h"          // MppCtx, MppApi
#include "rk_venc_cfg.h"     // MppEncCfg
#include "mpp_buffer.h"      // MppBufferGroup

// 编码配置参数
struct EncoderConfig {
    int     width       = 1920;
    int     height      = 1080;
    int     fps         = 30;
    int     gop         = 60;       // GOP 长度
    int     bitrate     = 4000000;  // 目标码率（bps）
    int     rc_mode     = 0;        // 0=CBR, 1=VBR
    int     profile     = 100;      // H264: 66=Baseline, 77=Main, 100=High
    int     level       = 41;       // H264 level 4.1
    int     qp_init     = 26;       // 初始 QP
    bool    low_latency = false;    // 低延迟模式（无 B 帧）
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

    // 请求下一帧为关键帧
    void ForceKeyFrame();

private:
    void EncodeLoop();
    bool ConfigureEncoder();
    void GetSpsPps();

    EncoderConfig                cfg_;
    FrameInfo                    frame_info_;     // 输入帧信息

    MppCtx                       ctx_       = nullptr;
    MppApi*                      mpi_       = nullptr;
    MppEncCfg                    enc_cfg_   = nullptr;
    MppBufferGroup               buf_group_ = nullptr;

    std::shared_ptr<uint8_t>     sps_pps_;        // SPS/PPS 数据
    size_t                       sps_pps_size_ = 0;

    std::thread                  thread_;
    std::atomic<bool>            running_{false};
    std::atomic<bool>            force_keyframe_{false};
    BlockingQueue<Frame>*        in_queue_  = nullptr;
    BlockingQueue<EncPacket>*    out_queue_ = nullptr;

    // 性能统计
    uint64_t                     stat_encode_us_ = 0;
    uint64_t                     stat_frames_ = 0;
    std::chrono::steady_clock::time_point stat_last_;
    std::string                  log_tag_ = "MPP";
};

#endif // VIDEO_PIPELINE_MPP_ENCODER_H
