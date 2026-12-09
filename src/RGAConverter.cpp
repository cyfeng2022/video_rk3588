/*
 * RGAConverter.cpp - RGA 硬件格式转换实现
 * 使用 librga 的 im2d API 进行硬件加速格式转换，dma-buf 零拷贝。
 *
 * 兼容性处理：
 * 某些 USB 摄像头的 V4L2 dma-buf 底层非物理连续内存（vmalloc），
 * RGA 硬件要求物理连续，importbuffer_fd 会失败。
 * 此时回退到 mmap 源 dma-buf → memcpy 到预分配 CMA buffer → 重新 import。
 * 仅增加一次 memcpy，保证 RGA 转换总能成功。
 */
#include "RGAConverter.h"
#include "DmaHeap.h"
#include "Logger.h"

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/dma-heap.h>

#include <cstdio>
#include <cstring>

// im2d API
#include "im2d.h"
#include "RgaApi.h"
#include "rga.h"

// 目标 dma-buf fd 池：由转换器和所有在途 DmaBuffer 共同持有。
// 即使 Converter 先析构，deleter 仍能把 fd 安全归还到仍然存活的池里。
struct RGAConverter::FdPool {
    struct Slot {
        int                 fd = -1;
        rga_buffer_handle_t handle = 0;  // Init 时导入并缓存，避免每帧重复 import
    };

    std::mutex          mtx;
    std::vector<Slot>   slots;
    std::vector<size_t> free_idx;

    ~FdPool() {
        for (auto& s : slots) {
            if (s.handle) releasebuffer_handle(s.handle);
            if (s.fd >= 0) ::close(s.fd);
        }
    }

    // 按 fd 找缓存的 handle（调用方需持锁）
    rga_buffer_handle_t HandleOf(int fd) const {
        for (const auto& s : slots) {
            if (s.fd == fd) return s.handle;
        }
        return 0;
    }
};

RGAConverter::RGAConverter() {}

RGAConverter::~RGAConverter() {
    Stop();
    pool_.reset();  // 仅在最后一个在途 buffer 释放后才真正 close
    // 释放回退 buffer
    if (fallback_ptr_ && fallback_ptr_ != MAP_FAILED)
        ::munmap(fallback_ptr_, fallback_size_);
    if (fallback_fd_ >= 0) ::close(fallback_fd_);
}

// PixelFmt -> RGA 格式常量
int RGAConverter::ToRgaFormat(PixelFmt fmt) {
    switch (fmt) {
    case PixelFmt::YUYV:   return RK_FORMAT_YUYV_422;
    case PixelFmt::BGR888: return RK_FORMAT_BGR_888;
    case PixelFmt::RGB888: return RK_FORMAT_RGB_888;
    case PixelFmt::NV12:   return RK_FORMAT_YCbCr_420_SP;
    default:               return -1;
    }
}

// 通过 /dev/dma_heap 分配 dma-buf，与 DmaHeap 共用 cma → linux,cma → system 回退顺序
int RGAConverter::AllocDmaBuf(size_t size) {
    return AllocDmaBufAuto(size);
}

bool RGAConverter::Init(const FrameInfo& out_info, int pool_size) {
    out_info_ = out_info;
    pool_size_ = pool_size;

    // 计算目标 buffer 大小（NV12: w*h*3/2，按 stride 对齐）
    dst_buf_size_ = FrameSize(out_info_);
    if (dst_buf_size_ == 0) {
        LOG_ERROR("invalid output frame size");
        return false;
    }

    // 支持重复 Init：先释放上一次的 fallback，避免泄漏
    if (fallback_ptr_ && fallback_ptr_ != MAP_FAILED)
        ::munmap(fallback_ptr_, fallback_size_);
    if (fallback_fd_ >= 0) ::close(fallback_fd_);
    fallback_ptr_ = nullptr;
    fallback_fd_ = -1;
    fallback_size_ = 0;
    fallback_failed_ = false;

    // 预分配目标 buffer 池，并顺带把 RGA handle 导入缓存（之后每帧不再重复 import）
    im_handle_param_t dst_param{};
    dst_param.width  = out_info_.stride_w;
    dst_param.height = out_info_.stride_h;
    dst_param.format = ToRgaFormat(PixelFmt::NV12);

    auto pool = std::make_shared<FdPool>();
    for (int i = 0; i < pool_size_; ++i) {
        int fd = AllocDmaBuf(dst_buf_size_);
        if (fd < 0) {
            LOG_ERROR("alloc dst dma-buf {} failed", i);
            return false;  // pool 析构时自动 close 已分配的 fd
        }
        FdPool::Slot slot;
        slot.fd = fd;
        slot.handle = importbuffer_fd(fd, &dst_param);
        if (slot.handle == 0) {
            LOG_WARN("importbuffer_fd dst {} failed at init, will retry per frame", i);
        }
        pool->free_idx.push_back(pool->slots.size());
        pool->slots.push_back(slot);
    }
    pool_ = std::move(pool);

    // 回退源 buffer 改为惰性分配（见 EnsureFallback）：
    // 只有 import 真的失败时才占用 CMA，正常零拷贝路径不额外占内存。
    return true;
}

