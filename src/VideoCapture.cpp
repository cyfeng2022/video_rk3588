/*
 * VideoCapture.cpp - V4L2 视频采集实现
 */
#include "VideoCapture.h"
#include "Logger.h"
#include "WatchdogManager.h"

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <linux/usbdevice_fs.h>
#include <dirent.h>
#include <fstream>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <chrono>
#include <climits>

// V4L2 缓冲区导出 dma-buf 的结构（位于 linux/videodev2.h，部分旧内核需手动定义）
#ifndef V4L2_BUF_TYPE_VIDEO_CAPTURE
#define V4L2_BUF_TYPE_VIDEO_CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE
#endif

// USBDEVFS_RESET ioctl：重置 USB 设备（触发内核重新枚举，接近物理拔插效果）
// 旧内核可能未定义，这里做兼容
#ifndef USBDEVFS_RESET
#define USBDEVFS_RESET _IO('U', 20)
#endif

VideoCapture::VideoCapture() {}

VideoCapture::~VideoCapture() {
    Stop();
    // V4l2Buffer 现在是 RAII，vector clear/销毁时自动 close dma_fd 和 munmap
    // 这里只需关闭 V4L2 设备 fd
    if (fd_ >= 0) ::close(fd_);
    // 移交所有权给 DmaBuffer 删除器：Stop 后 alive=false，下游释放 DmaBuffer 时
    // 删除器负责 close fd + munmap，V4l2Buffer 析构见 dma_fd=-1/start=nullptr 跳过
    for (auto& b : buffers_) {
        b.dma_fd = -1;
        b.start  = nullptr;
    }
    buffers_.clear();
}

void VideoCapture::SetConfig(const std::string& device, int width, int height,
                             PixelFmt fmt, int fps) {
    device_ = device;
    fps_ = fps;
    info_.width = width;
    info_.height = height;
    info_.format = fmt;
}

bool VideoCapture::Open() {
    // 1. 打开设备
    fd_ = ::open(device_.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd_ < 0) {
        LOG_ERROR("open video device failed: {}", strerror(errno));
        return false;
    }

    // 2. 检查设备能力
    struct v4l2_capability cap;
    std::memset(&cap, 0, sizeof(cap));
    if (::ioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0) {
        LOG_ERROR("VIDIOC_QUERYCAP failed: {}", strerror(errno));
        return false;
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        LOG_ERROR("device does not support video capture");
        return false;
    }
    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        LOG_ERROR("device does not support streaming");
        return false;
    }

    // 3. 设置格式
    if (!SetFormat()) return false;

    // 4. 设置帧率
    struct v4l2_streamparm sp{};
    sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sp.parm.capture.timeperframe.numerator = 1;
    sp.parm.capture.timeperframe.denominator = fps_;
    ::ioctl(fd_, VIDIOC_S_PARM, &sp);

    // 5. 申请 MMAP 缓冲区
    if (!InitMmap()) return false;

    // 6. 初始化 buffer 归还器（解耦 VideoCapture 生命周期，见 CaptureLoop 删除器）
    releasers_.clear();
    releasers_.resize(buffers_.size());
    for (size_t i = 0; i < buffers_.size(); ++i) {
        releasers_[i] = std::make_shared<BufferReleaser>();
        releasers_[i]->fd = fd_;
        releasers_[i]->index = (int)i;
    }

    return true;
}

bool VideoCapture::SetFormat() {
    struct v4l2_format vfmt;
    std::memset(&vfmt, 0, sizeof(vfmt));
    vfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    vfmt.fmt.pix.width = info_.width;
    vfmt.fmt.pix.height = info_.height;

    switch (info_.format) {
    case PixelFmt::YUYV:
        vfmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        break;
    case PixelFmt::BGR888:
        vfmt.fmt.pix.pixelformat = V4L2_PIX_FMT_BGR24;
        break;
    case PixelFmt::RGB888:
        vfmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB24;
        break;
    default:
        vfmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        info_.format = PixelFmt::YUYV;
        break;
    }
    vfmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (::ioctl(fd_, VIDIOC_S_FMT, &vfmt) < 0) {
        LOG_ERROR("VIDIOC_S_FMT failed: {}", strerror(errno));
        return false;
    }

    // 读取实际生效的格式（驱动可能调整尺寸）
    info_.width = vfmt.fmt.pix.width;
    info_.height = vfmt.fmt.pix.height;
    // stride 必须取驱动返回的 bytesperline 反推，不能用 AlignUp(width,16) 猜测
    // 原因：驱动对齐规则与像素格式相关（YUYV=2bpp, BGR=3bpp, NV12=1.5bpp），
    //   且可能对齐到 32/64 字节边界，AlignUp(16) 与驱动不一致会导致 RGA 按错误行宽读取 → 撕裂
    // RGA im2d 的 width/height 参数是像素跨距（非字节），驱动内部按格式自动乘 bpp
    int bpl = vfmt.fmt.pix.bytesperline;
    float bpp_f = BytesPerPixel(info_.format);
    if (bpl > 0 && bpp_f > 0) {
        // bytesperline / bpp = 像素跨距（整数除法，YUYV=2/BGR=3 可整除）
        info_.stride_w = (int)(bpl / bpp_f);
    } else {
        info_.stride_w = info_.width;  // fallback：无 bytesperline 时用 width
    }
    // ver_stride：NV12 等格式需 16/32 对齐，用驱动 height 对齐到 16（MPP 要求）
    // 水平已由 bytesperline 保证，垂直对齐主要影响 MPP 的 plane 分配
    // info_.stride_h = AlignUp(info_.height, 16);
    info_.stride_h = info_.height;
    // 预期每帧字节数（诊断用）：驱动实际 bytesperline × height
    // 用于 DQBUF 后检查 bytesused 完整性，USB 传输不完整会产生亮条/撕裂
    expected_bytesused_ = (size_t)bpl * info_.height;
    LOG_INFO("format: {}x{} bpl={} stride_w={} (bpp={:.1f}) expected_bytesused={}",
             info_.width, info_.height, bpl, info_.stride_w, bpp_f, expected_bytesused_);
    return true;
}

