/*
 * MPPEncoder.cpp - MPP 硬件 H.264 编码实现
 * 调用 Rockchip MPP API 进行硬件编码，通过 mpp_buffer_import 导入 dma-buf 零拷贝。
 */
#include "MPPEncoder.h"
#include "Logger.h"

#include <cstdlib>
#include <cstring>
#include <cstdio>

#include "rk_mpi.h"
#include "mpp_buffer.h"
#include "mpp_frame.h"
#include "mpp_packet.h"
#include "mpp_err.h"
#include "rk_venc_cmd.h"
#include "rk_venc_cfg.h"
#include "rk_mpi_cmd.h"
#include "mpp_log.h"

MPPEncoder::MPPEncoder() {}

MPPEncoder::~MPPEncoder() {
    Stop();
    if (buf_group_) mpp_buffer_group_put(buf_group_);
    if (enc_cfg_)   mpp_enc_cfg_deinit(enc_cfg_);
    if (ctx_)       mpp_destroy(ctx_);
}

bool MPPEncoder::Init(const EncoderConfig& cfg) {
    cfg_ = cfg;
    frame_info_.width = cfg.width;
    frame_info_.height = cfg.height;
    frame_info_.format = PixelFmt::NV12;
    // MPP 编码输入 stride 对齐要求：hor_stride 16字节对齐，ver_stride 16对齐
    frame_info_.stride_w = AlignUp(cfg.width, 16);
    frame_info_.stride_h = AlignUp(cfg.height, 16);

    MPP_RET ret = MPP_OK;

    // 1. 创建 MPP 上下文
    ret = mpp_create(&ctx_, &mpi_);
    if (ret != MPP_OK) {
        LOG_ERROR("mpp_create failed: {}", ret);
        return false;
    }

    // 2. 初始化为 H.264 编码器
    ret = mpp_init(ctx_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if (ret != MPP_OK) {
        LOG_ERROR("mpp_init ENC AVC failed: {}", ret);
        return false;
    }

    // 3. 配置编码参数
    if (!ConfigureEncoder()) return false;

    // 4. 创建 buffer group（用于 import 外部 dma-buf）
    ret = mpp_buffer_group_get_internal(&buf_group_, MPP_BUFFER_TYPE_ION);
    if (ret != MPP_OK) {
        LOG_ERROR("mpp_buffer_group_get failed: {}", ret);
        return false;
    }

    mpp_log("MPP H.264 encoder initialized: %dx%d@%d %dkbps",
            cfg.width, cfg.height, cfg.fps, cfg.bitrate / 1000);
    return true;
}

bool MPPEncoder::ConfigureEncoder() {
    MPP_RET ret = mpp_enc_cfg_init(&enc_cfg_);
    if (ret != MPP_OK) {
        LOG_ERROR("mpp_enc_cfg_init failed");
        return false;
    }

    // 默认配置
    mpi_->control(ctx_, MPP_ENC_SET_CFG, enc_cfg_);

    // === prep: 图像准备配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:width", cfg_.width);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:height", cfg_.height);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:hor_stride", frame_info_.stride_w);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:ver_stride", frame_info_.stride_h);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:format", (RK_S32)MPP_FMT_YUV420SP);

    // === rc: 码率控制配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:mode", cfg_.rc_mode);  // 0=CBR, 1=VBR
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_num", cfg_.fps);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_num", cfg_.fps);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:gop", cfg_.gop);

    // 码率
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_target", cfg_.bitrate);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_max", cfg_.bitrate * 3 / 2);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_min", cfg_.bitrate / 2);

    // QP 范围
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_init", cfg_.qp_init);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min", 10);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max", 51);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min_i", 10);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max_i", 51);

    // === codec: H.264 编解码器配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "codec:type", MPP_VIDEO_CodingAVC);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:profile", cfg_.profile);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:level", cfg_.level);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_en", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_idc", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:trans8x8", 1);

    if (cfg_.low_latency) {
        // 低延迟：无 B 帧，仅 I/P
        mpp_enc_cfg_set_s32(enc_cfg_, "h264:qp_init", cfg_.qp_init);
    }

    // 应用配置
    ret = mpi_->control(ctx_, MPP_ENC_SET_CFG, enc_cfg_);
    if (ret != MPP_OK) {
        LOG_ERROR("MPP_ENC_SET_CFG failed: {}", ret);
        return false;
    }

    // === 设置 header 输出模式：每个 IDR 帧自带 SPS/PPS（便于实时流接入）===
    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    mpi_->control(ctx_, MPP_ENC_SET_HEADER_MODE, &header_mode);

    // 获取 SPS/PPS（用于初始化时发送给客户端）
    GetSpsPps();
    return true;
}