std::shared_ptr<DmaBuffer> RGAConverter::AcquireDstBuffer() {
    std::shared_ptr<FdPool> pool = pool_;  // deleter 持有池，避免捕获 this
    if (!pool) return nullptr;

    size_t idx = 0;
    int fd = -1;
    {
        std::lock_guard<std::mutex> lk(pool->mtx);
        if (pool->free_idx.empty()) return nullptr;
        idx = pool->free_idx.back();
        pool->free_idx.pop_back();
        fd = pool->slots[idx].fd;
    }

    // 返回 shared_ptr，析构时按下标归还（fd 与缓存的 RGA handle 一一对应）
    return std::shared_ptr<DmaBuffer>(
        new DmaBuffer(fd, dst_buf_size_),
        [pool, idx](DmaBuffer* p) {
            {
                std::lock_guard<std::mutex> lk(pool->mtx);
                pool->free_idx.push_back(idx);
            }
            delete p;
        });
}

// 首次真正需要回退时才分配 CMA buffer（大小为源格式最大 3bpp，源/目标同分辨率）
bool RGAConverter::EnsureFallback() {
    if (fallback_ptr_ != nullptr) return true;
    if (fallback_failed_) return false;

    fallback_size_ = (size_t)out_info_.stride_w * out_info_.stride_h * 3;
    fallback_fd_ = AllocDmaBuf(fallback_size_);
    if (fallback_fd_ < 0) {
        fallback_failed_ = true;
        LOG_WARN("fallback buffer alloc failed, zero-copy only");
        return false;
    }
    fallback_ptr_ = ::mmap(nullptr, fallback_size_, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fallback_fd_, 0);
    if (fallback_ptr_ == MAP_FAILED) {
        fallback_ptr_ = nullptr;
        ::close(fallback_fd_);
        fallback_fd_ = -1;
        fallback_failed_ = true;
        LOG_WARN("fallback buffer mmap failed, zero-copy only");
        return false;
    }
    LOG_INFO("fallback buffer allocated lazily: {} KB", fallback_size_ / 1024);
    return true;
}

bool RGAConverter::Start(BlockingQueue<Frame>* in_queue,
                         BlockingQueue<Frame>* out_queue) {
    in_queue_ = in_queue;
    out_queue_ = out_queue;
    finished_ = false;
    running_ = true;
    try {
        thread_ = std::thread(&RGAConverter::ConvertLoop, this);
    } catch (const std::exception& e) {
        running_ = false;
        finished_ = true;
        LOG_ERROR("[{}] failed to start converter thread: {}", log_tag_, e.what());
        return false;
    }
    return true;
}

void RGAConverter::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    finished_ = true;
}