bool VideoCapture::InitMmap() {
    struct v4l2_requestbuffers req{};
    req.count = kBufferCount;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (::ioctl(fd_, VIDIOC_REQBUFS, &req) < 0) {
        LOG_ERROR("VIDIOC_REQBUFS failed: {}", strerror(errno));
        return false;
    }
    if (req.count < 2) {
        LOG_ERROR("insufficient buffer memory");
        return false;
    }

    buffers_.resize(req.count);

    for (int i = 0; i < (int)req.count; ++i) {
        struct v4l2_buffer buf;
    std::memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (::ioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
            LOG_ERROR("VIDIOC_QUERYBUF failed: {}", strerror(errno));
            return false;
        }

        buffers_[i].length = buf.length;
        buffers_[i].start = ::mmap(nullptr, buf.length,
                                   PROT_READ | PROT_WRITE, MAP_SHARED,
                                   fd_, buf.m.offset);
        if (buffers_[i].start == MAP_FAILED) {
            LOG_ERROR("mmap failed: {}", strerror(errno));
            return false;
        }

        // 导出 dma-buf fd，供 RGA/MPP 零拷贝使用
        buffers_[i].dma_fd = ExportDmaBuf(i);
        if (buffers_[i].dma_fd < 0) return false;
    }
    return true;
}

int VideoCapture::ExportDmaBuf(int buffer_index) {
    struct v4l2_exportbuffer expbuf;
    std::memset(&expbuf, 0, sizeof(expbuf));
    expbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    expbuf.index = buffer_index;
    expbuf.flags = O_CLOEXEC;

    if (::ioctl(fd_, VIDIOC_EXPBUF, &expbuf) < 0) {
        LOG_ERROR("VIDIOC_EXPBUF failed: {}", strerror(errno));
        return -1;
    }
    return expbuf.fd;
}

void VideoCapture::QueueBuffer(int index) {
    struct v4l2_buffer buf;
    std::memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    ::ioctl(fd_, VIDIOC_QBUF, &buf);
}

bool VideoCapture::Start(BlockingQueue<Frame>* out_queue) {
    out_queue_ = out_queue;

    // 入队所有缓冲区并开启流
    for (int i = 0; i < (int)buffers_.size(); ++i)
        QueueBuffer(i);

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (::ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        LOG_ERROR("VIDIOC_STREAMON failed: {}", strerror(errno));
        return false;
    }

    running_ = true;
    thread_ = std::thread(&VideoCapture::CaptureLoop, this);
    return true;
}

