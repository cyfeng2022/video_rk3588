/*
 * RGAConverter.h - RGA 硬件格式转换类
 * 接收 YUYV/BGR 格式的 dma-buf 帧，通过 RGA 硬件加速转换为 NV12，
 * 输出新的 NV12 dma-buf 帧供 MPP 编码使用。全流程零拷贝。
 */
#ifndef VIDEO_PIPELINE_RGA_CONVERTER_H
#define VIDEO_PIPELINE_RGA_CONVERTER_H

#include "common.h"
#include <thread>
#include <atomic>
#include <vector>

class RGAConverter {
public:
    RGAConverter();
    ~RGAConverter();

    void SetLogTag(const std::string& tag) { log_tag_ = tag; }

    // 初始化转换器
    // out_info: 输出帧信息（width/height/format=NV12）
    // pool_size: 目标 NV12 dma-buf 池大小（循环复用）
    bool Init(const FrameInfo& out_info, int pool_size = 4);

    // 启动转换线程
    // in_queue: 输入帧队列（来自采集）
    // out_queue: 输出帧队列（送往编码）
    bool Start(BlockingQueue<Frame>* in_queue,
               BlockingQueue<Frame>* out_queue);

    void Stop();

    // 等待转换线程处理完 EOS 后自然退出（优雅停机）。
    // 返回 false 表示超时，调用方应继续 Stop() 强制中断。
    bool WaitFinished(int timeout_ms);

private:
    void ConvertLoop();

    // 分配 dma-buf（通过 /dev/dma_heap）
    int  AllocDmaBuf(size_t size);
    static void CloseDmaBuf(int fd);

    // PixelFmt -> RGA 格式常量
    static int ToRgaFormat(PixelFmt fmt);

    // 获取一个空闲的目标 buffer
    std::shared_ptr<DmaBuffer> AcquireDstBuffer();

    // 首次需要回退时才分配 fallback buffer（避免常驻占用 CMA）
    bool EnsureFallback();

    FrameInfo               out_info_;      // 输出帧信息
    int                     pool_size_ = 4;
    size_t                  dst_buf_size_ = 0;

    // 目标 buffer 池：用 shared_ptr 持有，保证在途 DmaBuffer 晚于转换器析构时
    // deleter 仍能安全归还 fd（deleter 按值捕获该池，而非 this）
    struct FdPool;
    std::shared_ptr<FdPool> pool_;

    // 回退源 buffer：当 importbuffer_fd 失败时（如 USB 摄像头非 CMA 内存），
    // mmap 源 dma-buf → memcpy 到此 CMA buffer → 重新 import
    int                     fallback_fd_  = -1;
    void*                   fallback_ptr_ = nullptr;
    size_t                  fallback_size_ = 0;
    bool                    fallback_failed_ = false;  // 惰性分配失败后不再重试

    // 错误统计（用于日志降频，避免刷屏）
    uint64_t                import_fail_count_ = 0;
    uint64_t                no_buf_count_ = 0;
    uint64_t                unknown_fmt_count_ = 0;   // 不支持的源格式
    uint64_t                copy_trunc_count_ = 0;    // fallback 拷贝被截断

    // 性能统计
    uint64_t                stat_convert_us = 0;  // RGA 转换累计耗时
    uint64_t                stat_frames = 0;       // 处理帧数
    uint64_t                stat_fallback_frames = 0; // 本窗口走回退的帧数
    std::chrono::steady_clock::time_point stat_last_;

    std::thread             thread_;
    std::atomic<bool>       running_{false};
    std::atomic<bool>       finished_{true};   // 线程是否已退出（未启动时为 true）
    BlockingQueue<Frame>*   in_queue_  = nullptr;
    BlockingQueue<Frame>*   out_queue_ = nullptr;
    std::string             log_tag_ = "RGA";
};

#endif // VIDEO_PIPELINE_RGA_CONVERTER_H