void MPPEncoder::GetSpsPps() {
    // 通过 header mode ONLY_SEQ 获取一次 SPS/PPS
    MppPacket packet = nullptr;
    MPP_RET ret = mpi_->control(ctx_, MPP_ENC_GET_HDR_SYNC, &packet);
    if (ret != MPP_OK || packet == nullptr) {
        LOG_WARN("MPP_ENC_GET_HDR_SYNC failed, fallback to each-idr");
        return;
    }
    void*   ptr  = mpp_packet_get_pos(packet);
    size_t  len  = mpp_packet_get_length(packet);
    if (ptr && len > 0) {
        sps_pps_ = std::shared_ptr<uint8_t>(
            (uint8_t*)std::malloc(len),
            [](uint8_t* p) { std::free(p); });
        std::memcpy(sps_pps_.get(), ptr, len);
        sps_pps_size_ = len;
    }
    mpp_packet_deinit(&packet);
}

void MPPEncoder::ForceKeyFrame() {
    force_keyframe_.store(true);
}

bool MPPEncoder::Start(BlockingQueue<Frame>* in_queue,
                       BlockingQueue<EncPacket>* out_queue) {
    in_queue_ = in_queue;
    out_queue_ = out_queue;
    running_ = true;
    thread_ = std::thread(&MPPEncoder::EncodeLoop, this);
    return true;
}

void MPPEncoder::Stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
}

// 判断 H.264 码流是否包含 IDR 帧（关键帧）
// MPP 设置 HEADER_MODE_EACH_IDR 后，IDR 帧的码流为 SPS(7)+PPS(8)+IDR(5)，
// 需要遍历所有 NAL 单元，不能只看第一个。
static bool IsIdrFrame(const uint8_t* data, size_t size) {
    const uint8_t* end = data + size;
    const uint8_t* p = data;

    while (p + 4 < end) {
        // 查找 NAL 起始码 (00 00 00 01 或 00 00 01)
        size_t skip;
        if (p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) {
            skip = 4;
        } else if (p[0] == 0 && p[1] == 0 && p[2] == 1) {
            skip = 3;
        } else {
            p++;
            continue;
        }

        const uint8_t* nal = p + skip;
        if (nal >= end) break;

        int nal_type = nal[0] & 0x1F;
        if (nal_type == 5)  // IDR slice
            return true;

        // 跳到下一个起始码位置
        p = nal + 1;
    }
    return false;
}