void VideoCapture::Stop() {
    if (!running_.exchange(false)) return;

    // 先 STREAMOFF 唤醒阻塞的 select/DQBUF，让采集线程快速退出
    // （V4L2 STREAMOFF 会唤醒所有阻塞在 ioctl 上的线程，避免等 select 2s 超时）
    if (fd_ >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ::ioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    if (thread_.joinable()) thread_.join();

    // 标记所有 releaser 失活：后续 DmaBuffer 析构时跳过 QueueBuffer
    // （此时流已停止，归还 buffer 无意义；下次 Start 会重新 QBUF 所有 buffer）
    for (auto& r : releasers_) {
        if (r) r->alive.store(false, std::memory_order_release);
    }
}

void VideoCapture::CaptureLoop() {
    // DmaBuffer 通过 shared_ptr + 自定义删除器在下游用完后自动归还 V4L2。
    // 删除器捕获 BufferReleaser（持有 fd 副本和 alive 标志），解耦 VideoCapture 生命周期：
    //   - VideoCapture 析构后 fd_ 被 close，但 alive=false 使删除器跳过 ioctl
    //   - 即使删除器在 VideoCapture 析构后触发，也不会访问已释放的成员
    stat_last_ = std::chrono::steady_clock::now();

    while (running_) {
        // 等待缓冲区就绪（select/poll）
        // 超时由 select_timeout_ms_ 控制（默认200ms）：兼顾 CPU 唤醒开销与快速响应 Stop
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd_, &fds);
        struct timeval tv{0, select_timeout_ms_ * 1000};
        int r = ::select(fd_ + 1, &fds, nullptr, nullptr, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (!running_) break;  // 关停中，静默退出
            LOG_ERROR("[{}] select failed: {}, attempting recovery", log_tag_, strerror(errno));
            if (strategy_ == Strategy::kReboot) {
                LOG_ERROR("[{}] V4L2 select failed, strategy=reboot, rebooting system", log_tag_);
                WatchdogManager::HardRebootNow();  // 不返回
            }
            if (!Reopen()) break;
            continue;
        }
        if (r == 0) {
            // 连续超时计数，达到阈值触发重连
            if (++timeout_count_ >= timeout_threshold_) {
                LOG_ERROR("[{}] capture timeout x{} (USB may be disconnected), attempting recovery",
                         log_tag_, timeout_count_);
                timeout_count_ = 0;
                if (strategy_ == Strategy::kReboot) {
                    LOG_ERROR("[{}] V4L2 timeout, strategy=reboot, rebooting system", log_tag_);
                    WatchdogManager::HardRebootNow();  // 不返回
                }
                if (!Reopen()) break;
            } else {
                LOG_WARN("[{}] capture timeout (count={}/{})", log_tag_,
                         timeout_count_, timeout_threshold_);
            }
            continue;
        }

        // 出队一帧
        auto dq_t0 = std::chrono::steady_clock::now();
        struct v4l2_buffer buf;
        std::memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (::ioctl(fd_, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            if (!running_) break;  // 关停中 STREAMOFF 引发的 EINVAL，正常退出不走重连
            LOG_ERROR("[{}] VIDIOC_DQBUF failed: {}, attempting recovery", log_tag_, strerror(errno));
            if (strategy_ == Strategy::kReboot) {
                LOG_ERROR("[{}] V4L2 DQBUF failed, strategy=reboot, rebooting system", log_tag_);
                WatchdogManager::HardRebootNow();  // 不返回
            }
            if (!Reopen()) break;
            continue;
        }

        // === 帧诊断（移植自 v4l_capture.cpp）===
        // 诊断 1：V4L2_BUF_FLAG_ERROR 检查（信号丢失、同步错误等），坏帧跳过不进编码器
        if (buf.flags & V4L2_BUF_FLAG_ERROR) {
            stat_error_flag_++;
            LOG_WARN("[{}] V4L2 buf[{}] error flag 0x{:x}, requeue (count={})",
                     log_tag_, buf.index, buf.flags, stat_error_flag_);
            QueueBuffer(buf.index);  // 归还队列，不交给下游
            continue;
        }

        // 诊断 2：sequence 连续性检查（内核丢帧检测）
        // V4L2 每采集一帧 sequence += 1，不连续说明内核丢帧（USB 带宽不足/sensor 丢行）
        if (has_last_seq_) {
            uint32_t expected_seq = last_sequence_ + 1;
            if (buf.sequence != expected_seq) {
                uint32_t lost = (buf.sequence > expected_seq)
                                ? (buf.sequence - expected_seq) : 0;
                stat_dropped_ += lost;
                LOG_WARN("[{}] frame drop! seq {} -> {} (lost {})",
                         log_tag_, last_sequence_, buf.sequence, lost);
            }
        }
        last_sequence_ = buf.sequence;
        has_last_seq_  = true;

        // 诊断 3：bytesused 完整性检查
        // 小于预期说明 USB 传输不完整，会产生亮条/撕裂
        if (expected_bytesused_ > 0 && buf.bytesused < expected_bytesused_) {
            stat_incomplete_++;
            if (stat_incomplete_ <= 5 || stat_incomplete_ % 100 == 0) {
                LOG_WARN("[{}] incomplete frame! bytesused={} expected={} (seq={})",
                         log_tag_, buf.bytesused, expected_bytesused_, buf.sequence);
            }
        }

        // 成功取帧：重置超时计数
        timeout_count_ = 0;
        auto dq_t1 = std::chrono::steady_clock::now();
        stat_dqbuf_us_ += std::chrono::duration_cast<std::chrono::microseconds>(dq_t1 - dq_t0).count();

        int idx = buf.index;
        // 构造 DmaBuffer，删除器通过 BufferReleaser 归还 V4L2 buffer
        // 注意：size 用 buffer 完整分配大小（非 bytesused），确保 MPP 导入正确
        // ptr 保存 V4L2 mmap 地址，供 RGAConverter fallback 路径做 cache 同步
        // v4l2_mmap=true 标记此 buffer 需走 importbuffer_virtualaddr 路径
        auto* raw = new DmaBuffer(buffers_[idx].dma_fd, buffers_[idx].length,
                                  buffers_[idx].start);
        raw->v4l2_mmap = true;
        auto dma_buf = std::shared_ptr<DmaBuffer>(
            raw,
            [rel = releasers_[idx], log_tag = log_tag_](DmaBuffer* p) {
                if (rel->alive.load(std::memory_order_acquire)) {
                    // alive=true：buffer 循环复用，只 QBUF 归还，不释放 fd/mmap
                    struct v4l2_buffer buf;
                    std::memset(&buf, 0, sizeof(buf));
                    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                    buf.memory = V4L2_MEMORY_MMAP;
                    buf.index = rel->index;
                    if (::ioctl(rel->fd, VIDIOC_QBUF, &buf) < 0) {
                        int err = errno;
                        rel->qbuf_fail_count.fetch_add(1, std::memory_order_relaxed);
                        rel->last_errno.store(err, std::memory_order_relaxed);
                        rel->last_fail_us.store(NowUs(), std::memory_order_relaxed);
                        uint32_t fail = rel->qbuf_fail_count.load();
                        if (fail <= 5 || fail % 100 == 0) {
                            LOG_ERROR("[{}] QBUF failed: buf={}, errno={}({}), fail_count={}",
                                      log_tag, rel->index, err, strerror(err), fail);
                        }
                    } else {
                        rel->qbuf_success_count.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    // alive=false：buffer 已退役（Stop/Reopen），释放 fd 和 mmap 区域
                    // 所有权由 V4l2Buffer 移交（CleanupDevice/析构设置 dma_fd=-1, start=nullptr）
                    if (p->fd >= 0) { ::close(p->fd); p->fd = -1; }
                    if (p->v4l2_mmap && p->ptr != nullptr && p->ptr != MAP_FAILED) {
                        ::munmap(p->ptr, p->size);
                        p->ptr = nullptr;
                    }
                }
                delete p;
            });

        Frame frame;
        frame.info = info_;
        frame.buf = std::move(dma_buf);
        frame.pts = NowUs();

        // ── 源帧率测量 + 输出帧率限制 ──
        // 相机固定 50fps 且 VIDIOC_S_PARM 无效时：按实测源帧率判断是否需要抽帧下送。
        // 配置目标帧率与源帧率一致（如都 50fps）时完全不启用，保持每帧下发。
        auto pace_now = std::chrono::steady_clock::now();
        if (fps_win_ts_.time_since_epoch().count() == 0) {
            fps_win_ts_ = pace_now;
        }
        fps_win_count_++;
        if (pace_now - fps_win_ts_ >= std::chrono::seconds(1)) {
            src_fps_measured_ = static_cast<int>(fps_win_count_);
            fps_win_count_ = 0;
            fps_win_ts_ = pace_now;
            // 源帧率明显高于目标(>10%)才启用抽帧，避免测量抖动误判
            bool on = (fps_ > 0 && src_fps_measured_ > fps_ * 1.1);
            if (on != fps_limit_on_) {
                fps_limit_on_ = on;
                fps_accum_ = 0.0;
                fps_pace_ts_ = pace_now;
                LOG_INFO("[{}] source {}fps -> target {}fps, frame rate limit {}",
                         log_tag_, src_fps_measured_, fps_,
                         on ? "enabled" : "disabled");
            }
        }

        bool publish = true;
        if (fps_limit_on_ && fps_ > 0) {
            double dt = std::chrono::duration<double>(pace_now - fps_pace_ts_).count();
            fps_pace_ts_ = pace_now;
            if (dt > 0.5) dt = 1.0 / fps_;   // 长时间停顿后不做补偿
            fps_accum_ += dt * fps_;
            if (fps_accum_ >= 1.0) {
                fps_accum_ -= 1.0;
            } else {
                publish = false;             // 丢弃该帧：buffer 由 shared_ptr 析构自动归还
            }
            if (fps_accum_ > 2.0) fps_accum_ = 2.0;  // 防止卡顿后突发补帧
        }

        // 门控检查：关闭时跳过 Push，但仍喂狗（相机仍在正常采集）
        // 与 DvsCapture 同架构：相机始终 DQBUF→QBUF 保持活跃，
        // 只有推送到下游队列被门控拦截，避免 USB 空闲后 autosuspend
        if (publish && (!stream_gate_ || stream_gate_->load(std::memory_order_acquire))) {
            // 推送到下游队列（短超时：队列满时快速丢帧，保证实时性）
            if (!out_queue_->Push(std::move(frame), 100)) {
                // Push 返回 false 有两种情况：
                //   1) 队列满（超时）：丢帧继续，buffer 由 shared_ptr 析构自动归还
                //   2) 队列已停止（下游关闭）：应立即退出采集线程，避免停止后空转
                if (out_queue_->IsStopped()) {
                    LOG_INFO("[{}] downstream queue stopped, exiting capture loop", log_tag_);
                    break;
                }
            }
        }
        stat_frames_++;
        if (publish) stat_pub_++;
        if (watchdog_feed_) watchdog_feed_();

        // 每3秒输出耗时统计 + 诊断摘要
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            uint64_t total_fail = GetTotalQbufFailCount();
            // 按真实耗时换算帧率（in=采集帧率，out=实际下发帧率）
            double elapsed_s = std::chrono::duration<double>(now - stat_last_).count();
            if (elapsed_s <= 0.0) elapsed_s = 3.0;
            double in_fps  = stat_frames_ / elapsed_s;
            double out_fps = stat_pub_ / elapsed_s;
            // 正常路径无异常时用 INFO；有任一诊断计数 > 0 时升级为 WARN
            bool has_diag = (stat_dropped_ > 0 || stat_incomplete_ > 0 ||
                             stat_error_flag_ > 0 || total_fail > 0);
            if (has_diag) {
                LOG_WARN("[{}] V4L2 stats: {:.1f} in / {:.1f} out fps, dqbuf={}ms, drops={}, incomplete={}, err_flag={}, qbuf_fail={}",
                         log_tag_, in_fps, out_fps,
                         stat_dqbuf_us_ / 1000.0,
                         stat_dropped_, stat_incomplete_, stat_error_flag_, total_fail);
            } else {
                LOG_INFO("[{}] V4L2 stats: {:.1f} in / {:.1f} out fps, dqbuf={}ms",
                         log_tag_, in_fps, out_fps,
                         stat_dqbuf_us_ / 1000.0);
            }
            stat_frames_ = 0;
            stat_pub_ = 0;
            stat_dqbuf_us_ = 0;
            stat_dropped_ = 0;
            stat_incomplete_ = 0;
            stat_error_flag_ = 0;
            stat_last_ = now;
        }
    }
}

// === 错误监控接口实现 ===

bool VideoCapture::HasQbufError() const {
    // 检查任一 buffer 是否有显著 QBUF 失败（超过 10 次）
    static constexpr uint32_t kErrorThreshold = 10;
    for (const auto& rel : releasers_) {
        if (rel && rel->qbuf_fail_count.load(std::memory_order_acquire) >= kErrorThreshold) {
            return true;
        }
    }
    return false;
}

uint64_t VideoCapture::GetTotalQbufFailCount() const {
    uint64_t total = 0;
    for (const auto& rel : releasers_) {
        if (rel) total += rel->qbuf_fail_count.load(std::memory_order_acquire);
    }
    return total;
}

uint32_t VideoCapture::GetQbufFailCount(int buffer_index) const {
    if (buffer_index < 0 || buffer_index >= (int)releasers_.size()) return 0;
    if (!releasers_[buffer_index]) return 0;
    return releasers_[buffer_index]->qbuf_fail_count.load(std::memory_order_acquire);
}

int VideoCapture::GetLastQbufErrno(int buffer_index) const {
    if (buffer_index < 0 || buffer_index >= (int)releasers_.size()) return 0;
    if (!releasers_[buffer_index]) return 0;
    return releasers_[buffer_index]->last_errno.load(std::memory_order_acquire);
}

// === USB 热插拔自动重连实现 ===

void VideoCapture::CleanupDevice() {
    // 先停止流
    if (fd_ >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ::ioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    // 标记所有 releaser 失活，后续 DmaBuffer 析构跳过 QBUF
    for (auto& r : releasers_) {
        if (r) r->alive.store(false, std::memory_order_release);
    }
    // === 引用计数安全：不立即 munmap 或 close dma_fd ===
    // 下游编码线程可能还持有 shared_ptr<DmaBuffer>，立即释放会导致 use-after-free
    // dma_fd 关闭后 MPP 内部已 dup 的副本仍有效；mmap 区域保留到对象析构统一清理
    // 短暂等待：让下游队列中的 shared_ptr 自然析构（队列满时 Push 失败会立即归还）
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // 仅清理 fd 引用，mmap 区域由 V4l2Buffer 析构在对象销毁时统一释放
    for (auto& b : buffers_) {
        // 移交所有权给 DmaBuffer 删除器：alive=false 时负责 close fd + munmap
        // V4l2Buffer 析构见 dma_fd=-1 / start=nullptr 时跳过，避免与下游使用中的 buffer 冲突
        b.dma_fd = -1;   // 标记已移交，析构不再 close
        b.start  = nullptr;  // 标记已移交，析构不再 munmap
    }
    buffers_.clear();   // V4l2Buffer 析构跳过（dma_fd=-1, start=nullptr）
    releasers_.clear();
    // 关闭设备 fd
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
}

bool VideoCapture::Reopen() {
    // Stop() 已触发时禁止进入重连：STREAMOFF 会让阻塞的 DQBUF 返回 EINVAL，
    // 若不拦截，关停时会误走一遍 reconnect + USB reset + 等待流程
    if (!running_) return false;
    LOG_WARN("[{}] USB reconnect attempt {}/{}", log_tag_, reconnect_count_ + 1, max_reconnect_);

    // === 关键改进：先尝试 USB 软件重置（接近物理拔插效果）===
    // 在 close 之前通过 USBDEVFS_RESET ioctl 或 /sys authorized 控制，
    // 触发内核重新枚举 USB 设备、重置固件状态，而非仅关闭 fd
    // 这能处理：endpoint stall、固件卡死、URB 超时累积等硬件层问题
    ResetUsbDevice();

    // 清理旧设备资源
    CleanupDevice();

    // 等待 USB 重新枚举（递增延迟：第1次=base，第2次=base+1...）
    // USB 软件重置后内核需要时间完成重新枚举
    int delay_s = reconnect_delay_s_ + reconnect_count_;
    LOG_INFO("[{}] waiting {}s for USB re-enumeration...", log_tag_, delay_s);
    for (int i = 0; i < delay_s * 10 && running_; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!running_) return false;

    // 尝试重新打开设备
    fd_ = ::open(device_.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd_ < 0) {
        LOG_ERROR("[{}] reopen device failed: {}", log_tag_, strerror(errno));
        if (++reconnect_count_ >= max_reconnect_) {
            LOG_ERROR("[{}] max reconnect attempts reached, giving up", log_tag_);
            return false;
        }
        return false;  // CaptureLoop 会 break，由 watchdog 决定是否 reboot
    }

    // 重新初始化：QUERYCAP → SetFormat → SetFps → InitMmap → 重建 releasers
    struct v4l2_capability cap;
    std::memset(&cap, 0, sizeof(cap));
    if (::ioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0) {
        LOG_ERROR("[{}] reopen QUERYCAP failed: {}", log_tag_, strerror(errno));
        ::close(fd_); fd_ = -1;
        if (++reconnect_count_ >= max_reconnect_) return false;
        return false;
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
        !(cap.capabilities & V4L2_CAP_STREAMING)) {
        LOG_ERROR("[{}] reopened device lacks capture/streaming capability", log_tag_);
        ::close(fd_); fd_ = -1;
        if (++reconnect_count_ >= max_reconnect_) return false;
        return false;
    }
    if (!SetFormat() || !InitMmap()) {
        LOG_ERROR("[{}] reopen SetFormat/InitMmap failed", log_tag_);
        ::close(fd_); fd_ = -1;
        if (++reconnect_count_ >= max_reconnect_) return false;
        return false;
    }

    // 重建 releasers
    releasers_.clear();
    releasers_.resize(buffers_.size());
    for (size_t i = 0; i < buffers_.size(); ++i) {
        releasers_[i] = std::make_shared<BufferReleaser>();
        releasers_[i]->fd = fd_;
        releasers_[i]->index = (int)i;
    }

    // 入队所有缓冲区并开启流
    for (int i = 0; i < (int)buffers_.size(); ++i)
        QueueBuffer(i);
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (::ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        LOG_ERROR("[{}] reopen STREAMON failed: {}", log_tag_, strerror(errno));
        CleanupDevice();
        if (++reconnect_count_ >= max_reconnect_) return false;
        return false;
    }

    // 重连成功：重置计数
    LOG_INFO("[{}] USB reconnect successful (attempt {}/{})", log_tag_,
             reconnect_count_ + 1, max_reconnect_);
    reconnect_count_ = 0;
    timeout_count_ = 0;
    stat_last_ = std::chrono::steady_clock::now();
    has_last_seq_ = false;  // 重连后 sequence 重新计数，避免误报丢帧
    return true;
}

// === USB 软件重置 ===
// 通过两种方式尝试重置 USB 设备，接近物理拔插效果：
//   方式1: /sys/bus/usb/.../authorized 控制 - 断开再连接（最接近物理拔插）
//   方式2: USBDEVFS_RESET ioctl - 让内核重置 USB 设备（重新枚举、重置固件）
//
// 关键：只重置本通道对应的 USB 摄像头，绝不误操作另一路相机或网卡
// 定位原理：/dev/video0 → /sys/class/video4linux/video0/device → USB 设备 sysfs 路径
bool VideoCapture::ResetUsbDevice() {
    LOG_INFO("[{}] attempting USB software reset for device {}", log_tag_, device_);

    // 第一步：精确定位本通道对应的 USB 设备 sysfs 路径
    std::string usb_sys_path = FindUsbSysPath();
    if (usb_sys_path.empty()) {
        LOG_WARN("[{}] USB sys path not found, cannot reset precisely, skipping", log_tag_);
        return false;
    }

    // 打印设备信息，便于确认操作的是哪路相机（不会误操作另一路）
    std::string id_vendor   = ReadSysFile(usb_sys_path + "/idVendor");
    std::string id_product  = ReadSysFile(usb_sys_path + "/idProduct");
    std::string serial      = ReadSysFile(usb_sys_path + "/serial");
    std::string product     = ReadSysFile(usb_sys_path + "/product");
    std::string busnum      = ReadSysFile(usb_sys_path + "/busnum");
    std::string devnum      = ReadSysFile(usb_sys_path + "/devnum");
    LOG_INFO("[{}] target USB device: path={} vendor={} product={} serial={} name={} bus={} dev={}",
             log_tag_, usb_sys_path, id_vendor, id_product, serial, product, busnum, devnum);

    // === 方式1: authorized 控制（最接近物理拔插）===
    std::string sys_authorized = usb_sys_path + "/authorized";
    LOG_INFO("[{}] USB reset via /sys authorized: {}", log_tag_, sys_authorized);
    std::ofstream auth_file(sys_authorized);
    if (auth_file.is_open()) {
        auth_file << "0";
        auth_file.flush();
        auth_file.close();
        LOG_INFO("[{}] USB device deauthorized (simulated unplug)", log_tag_);

        // 等待设备断开稳定（分段等待，期间响应 Stop 请求）
        for (int i = 0; i < 5 && running_; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

        auth_file.open(sys_authorized);
        if (auth_file.is_open()) {
            auth_file << "1";
            auth_file.flush();
            auth_file.close();
            LOG_INFO("[{}] USB device reauthorized (simulated re-plug)", log_tag_);
            // 等待内核重新枚举完成（分段等待，期间响应 Stop 请求）
            for (int i = 0; i < 10 && running_; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return true;
        }
    }
    LOG_WARN("[{}] failed to control /sys authorized (need udev rules for permission)", log_tag_);

    // === 方式2: USBDEVFS_RESET ioctl（fallback）===
    // 精确打开本设备对应的 /dev/bus/usb/<bus>/<devnum>，只重置这一个设备
    // 注意：绝不遍历所有 USB 设备，避免误重置另一路相机或网卡
    if (!busnum.empty() && !devnum.empty()) {
        // 补零对齐：bus 2 位，devnum 3 位（/dev/bus/usb/001/002 格式）
        char bus_buf[8], dev_buf[8];
        std::snprintf(bus_buf, sizeof(bus_buf), "%03d", std::atoi(busnum.c_str()));
        std::snprintf(dev_buf, sizeof(dev_buf), "%03d", std::atoi(devnum.c_str()));
        std::string usb_dev_file = std::string("/dev/bus/usb/") + bus_buf + "/" + dev_buf;
        LOG_INFO("[{}] USBDEVFS_RESET on {}", log_tag_, usb_dev_file);
        int usb_fd = ::open(usb_dev_file.c_str(), O_WRONLY);
        if (usb_fd >= 0) {
            int ret = ::ioctl(usb_fd, USBDEVFS_RESET, 0);
            ::close(usb_fd);
            if (ret == 0) {
                LOG_INFO("[{}] USBDEVFS_RESET succeeded on {}", log_tag_, usb_dev_file);
                // 等待重新枚举（分段等待，期间响应 Stop 请求）
                for (int i = 0; i < 10 && running_; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                return true;
            }
            LOG_WARN("[{}] USBDEVFS_RESET failed on {}: {}", log_tag_, usb_dev_file, strerror(errno));
        } else {
            LOG_WARN("[{}] cannot open {}: {}", log_tag_, usb_dev_file, strerror(errno));
        }
    } else {
        LOG_WARN("[{}] cannot read busnum/devnum, USBDEVFS_RESET skipped", log_tag_);
    }

    LOG_WARN("[{}] USB software reset failed (all methods), falling back to simple reopen", log_tag_);
    return false;
}

// 读取 sysfs 文件内容（单行，去空白）
std::string VideoCapture::ReadSysFile(const std::string& path) {
    std::ifstream f(path);
    std::string val;
    if (f.is_open()) {
        std::getline(f, val);
        // 去除尾部空白
        while (!val.empty() && (val.back() == '\n' || val.back() == '\r' ||
               val.back() == ' ' || val.back() == '\t')) {
            val.pop_back();
        }
    }
    return val;
}

// 查找 V4L2 设备对应的 USB sysfs 路径
// 支持三种设备路径格式：
//   1. /dev/video0            → 直接通过 /sys/class/video4linux/video0/device 查找
//   2. /dev/v4l/by-id/usb-... → 先解析为 /dev/videoN，再走方式1
//   3. /dev/v4l/by-path/...   → 同上
//
// 原理：V4L2 设备的 /sys/class/video4linux/videoN/device 是符号链接，
// 指向该 V4L2 设备所属的 USB 设备的 sysfs 路径。
// realpath() 解析后得到 /sys/devices/.../X-Y 形式，
// 通过 /sys/bus/usb/devices/ 的符号链接验证并返回规范的 USB 设备路径。
//
// by-id 路径的优势：内含 VID/PID/serial，不会因插入顺序变化而改变
std::string VideoCapture::FindUsbSysPath() {
    // 如果是 by-id 或 by-path 路径，先解析为 /dev/videoN
    std::string video_dev = device_;
    if (video_dev.find("/dev/v4l/by-id/") == 0 || video_dev.find("/dev/v4l/by-path/") == 0) {
        char resolved_dev[PATH_MAX];
        if (::realpath(video_dev.c_str(), resolved_dev) != nullptr) {
            video_dev = resolved_dev;
            LOG_INFO("[{}] resolved by-id/by-path to {}", log_tag_, video_dev);
        } else {
            LOG_WARN("[{}] cannot resolve {}: {}", log_tag_, video_dev, strerror(errno));
            // 尝试直接用 by-id 路径在 /sys 中查找
            // /dev/v4l/by-id/usb-VOT_VOT_UVC_202505161451-video-index0
            // → /sys/class/video4linux/*/device/... 的反查比较复杂，这里直接 fallback
        }
    }

    // 从设备名提取 video 设备号：/dev/video0 → video0
    std::string video_name;
    size_t pos = video_dev.find_last_of('/');
    if (pos != std::string::npos) {
        video_name = video_dev.substr(pos + 1);
    } else {
        video_name = video_dev;
    }

    // 读取 /sys/class/video4linux/<video_name>/device 的符号链接
    std::string sys_link = "/sys/class/video4linux/" + video_name + "/device";
    char buf[1024];
    ssize_t len = ::readlink(sys_link.c_str(), buf, sizeof(buf) - 1);
    if (len <= 0) {
        // 不是符号链接，可能直接是目录
        if (::access(sys_link.c_str(), F_OK) == 0) {
            return sys_link;
        }
        LOG_WARN("[{}] readlink {} failed: {}", log_tag_, sys_link, strerror(errno));
        return "";
    }
    buf[len] = '\0';
    std::string link_target(buf);

    // 解析符号链接，找到 USB 设备路径
    // link_target 可能是 ../../../1-1.2 这样的相对路径
    std::string base_dir = "/sys/class/video4linux/" + video_name;
    std::string full_path = base_dir + "/" + link_target;
    char resolved[PATH_MAX];
    if (::realpath(full_path.c_str(), resolved) != nullptr) {
        std::string resolved_str(resolved);
        // /sys/class/video4linux/videoN/device 通常指向 USB *接口* 目录（如 3-1.2:1.0），
        // 而 idVendor/idProduct/authorized 位于其父级的 USB *设备* 目录（如 3-1.2）。
        // 沿父目录向上查找，直到发现含 idVendor 的设备目录（不越过 /sys/devices 顶层）
        std::string dev_dir = resolved_str;
        while (dev_dir.rfind("/sys/devices/", 0) == 0 &&
               ::access((dev_dir + "/idVendor").c_str(), F_OK) != 0) {
            size_t slash = dev_dir.find_last_of('/');
            if (slash == std::string::npos || slash <= strlen("/sys/devices")) break;
            dev_dir.resize(slash);
        }
        if (::access((dev_dir + "/idVendor").c_str(), F_OK) == 0) {
            // 尝试 /sys/bus/usb/devices/X-Y 形式（authorized 在该路径下也可写）
            // 取末尾的设备名（如 1-1.2 或 3-1.2）
            std::string dev_name = dev_dir.substr(dev_dir.find_last_of('/') + 1);
            std::string bus_path = "/sys/bus/usb/devices/" + dev_name;
            if (::access((bus_path + "/authorized").c_str(), F_OK) == 0) {
                return bus_path;
            }
            // 回退到 realpath 解析的设备目录
            return dev_dir;
        }
        LOG_WARN("[{}] resolved path {} has no idVendor, not a USB device", log_tag_, resolved_str);
    }

    return "";
}
