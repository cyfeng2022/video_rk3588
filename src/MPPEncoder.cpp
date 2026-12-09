/*
 * MPPEncoder.cpp - MPP 硬件 H.264 编码实现
 * 调用 Rockchip MPP API 进行硬件编码，通过 mpp_buffer_import 导入 dma-buf 零拷贝。
 */
#include "MPPEncoder.h"
#include "Logger.h"

#include <chrono>
#include <thread>

#include "rk_mpi.h"
#include "mpp_buffer.h"
#include "mpp_frame.h"
#include "mpp_packet.h"
#include "mpp_err.h"
#include "rk_venc_cmd.h"
#include "rk_venc_cfg.h"
#include "rk_mpi_cmd.h"

MPPEncoder::MPPEncoder() {}

MPPEncoder::~MPPEncoder() {
    Stop();
    // 先销毁 MPP 上下文（会回收编码器持有的帧引用），再释放缓存中的导入 buffer
    if (ctx_)     mpp_destroy(ctx_);
    if (enc_cfg_) mpp_enc_cfg_deinit(enc_cfg_);
    ReleaseBufferCache();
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
        LOG_ERROR("[{}] mpp_create failed: {}", log_tag_, ret);
        return false;
    }

    // 2. 初始化为 H.264 编码器
    ret = mpp_init(ctx_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if (ret != MPP_OK) {
        LOG_ERROR("[{}] mpp_init ENC AVC failed: {}", log_tag_, ret);
        return false;
    }

    // 3. 配置编码参数
    if (!ConfigureEncoder()) return false;

    LOG_INFO("[{}] MPP H.264 encoder initialized: {}x{}@{} {}kbps",
             log_tag_, cfg.width, cfg.height, cfg.fps, cfg.bitrate / 1000);
    return true;
}

bool MPPEncoder::ConfigureEncoder() {
    MPP_RET ret = mpp_enc_cfg_init(&enc_cfg_);
    if (ret != MPP_OK) {
        LOG_ERROR("[{}] mpp_enc_cfg_init failed", log_tag_);
        return false;
    }

    // === prep: 图像准备配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:width", cfg_.width);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:height", cfg_.height);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:hor_stride", frame_info_.stride_w);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:ver_stride", frame_info_.stride_h);
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:format", (RK_S32)MPP_FMT_YUV420SP);

    // === rc: 码率控制配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:mode", cfg_.rc_mode);  // 0=VBR, 1=CBR, 2=FIXQP, 3=AVBR
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_num", cfg_.fps);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_num", cfg_.fps);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:gop", cfg_.gop);

    // 码率
    // cbr 模式下 max/min 只需贴近 target（MPP 官方示例用 ±6%），
    // 给 1.5 倍浮动区间会让恒定码率形同虚设。
    // fixqp 模式官方完全不设 bps 上下限（码率只由 QP 和画面内容决定）。
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_target", cfg_.bitrate);
    if (cfg_.rc_mode == 1) {          // CBR：窄边界
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_max", cfg_.bitrate * 17 / 16);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_min", cfg_.bitrate * 15 / 16);
    } else if (cfg_.rc_mode == 0) {   // VBR：允许大幅浮动
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_max", cfg_.bitrate * 3 / 2);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_min", cfg_.bitrate / 2);
    } else if (cfg_.rc_mode == 3) {   // AVBR：按帧内运动量自适应，给足上下空间
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_max", cfg_.bitrate * 2);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_min", cfg_.bitrate / 3);
    }

    if (cfg_.rc_mode == 2) {
        // FIXQP：全程固定 QP，码率完全跟随画面内容变化。
        // 适用于 DVS 这类事件量脉冲式变化的源：静场景自然省码率，动场景不糊。
        // 官方要求 qp/qp_i/fqp 全部锁到同一个值，否则 MPP 仍会按范围自适应。
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_init",  cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min",   cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max",   cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min_i", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max_i", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_ip",    0);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:fqp_min_i", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:fqp_max_i", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:fqp_min_p", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:fqp_max_p", cfg_.qp_init);
    } else {
        // QP 范围
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_init", cfg_.qp_init);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min", 10);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max", 51);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min_i", 10);
        mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max_i", 51);
    }

    // === codec: H.264 编解码器配置 ===
    mpp_enc_cfg_set_s32(enc_cfg_, "codec:type", MPP_VIDEO_CodingAVC);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:profile", cfg_.profile);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:level", cfg_.level);
    // Baseline(66) 不支持 CABAC，与 trans8x8 同理需按 profile 判断
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_en", (cfg_.profile > 66) ? 1 : 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_idc", 0);
    // transform8x8 仅 High profile(100) 支持；Main(77)/Baseline(66) 下设置会被 MPP 判为非法并强制改回 0
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:trans8x8", (cfg_.profile >= 100) ? 1 : 0);

    // 应用配置（只应用一次，避免中间态配置覆盖）
    ret = mpi_->control(ctx_, MPP_ENC_SET_CFG, enc_cfg_);
    if (ret != MPP_OK) {
        LOG_ERROR("[{}] MPP_ENC_SET_CFG failed: {}", log_tag_, ret);
        return false;
    }

    // === 设置 header 输出模式：每个 IDR 帧自带 SPS/PPS（便于实时流接入）===
    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = mpi_->control(ctx_, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if (ret != MPP_OK) {
        LOG_WARN("[{}] MPP_ENC_SET_HEADER_MODE failed: {} (SPS/PPS may not repeat per IDR)",
                 log_tag_, ret);
    }

    return true;
}

