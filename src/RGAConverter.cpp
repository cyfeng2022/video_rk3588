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

RGAConverter::RGAConverter() {}

RGAConverter::~RGAConverter() {
    Stop();
    std::lock_guard<std::mutex> lk(pool_mtx_);
    for (int fd : free_pool_) {
        if (fd >= 0) ::close(fd);
    }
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

// 通过 /dev/dma_heap 分配 dma-buf（CMA 连续内存，适合 RGA/MPP）
int RGAConverter::AllocDmaBuf(size_t size) {
    int heap_fd = ::open("/dev/dma_heap/linux,cma", O_RDWR);
    if (heap_fd < 0) {
        // 回退到 system heap
        heap_fd = ::open("/dev/dma_heap/system", O_RDWR);
        if (heap_fd < 0) {
            LOG_ERROR("open dma_heap failed: {}", strerror(errno));
            return -1;
        }
    }

    struct dma_heap_allocation_data alloc{};
    alloc.len = size;
    alloc.fd_flags = O_CLOEXEC | O_RDWR;

    if (::ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
        LOG_ERROR("DMA_HEAP_IOCTL_ALLOC failed: {}", strerror(errno));
        ::close(heap_fd);
        return -1;
    }
    ::close(heap_fd);
    return alloc.fd;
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

    // 预分配目标 buffer 池
    for (int i = 0; i < pool_size_; ++i) {
        int fd = AllocDmaBuf(dst_buf_size_);
        if (fd < 0) {
            LOG_ERROR("alloc dst dma-buf {} failed", i);
            return false;
        }
        free_pool_.push_back(fd);
    }

    // 预分配回退源 buffer（CMA dma-buf + mmap）
    // 大小按源格式最大可能值计算：stride_w * stride_h * 3 (BGR888 最大)
    // 与目标 buffer 同尺寸即可（源和目标分辨率相同，只是格式不同）
    // 取源格式的最大字节数：YUYV=2bpp, BGR=3bpp, NV12=1.5bpp → 用 3bpp 最安全
    fallback_size_ = (size_t)out_info.stride_w * out_info.stride_h * 3;
    fallback_fd_ = AllocDmaBuf(fallback_size_);
    if (fallback_fd_ >= 0) {
        fallback_ptr_ = ::mmap(nullptr, fallback_size_, PROT_READ | PROT_WRITE,
                               MAP_SHARED, fallback_fd_, 0);
        if (fallback_ptr_ == MAP_FAILED) {
            LOG_WARN("fallback buffer mmap failed, zero-copy only");
            fallback_ptr_ = nullptr;
        }
    } else {
        LOG_WARN("fallback buffer alloc failed, zero-copy only");
    }

    return true;
}

std::shared_ptr<DmaBuffer> RGAConverter::AcquireDstBuffer() {
    std::lock_guard<std::mutex> lk(pool_mtx_);
    if (free_pool_.empty()) return nullptr;
    int fd = free_pool_.back();
    free_pool_.pop_back();

    // 返回 shared_ptr，析构时归还到空闲池
    return std::shared_ptr<DmaBuffer>(
        new DmaBuffer(fd, dst_buf_size_),
        [this](DmaBuffer* p) {
            {
                std::lock_guard<std::mutex> lk(pool_mtx_);
                free_pool_.push_back(p->fd);
            }
            delete p;
        });
}

bool RGAConverter::Start(BlockingQueue<Frame>* in_queue,
                         BlockingQueue<Frame>* out_queue) {
    in_queue_ = in_queue;
    out_queue_ = out_queue;
    running_ = true;
    thread_ = std::thread(&RGAConverter::ConvertLoop, this);
    return true;
}

void RGAConverter::Stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
}