void MPPEncoder::EncodeLoop() {
    // SPS/PPS 已通过 HEADER_MODE_EACH_IDR 内嵌于每个 IDR 帧，无需单独发送
    stat_last_ = std::chrono::steady_clock::now();

    while (running_) {
        Frame frame;
        if (!in_queue_->Pop(frame, 1000)) {
            continue;  // 超时，重新检查 running_
        }
        if (frame.eos) {
            EncPacket pkt;
            pkt.eos = true;
            out_queue_->Push(std::move(pkt));
            break;
        }

        // 请求关键帧
        if (force_keyframe_.exchange(false)) {
            mpi_->control(ctx_, MPP_ENC_SET_IDR_FRAME, nullptr);
        }

        auto enc_t0 = std::chrono::steady_clock::now();

        // 1. 导入 dma-buf 到 MPP（零拷贝）
        MppBufferInfo buf_info{};
        buf_info.type = MPP_BUFFER_TYPE_EXT_DMA;
        buf_info.fd   = frame.buf->fd;
        buf_info.size = frame.buf->size;
        buf_info.ptr  = nullptr;

        MppBuffer mpp_buf = nullptr;
        MPP_RET ret = mpp_buffer_import(&mpp_buf, &buf_info);
        if (ret != MPP_OK || mpp_buf == nullptr) {
            LOG_ERROR("mpp_buffer_import failed: {}", ret);
            continue;
        }

        // 2. 构造编码输入帧
        MppFrame mpp_frame = nullptr;
        mpp_frame_init(&mpp_frame);
        mpp_frame_set_width(mpp_frame, frame_info_.width);
        mpp_frame_set_height(mpp_frame, frame_info_.height);
        mpp_frame_set_hor_stride(mpp_frame, frame_info_.stride_w);
        mpp_frame_set_ver_stride(mpp_frame, frame_info_.stride_h);
        mpp_frame_set_fmt(mpp_frame, MPP_FMT_YUV420SP);
        mpp_frame_set_buffer(mpp_frame, mpp_buf);
        mpp_frame_set_pts(mpp_frame, (RK_S64)frame.pts);
        mpp_frame_set_buf_size(mpp_frame, frame.buf->size);

        // 3. 异步提交编码（非阻塞，硬件在后台编码）
        ret = mpi_->encode_put_frame(ctx_, mpp_frame);
        mpp_frame_deinit(&mpp_frame);  // put 后编码器持有自己的引用，可安全释放
        if (ret != MPP_OK) {
            LOG_ERROR("encode_put_frame failed: {}", ret);
            mpp_buffer_put(mpp_buf);
            continue;
        }

        // 4. 获取编码结果（循环获取，处理一帧可能输出多个 packet 的情况）
        MppPacket packet = nullptr;
        while (mpi_->encode_get_packet(ctx_, &packet) == MPP_OK && packet != nullptr) {
            void*  data_ptr = mpp_packet_get_pos(packet);
            size_t data_len = mpp_packet_get_length(packet);

            if (data_ptr && data_len > 0) {
                // 拷贝码流数据（packet 会被释放，需拷贝出来）
                // SPS/PPS 已内嵌于 IDR 帧（HEADER_MODE_EACH_IDR），无需单独发送
                EncPacket pkt;
                pkt.data = std::shared_ptr<uint8_t>(
                    (uint8_t*)std::malloc(data_len),
                    [](uint8_t* p) { std::free(p); });
                std::memcpy(pkt.data.get(), data_ptr, data_len);
                pkt.size = data_len;
                pkt.pts  = frame.pts;
                pkt.keyframe = IsIdrFrame((const uint8_t*)data_ptr, data_len);
                out_queue_->Push(std::move(pkt), 1000);
            }
            mpp_packet_deinit(&packet);
            packet = nullptr;
        }

        // 5. 释放 buffer（编码已完成）
        mpp_buffer_put(mpp_buf);

        auto enc_t1 = std::chrono::steady_clock::now();
        stat_encode_us_ += std::chrono::duration_cast<std::chrono::microseconds>(enc_t1 - enc_t0).count();
        stat_frames_++;

        // 每3秒输出耗时统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            LOG_INFO("[{}] MPP stats: {} fps, encode={}ms (avg={}us/frame)",
                     log_tag_, stat_frames_,
                     stat_encode_us_ / 1000.0,
                     stat_frames_ > 0 ? stat_encode_us_ / stat_frames_ : 0);
            stat_frames_ = 0;
            stat_encode_us_ = 0;
            stat_last_ = now;
        }
    }
}
