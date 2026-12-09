/*
 * common.h - 公共数据结构与工具定义
 * 贯穿整个流水线的零拷贝帧数据结构定义
 */
#ifndef VIDEO_PIPELINE_COMMON_H
#define VIDEO_PIPELINE_COMMON_H

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <chrono>
#include <atomic>

// 像素格式枚举（与 RGA/MPP 格式对应）
enum class PixelFmt {
    YUYV,       // YUYV 4:2:2 打包格式
    BGR888,     // BGR 24bit
    RGB888,     // RGB 24bit
    NV12,       // YUV 4:2:0 半平面（MPP 编码输入）
    RAW_EVENT_MAP,  // DVS 累积事件图（int8 每像素，正=正事件，负=负事件）
    UNKNOWN,
};

// 帧元信息：描述一帧图像的尺寸与格式，不含像素数据
struct FrameInfo {
    int width       = 0;        // 图像有效宽度
    int height      = 0;        // 图像有效高度
    int stride_w    = 0;        // 宽度方向 stride（像素数）
    int stride_h    = 0;        // 高度方向 stride（像素数）
    PixelFmt format = PixelFmt::UNKNOWN;
    bool needs_cpu_copy = false; // true: 源 buffer 存在 cache coherency 风险，需 CPU 拷贝到 CMA buffer
};

// DMA 缓冲区封装：核心零拷贝载体
// 全流程通过 dma-buf fd 传递，避免 CPU 拷贝
struct DmaBuffer {
    int     fd      = -1;       // dma-buf 文件描述符
    size_t  size    = 0;        // 缓冲区总大小（字节）
    void*   ptr     = nullptr;  // mmap 虚拟地址（可选，仅需要 CPU 访问时映射）
    bool    v4l2_mmap = false;  // true: V4L2 MMAP buffer（RGA 需走 importbuffer_virtualaddr）

    DmaBuffer() = default;
    DmaBuffer(int f, size_t s) : fd(f), size(s) {}
    DmaBuffer(int f, size_t s, void* p) : fd(f), size(s), ptr(p) {}
};

// 帧数据：携带 dma-buf 与元信息，在流水线各模块间流转
struct Frame {
    FrameInfo           info;           // 帧元信息
    std::shared_ptr<DmaBuffer> buf;     // dma-buf（shared_ptr 自动管理生命周期）
    uint64_t            pts = 0;        // 时间戳（微秒）
    bool                eos = false;    // 结束标志
    uint32_t            event_count = 0; // DVS SDK 事件率(events/sec)（仅 DVS 通道有值，用于 event_count 检测模式）

    Frame() = default;
    Frame(const FrameInfo& i, std::shared_ptr<DmaBuffer> b, uint64_t t)
        : info(i), buf(std::move(b)), pts(t) {}
};

// 线程安全的有界阻塞队列：连接流水线各阶段
template <typename T>
class BlockingQueue {
public:
    explicit BlockingQueue(size_t cap = 4) : capacity_(cap), stopped_(false) {}

    // 入队，队列满时阻塞；返回 false 表示队列已停止或等待超时。
    // 采用右值引用：仅在成功入队时才移动 item，失败时 item 保持原状，
    // 调用方可以安全重试（按值传参会在进入函数前就完成移动，超时后数据已丢失）。
    bool Push(T&& item, int timeout_ms = -1) {
        std::unique_lock<std::mutex> lk(mtx_);
        if (timeout_ms < 0) {
            cv_not_full_.wait(lk, [this]{ return q_.size() < capacity_ || stopped_; });
        } else {
            if (!cv_not_full_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                    [this]{ return q_.size() < capacity_ || stopped_; }))
                return false;
        }
        if (stopped_) return false;
        q_.push(std::move(item));
        cv_not_empty_.notify_one();
        return true;
    }

    // 出队，队列空时阻塞；返回 false 表示队列已停止且为空
    bool Pop(T& item, int timeout_ms = -1) {
        std::unique_lock<std::mutex> lk(mtx_);
        if (timeout_ms < 0) {
            cv_not_empty_.wait(lk, [this]{ return !q_.empty() || stopped_; });
        } else {
            if (!cv_not_empty_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                    [this]{ return !q_.empty() || stopped_; }))
                return false;
        }
        if (q_.empty() && stopped_) return false;
        item = std::move(q_.front());
        q_.pop();
        cv_not_full_.notify_one();
        return true;
    }

    void Stop() {
        std::lock_guard<std::mutex> lk(mtx_);
        stopped_ = true;
        cv_not_empty_.notify_all();
        cv_not_full_.notify_all();
    }

    // 查询队列是否已停止（下游关闭语义）
    // 生产者据此决定是否退出循环，避免停止后继续空转丢帧
    bool IsStopped() { std::lock_guard<std::mutex> lk(mtx_); return stopped_; }

    size_t Size() { std::lock_guard<std::mutex> lk(mtx_); return q_.size(); }

private:
    std::queue<T>              q_;
    size_t                     capacity_;
    bool                       stopped_;
    std::mutex                 mtx_;
    std::condition_variable    cv_not_full_;
    std::condition_variable    cv_not_empty_;
};

// 编码后的码流包：H264 NAL 数据
struct EncPacket {
    std::shared_ptr<uint8_t> data;  // 码流数据（shared_ptr 自动释放）
    size_t      size  = 0;          // 数据长度
    uint64_t    pts   = 0;          // 时间戳（微秒）
    bool        keyframe = false;   // 是否关键帧
    bool        eos   = false;      // 结束标志

    EncPacket() = default;
};

// 工具：获取当前时间戳（微秒）
inline uint64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 工具：对齐到指定值
inline int AlignUp(int v, int a) { return (v + a - 1) & ~(a - 1); }

// 工具：根据像素格式计算每像素字节数
inline float BytesPerPixel(PixelFmt f) {
    switch (f) {
    case PixelFmt::YUYV:        return 2.0f;
    case PixelFmt::BGR888:
    case PixelFmt::RGB888:      return 3.0f;
    case PixelFmt::NV12:        return 1.5f;
    case PixelFmt::RAW_EVENT_MAP: return 1.0f;  // int8 per pixel
    default:                    return 0.0f;
    }
}

// 工具：计算指定格式/尺寸的缓冲区大小
inline size_t FrameSize(const FrameInfo& info) {
    return (size_t)info.stride_w * info.stride_h * BytesPerPixel(info.format);
}

#endif // VIDEO_PIPELINE_COMMON_H