void RGAConverter::ConvertLoop() {
    int dst_fmt = ToRgaFormat(PixelFmt::NV12);
    stat_last_ = std::chrono::steady_clock::now();

    while (running_) {
        Frame in_frame;
        if (!in_queue_->Pop(in_frame, 1000)) {
            continue;  // 超时，重新检查 running_
        }
        if (in_frame.eos) {
            out_queue_->Push(std::move(in_frame));
            break;
        }

        // 实际源格式（可能每帧不同，这里按帧信息取）
        int cur_src_fmt = ToRgaFormat(in_frame.info.format);
        if (cur_src_fmt < 0) continue;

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

            if (fallback_fd_ >= 0 && fallback_ptr_ != nullptr) {
                // 失效 CPU 缓存后，从 V4L2 mmap 地址拷贝到 CMA fallback buffer
                if (in_frame.buf->ptr != nullptr) {
                    ::msync(in_frame.buf->ptr, in_frame.buf->size, MS_INVALIDATE);
                }
                size_t copy_size = std::min(in_frame.buf->size, fallback_size_);
                std::memcpy(fallback_ptr_, in_frame.buf->ptr ? in_frame.buf->ptr : nullptr, copy_size);
                if (in_frame.buf->ptr == nullptr) {
                    // CMA buffer 没有 ptr，需要 mmap fd 读取
                    void* src_ptr = ::mmap(nullptr, in_frame.buf->size, PROT_READ,
                                           MAP_SHARED, in_frame.buf->fd, 0);
                    if (src_ptr != MAP_FAILED) {
                        std::memcpy(fallback_ptr_, src_ptr, copy_size);
                        ::munmap(src_ptr, in_frame.buf->size);
                    }
                }
                src_fd = fallback_fd_;
                src_handle = importbuffer_fd(src_fd, &src_param);
                used_fallback = true;
            }

            if (src_handle == 0) {
                if (import_fail_count_ <= 3 || import_fail_count_ % 100 == 0) {
                    LOG_ERROR("importbuffer failed even with fallback (count={})",
                             import_fail_count_);
                }
                continue;
            }
        }

        // === 导入目标 dma-buf 到 RGA ===
        im_handle_param_t dst_param{};
        dst_param.width = out_info_.stride_w;
        dst_param.height = out_info_.stride_h;
        dst_param.format = dst_fmt;
        rga_buffer_handle_t dst_handle = importbuffer_fd(dst_buf->fd, &dst_param);
        if (dst_handle == 0) {
            LOG_ERROR("importbuffer_fd dst failed");
            releasebuffer_handle(src_handle);
            continue;
        }

        // 包装为 rga_buffer_t
        rga_buffer_t src = wrapbuffer_handle(src_handle,
                                             in_frame.info.stride_w,
                                             in_frame.info.stride_h,
                                             cur_src_fmt);
        rga_buffer_t dst = wrapbuffer_handle(dst_handle,
                                             out_info_.stride_w,
                                             out_info_.stride_h,
                                             dst_fmt);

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

        if (ret != IM_STATUS_SUCCESS) {
            LOG_ERROR("imcvtcolor failed: {}", ret);
        }

        // 释放 RGA buffer handle（dma-buf fd 仍然有效）
        releasebuffer_handle(src_handle);
        releasebuffer_handle(dst_handle);

        // 构造输出帧（in_frame.buf 析构后归还采集 buffer）
        Frame out_frame;
        out_frame.info = out_info_;
        out_frame.buf = dst_buf;
        out_frame.pts = in_frame.pts;
        out_queue_->Push(std::move(out_frame), 1000);

        // 每3秒输出耗时统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            LOG_INFO("[{}] RGA stats: {} fps, convert={}ms (avg={}us/frame){}",
                     log_tag_, stat_frames,
                     stat_convert_us / 1000.0,
                     stat_frames > 0 ? stat_convert_us / stat_frames : 0,
                     used_fallback ? " [fallback]" : "");
            stat_frames = 0;
            stat_convert_us = 0;
            stat_last_ = now;
        }
    }
}