bool RGAConverter::WaitFinished(int timeout_ms) {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (!finished_.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

void RGAConverter::ConvertLoop() {
    int dst_fmt = ToRgaFormat(PixelFmt::NV12);
    stat_last_ = std::chrono::steady_clock::now();

    while (running_) {
        Frame in_frame;
        if (!in_queue_->Pop(in_frame, 100)) {  // 100ms 超时，保证 Stop 快速响应
            continue;
        }
        if (in_frame.eos) {
            // 有界等待：下游异常时不能让 EOS 转发永久阻塞 Stop
            if (!out_queue_->Push(std::move(in_frame), 1000)) {
                LOG_WARN("[{}] EOS forward to encoder timed out", log_tag_);
            }
            break;
        }

        // 实际源格式（可能每帧不同，这里按帧信息取）
        int cur_src_fmt = ToRgaFormat(in_frame.info.format);
        if (cur_src_fmt < 0) {
            if (++unknown_fmt_count_ <= 3 || unknown_fmt_count_ % 100 == 0) {
                LOG_WARN("unsupported source format ({}), frame dropped (count={})",
                         static_cast<int>(in_frame.info.format), unknown_fmt_count_);
            }
            continue;
        }

        // 获取目标 buffer
        auto dst_buf = AcquireDstBuffer();
        if (!dst_buf) {
            if (++no_buf_count_ <= 3 || no_buf_count_ % 100 == 0) {
                LOG_WARN("no free dst buffer (count={})", no_buf_count_);
            }
            continue;
        }

        // === 导入源 buffer 到 RGA ===
        // V4L2 MMAP buffer (ptr != nullptr): 使用 importbuffer_virtualaddr
        //   避免 dma-buf 物理连续性问题（USB 摄像头的 V4L2 buffer 可能是 vmalloc）。
        //   importbuffer_virtualaddr 让 RGA 通过虚拟地址映射访问 buffer，
        //   自动处理 cache 一致性，无需额外 msync。
        // CMA buffer (ptr == nullptr): 使用 importbuffer_fd（零拷贝高性能路径）。
        im_handle_param_t src_param{};
        src_param.width = in_frame.info.stride_w;
        src_param.height = in_frame.info.stride_h;
        src_param.format = cur_src_fmt;

        int src_fd = in_frame.buf->fd;
        bool used_fallback = false;
        rga_buffer_handle_t src_handle = 0;

        if (in_frame.buf->v4l2_mmap && in_frame.buf->ptr != nullptr) {
            // V4L2 MMAP buffer：使用 importbuffer_virtualaddr
            // V4L2 dma-buf 底层可能非物理连续（vmalloc），importbuffer_fd 会失败
            src_handle = importbuffer_virtualaddr(in_frame.buf->ptr, &src_param);
            if (src_handle == 0 && import_fail_count_ == 0) {
                LOG_WARN("importbuffer_virtualaddr failed, trying importbuffer_fd");
            }
        }

        if (src_handle == 0) {
            // CMA buffer 或 virtualaddr 失败：使用 importbuffer_fd
            src_handle = importbuffer_fd(src_fd, &src_param);
        }

        if (src_handle == 0) {
            // 两种方式都失败：回退到 memcpy
            import_fail_count_++;
            if (import_fail_count_ == 1 || import_fail_count_ % 100 == 0) {
                LOG_WARN("importbuffer_fd failed (count={}), using fallback memcpy",
                         import_fail_count_);
            }

            if (EnsureFallback()) {
                // 先确定一个有效源地址（mmap ptr 或临时映射 fd），只拷贝一次。
                // 旧实现在 ptr==nullptr 时先对 nullptr 做 memcpy（UB），再重复拷贝一次。
                const size_t src_bytes = in_frame.buf->size;
                if (src_bytes > fallback_size_ &&
                    (++copy_trunc_count_ <= 3 || copy_trunc_count_ % 100 == 0)) {
                    LOG_WARN("source {} bytes > fallback {}, copy truncated (count={})",
                             src_bytes, fallback_size_, copy_trunc_count_);
                }
                size_t copy_size = std::min(src_bytes, fallback_size_);
                const void* src_ptr = in_frame.buf->ptr;
                void* tmp_map = nullptr;

                // src_ptr != nullptr 时直接读：V4L2 DQBUF 后内核已完成 cache 同步
                if (src_ptr == nullptr) {
                    // CMA buffer 无 mmap 地址：临时映射 fd 读取
                    tmp_map = ::mmap(nullptr, in_frame.buf->size, PROT_READ,
                                     MAP_SHARED, in_frame.buf->fd, 0);
                    if (tmp_map != MAP_FAILED) {
                        src_ptr = tmp_map;
                    } else {
                        tmp_map = nullptr;
                    }
                }

                if (src_ptr != nullptr) {
                    std::memcpy(fallback_ptr_, src_ptr, copy_size);
                    src_fd = fallback_fd_;
                    src_handle = importbuffer_fd(src_fd, &src_param);
                    used_fallback = true;
                } else {
                    LOG_ERROR("fallback memcpy: no valid source address (fd={})",
                              in_frame.buf->fd);
                }
                if (tmp_map) ::munmap(tmp_map, in_frame.buf->size);
            }

            if (src_handle == 0) {
                if (import_fail_count_ <= 3 || import_fail_count_ % 100 == 0) {
                    LOG_ERROR("importbuffer failed even with fallback (count={})",
                             import_fail_count_);
                }
                continue;
            }
        }

        // === 获取目标 buffer 的 RGA handle（Init 已缓存，避免每帧重复 import）===
        rga_buffer_handle_t dst_handle = 0;
        bool own_dst_handle = false;
        {
            auto pool = pool_;
            if (pool) {
                std::lock_guard<std::mutex> lk(pool->mtx);
                dst_handle = pool->HandleOf(dst_buf->fd);
            }
        }
        if (dst_handle == 0) {
            // Init 时导入失败才走到这里，按帧补偿导入
            im_handle_param_t dst_param{};
            dst_param.width  = out_info_.stride_w;
            dst_param.height = out_info_.stride_h;
            dst_param.format = dst_fmt;
            dst_handle = importbuffer_fd(dst_buf->fd, &dst_param);
            own_dst_handle = true;
            if (dst_handle == 0) {
                LOG_ERROR("importbuffer_fd dst failed");
                releasebuffer_handle(src_handle);
                continue;
            }
        }

        // 包装为 rga_buffer_t：宽高用有效尺寸，stride 单独传，
        // 避免把 padding 当作图像内容一起转换
        rga_buffer_t src = wrapbuffer_handle(src_handle,
                                             in_frame.info.width,
                                             in_frame.info.height,
                                             cur_src_fmt,
                                             in_frame.info.stride_w,
                                             in_frame.info.stride_h);
        rga_buffer_t dst = wrapbuffer_handle(dst_handle,
                                             out_info_.width,
                                             out_info_.height,
                                             dst_fmt,
                                             out_info_.stride_w,
                                             out_info_.stride_h);

        // 执行格式转换（同步模式）
        // BGR888/RGB888→NV12 使用 BT.601 full-range：
        //   full-range 使黑色背景 Y=0（而非受限的 Y=16），颜色更鲜艳；
        //   DVS 渲染的纯红/纯绿像素 (R=255 或 G=255) 在 full-range 下无压暗。
        // YUV 源 (YUYV/NV12) → NV12 保持 IM_COLOR_SPACE_DEFAULT 即可。
        int color_mode = IM_COLOR_SPACE_DEFAULT;
        if (in_frame.info.format == PixelFmt::BGR888 ||
            in_frame.info.format == PixelFmt::RGB888) {
            color_mode = IM_RGB_TO_YUV_BT601_FULL;
        }

        auto cvt_t0 = std::chrono::steady_clock::now();
        IM_STATUS ret = imcvtcolor(src, dst, cur_src_fmt, dst_fmt, color_mode, 1);
        auto cvt_t1 = std::chrono::steady_clock::now();
        stat_convert_us += std::chrono::duration_cast<std::chrono::microseconds>(cvt_t1 - cvt_t0).count();
        stat_frames++;

        // 释放 RGA buffer handle（源每帧导入；目标 handle 默认由池缓存持有）
        releasebuffer_handle(src_handle);
        if (own_dst_handle) releasebuffer_handle(dst_handle);

        if (ret != IM_STATUS_SUCCESS) {
            // 转换失败时目标 buffer 内容未定义，不能送入编码器，直接丢弃该帧
            LOG_ERROR("imcvtcolor failed: {}, frame dropped", ret);
            continue;
        }

        // 构造输出帧（in_frame.buf 析构后归还采集 buffer）
        Frame out_frame;
        out_frame.info = out_info_;
        out_frame.buf = dst_buf;
        out_frame.pts = in_frame.pts;
        out_queue_->Push(std::move(out_frame), 1000);

        if (used_fallback) stat_fallback_frames++;

        // 每3秒输出耗时统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            double elapsed_s = std::chrono::duration<double>(now - stat_last_).count();
            if (elapsed_s <= 0.0) elapsed_s = 3.0;
            std::string fb;
            if (stat_fallback_frames > 0) {
                fb = " [fallback " + std::to_string(stat_fallback_frames) + "/" +
                     std::to_string(stat_frames) + "]";
            }
            LOG_INFO("[{}] RGA stats: {:.1f} fps, convert={}ms (avg={}us/frame){}",
                     log_tag_, stat_frames / elapsed_s,
                     stat_convert_us / 1000.0,
                     stat_frames > 0 ? stat_convert_us / stat_frames : 0,
                     fb);
            stat_frames = 0;
            stat_convert_us = 0;
            stat_fallback_frames = 0;
            stat_last_ = now;
        }
    }
    finished_.store(true);
}