void MPPEncoder::ForceKeyFrame() {
    force_keyframe_.store(true);
}

bool MPPEncoder::Start(BlockingQueue<Frame>* in_queue,
                       BlockingQueue<EncPacket>* out_queue) {
    if (!in_queue || !out_queue) {
        LOG_ERROR("[{}] invalid queues for encoder start", log_tag_);
        return false;
    }
    in_queue_ = in_queue;
    out_queue_ = out_queue;
    finished_ = false;
    running_ = true;
    try {
        thread_ = std::thread(&MPPEncoder::EncodeLoop, this);
    } catch (const std::exception& e) {
        running_ = false;
        finished_ = true;
        LOG_ERROR("[{}] failed to start encoder thread: {}", log_tag_, e.what());
        return false;
    }
    return true;
}

void MPPEncoder::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    finished_ = true;
}

bool MPPEncoder::WaitFinished(int timeout_ms) {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (!finished_.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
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

MppBuffer MPPEncoder::GetImportedBuffer(int fd, size_t size) {
    auto it = buf_cache_.find(fd);
    if (it != buf_cache_.end()) return it->second;

    MppBufferInfo buf_info{};
    buf_info.type = MPP_BUFFER_TYPE_EXT_DMA;
    buf_info.fd   = fd;
    buf_info.size = size;
    buf_info.ptr  = nullptr;

    MppBuffer mpp_buf = nullptr;
    if (mpp_buffer_import(&mpp_buf, &buf_info) != MPP_OK || mpp_buf == nullptr) {
        return nullptr;
    }
    // 缓存持有一份引用，Stop 后统一 put
    buf_cache_.emplace(fd, mpp_buf);
    return mpp_buf;
}

void MPPEncoder::ReleaseBufferCache() {
    for (auto& kv : buf_cache_) {
        if (kv.second) mpp_buffer_put(kv.second);
    }
    buf_cache_.clear();
}

bool MPPEncoder::EmitPacket(MppPacket packet, uint64_t fallback_pts) {
    void*  data_ptr = mpp_packet_get_pos(packet);
    size_t data_len = mpp_packet_get_length(packet);

    if (!data_ptr || data_len == 0) {
        // 无载荷（如纯 EOS 包），直接释放
        mpp_packet_deinit(&packet);
        return true;
    }

    EncPacket pkt;
    // 零拷贝：直接引用 MPP 输出缓冲，由 shared_ptr 的 deleter 负责归还 packet。
    // 注意所有权已转移，调用方不可再 mpp_packet_deinit。
    pkt.data = std::shared_ptr<uint8_t>(
        (uint8_t*)data_ptr,
        [packet](uint8_t*) {
            MppPacket p = packet;
            mpp_packet_deinit(&p);
        });
    pkt.size = data_len;
    // PTS 以 packet 自身为准：MPP 异步输出，packet 可能属于上一帧，
    // 不能用当前提交帧的 pts 覆盖。
    RK_S64 pts = mpp_packet_get_pts(packet);
    pkt.pts = (pts > 0) ? (uint64_t)pts : fallback_pts;
    pkt.keyframe = IsIdrFrame((const uint8_t*)data_ptr, data_len);

    // 编码输出不允许丢包：任意丢弃 P 帧会破坏整个 GOP 的参考链，
    // 接收端花屏直到下一个 IDR。队列满时背压等待，由上游
    // RGA/采集端丢未编码原始帧（不破坏码流合法性）。
    // Push 采用右值引用语义：失败时不移动 pkt，可安全重试。
    int wait_ms = 0;
    while (running_ && !out_queue_->IsStopped()) {
        if (out_queue_->Push(std::move(pkt), 200)) {
            return true;
        }
        wait_ms += 200;
        stat_backpressure_us_ += 200000;
        if (wait_ms % 5000 == 0) {
            LOG_WARN("[{}] encoder output queue full for {}ms, backpressure",
                     log_tag_, wait_ms);
        }
    }
    // pkt 析构 -> shared_ptr deleter 归还 MPP packet
    return false;
}

void MPPEncoder::FlushEncoder() {
    // 编码是异步的，直接转发 EOS 会丢掉在途帧；先送 EOS 帧再排空 packet
    MppFrame eos_frame = nullptr;
    if (mpp_frame_init(&eos_frame) != MPP_OK) {
        LOG_WARN("[{}] flush: mpp_frame_init failed", log_tag_);
        return;
    }
    mpp_frame_set_eos(eos_frame, 1);
    MPP_RET ret = mpi_->encode_put_frame(ctx_, eos_frame);
    mpp_frame_deinit(&eos_frame);
    if (ret != MPP_OK) {
        LOG_WARN("[{}] flush: encode_put_frame(eos) failed: {}", log_tag_, ret);
        return;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    int empty_polls = 0;
    while (running_ && std::chrono::steady_clock::now() < deadline) {
        MppPacket packet = nullptr;
        if (mpi_->encode_get_packet(ctx_, &packet) != MPP_OK || packet == nullptr) {
            // 连续 500ms 无输出视为已排空
            if (++empty_polls >= 100) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        empty_polls = 0;

        bool is_eos = mpp_packet_get_eos(packet) != 0;
        if (!EmitPacket(packet, 0)) break;  // packet 所有权已转移
        if (is_eos) break;
    }
}

void MPPEncoder::PushEosPacket() {
    EncPacket pkt;
    pkt.eos = true;
    int wait_ms = 0;
    while (running_ && !out_queue_->IsStopped() && wait_ms < 2000) {
        if (out_queue_->Push(std::move(pkt), 200)) return;
        wait_ms += 200;
    }
    if (wait_ms >= 2000) {
        LOG_WARN("[{}] EOS push timed out, downstream may be stalled", log_tag_);
    }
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
            FlushEncoder();
            PushEosPacket();
            break;
        }

        // 请求关键帧
        if (force_keyframe_.exchange(false)) {
            mpi_->control(ctx_, MPP_ENC_SET_IDR_FRAME, nullptr);
        }

        // 输入帧校验：坏帧直接丢弃，避免把非法数据送进编码器
        if (!frame.buf || frame.buf->fd < 0 ||
            frame.info.format != PixelFmt::NV12 ||
            frame.info.width  != frame_info_.width  ||
            frame.info.height != frame_info_.height ||
            frame.info.stride_w != frame_info_.stride_w ||
            frame.info.stride_h != frame_info_.stride_h) {
            if (++invalid_frame_count_ <= 3 || invalid_frame_count_ % 100 == 0) {
                LOG_WARN("[{}] invalid input frame dropped (count={}, fmt={}, "
                         "size={}x{}, stride={}x{})",
                         log_tag_, invalid_frame_count_,
                         static_cast<int>(frame.info.format),
                         frame.info.width, frame.info.height,
                         frame.info.stride_w, frame.info.stride_h);
            }
            continue;
        }

        // 1. 导入 dma-buf 到 MPP（按 fd 缓存，仅首次真正 import）
        auto import_t0 = std::chrono::steady_clock::now();
        MppBuffer mpp_buf = GetImportedBuffer(frame.buf->fd, frame.buf->size);
        auto import_t1 = std::chrono::steady_clock::now();
        if (!mpp_buf) {
            if (++import_fail_count_ <= 3 || import_fail_count_ % 100 == 0) {
                LOG_ERROR("[{}] mpp_buffer_import failed (fd={}, count={})",
                          log_tag_, frame.buf->fd, import_fail_count_);
            }
            continue;
        }
        stat_import_us_ += std::chrono::duration_cast<std::chrono::microseconds>(
            import_t1 - import_t0).count();

        auto enc_t0 = std::chrono::steady_clock::now();
        uint64_t bp_before = stat_backpressure_us_;

        // 2. 构造编码输入帧
        MppFrame mpp_frame = nullptr;
        if (mpp_frame_init(&mpp_frame) != MPP_OK) {
            LOG_ERROR("[{}] mpp_frame_init failed", log_tag_);
            continue;
        }
        mpp_frame_set_width(mpp_frame, frame_info_.width);
        mpp_frame_set_height(mpp_frame, frame_info_.height);
        mpp_frame_set_hor_stride(mpp_frame, frame_info_.stride_w);
        mpp_frame_set_ver_stride(mpp_frame, frame_info_.stride_h);
        mpp_frame_set_fmt(mpp_frame, MPP_FMT_YUV420SP);
        mpp_frame_set_buffer(mpp_frame, mpp_buf);
        mpp_frame_set_pts(mpp_frame, (RK_S64)frame.pts);
        mpp_frame_set_buf_size(mpp_frame, frame.buf->size);

        // 3. 异步提交编码（非阻塞，硬件在后台编码）
        MPP_RET ret = mpi_->encode_put_frame(ctx_, mpp_frame);
        mpp_frame_deinit(&mpp_frame);  // put 后编码器持有自己的引用，可安全释放
        if (ret != MPP_OK) {
            LOG_ERROR("[{}] encode_put_frame failed: {}", log_tag_, ret);
            continue;
        }

        // 4. 获取编码结果（循环获取，处理一帧可能输出多个 packet 的情况）
        MppPacket packet = nullptr;
        while (mpi_->encode_get_packet(ctx_, &packet) == MPP_OK && packet != nullptr) {
            bool ok = EmitPacket(packet, frame.pts);  // 所有权转移给 EncPacket
            packet = nullptr;
            if (!ok) break;
        }

        auto enc_t1 = std::chrono::steady_clock::now();
        uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            enc_t1 - enc_t0).count();
        uint64_t bp_us = stat_backpressure_us_ - bp_before;
        stat_encode_us_ += (elapsed_us > bp_us) ? (elapsed_us - bp_us) : 0;
        stat_frames_++;

        // 每3秒输出耗时统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            double elapsed_s = std::chrono::duration<double>(now - stat_last_).count();
            if (elapsed_s <= 0.0) elapsed_s = 3.0;
            uint64_t frames = stat_frames_;
            LOG_INFO("[{}] MPP stats: {:.1f} fps, import={}us, encode={}us, backpressure={}ms",
                     log_tag_, frames / elapsed_s,
                     frames > 0 ? stat_import_us_ / frames : 0,
                     frames > 0 ? stat_encode_us_ / frames : 0,
                     stat_backpressure_us_ / 1000);
            stat_frames_ = 0;
            stat_encode_us_ = 0;
            stat_import_us_ = 0;
            stat_backpressure_us_ = 0;
            stat_last_ = now;
        }
    }
    finished_.store(true);
}
