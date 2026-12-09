/*
 * Pipeline.cpp - 流水线管理实现（支持多数据源）
 */
#include "Pipeline.h"

#include <cstdio>
#include "Logger.h"

Pipeline::Pipeline() {}

Pipeline::~Pipeline() {
    Stop();
}

void Pipeline::SetVideoSource(std::unique_ptr<IVideoSource> source) {
    source_ = std::move(source);
}

bool Pipeline::Prepare(const PipelineConfig& cfg) {
    cfg_ = cfg;

    // 0. 设置各模块日志标识（通道名）
    const std::string& tag = cfg_.name;
    converter_.SetLogTag(tag);
    encoder_.SetLogTag(tag);

    // 0b. 按 backend 实例化发送器
    //     socket: 自研私有协议（默认，低开销，收发两端配套）
    //     gst:    GStreamer RTP/UDP（标准播放器可拉流，需 HAVE_GSTREAMER 编译）
    if (cfg_.backend == "gst") {
#ifdef HAVE_GSTREAMER
        sender_ = std::make_unique<GstSender>();
#else
        LOG_ERROR("backend=gst but GStreamer not compiled (HAVE_GSTREAMER off), "
                  "channel [{}] will fail to start; install gstreamer-1.0 "
                  "and rebuild, or set backend=socket", tag);
        sender_ = std::make_unique<GstSender>();  // stub：Start 会失败并提示
#endif
    } else {
        sender_ = std::make_unique<StreamSender>();
    }
    sender_->SetLogTag(tag);

    // 1. 数据源由 SourceFactory 创建并经 SetVideoSource 注入
    //    Pipeline 不感知具体类型，新增数据源类型无需修改此处
    IVideoSource* src = source_.get();
    if (!src) {
        LOG_ERROR("no video source injected for channel [{}] "
                  "(must call SetVideoSource before Prepare)", tag);
        return false;
    }
    src->SetLogTag(tag);   // 统一设置数据源日志标识
    source_ptr_ = src;

    // 1b. 将看门狗喂狗回调传递给数据源
    if (watchdog_feed_) {
        src->SetWatchdogFeed(watchdog_feed_);
    }

    // 2. 创建连接队列
    int cap = cfg_.queue_cap;
    cap_queue_  = std::make_unique<BlockingQueue<Frame>>(cap);
    nv12_queue_ = std::make_unique<BlockingQueue<Frame>>(cap);
    enc_queue_  = std::make_unique<BlockingQueue<EncPacket>>(cap);

    // 3. 打开数据源（耗时操作：V4L2 设备初始化 / DVS SDK 枚举+openCamera+start）
    if (!src->Open()) {
        LOG_ERROR("VideoSource open failed");
        return false;
    }
    const FrameInfo& src_info = src->GetFrameInfo();

    // 4. 初始化 RGA 转换器（输出 NV12）
    FrameInfo nv12_info;
    nv12_info.width    = src_info.width;
    nv12_info.height   = src_info.height;
    nv12_info.stride_w = AlignUp(src_info.width, 16);
    nv12_info.stride_h = AlignUp(src_info.height, 16);
    nv12_info.format   = PixelFmt::NV12;
    if (!converter_.Init(nv12_info, cap + 1)) {
        LOG_ERROR("RGAConverter init failed");
        return false;
    }

    // 5. 初始化 MPP 编码器
    EncoderConfig enc_cfg;
    enc_cfg.width       = src_info.width;
    enc_cfg.height      = src_info.height;
    enc_cfg.fps         = (cfg_.source_type == SourceType::DVS_CAMERA)
                          ? cfg_.dvs_cfg.fps : cfg_.cap_fps;
    enc_cfg.gop         = cfg_.gop;
    enc_cfg.bitrate     = cfg_.bitrate;
    enc_cfg.profile     = cfg_.profile;
    enc_cfg.level       = cfg_.level;
    enc_cfg.rc_mode     = cfg_.rc_mode;
    enc_cfg.qp_init     = cfg_.qp_init;
    enc_cfg.low_latency = cfg_.low_latency;
    if (!encoder_.Init(enc_cfg)) {
        LOG_ERROR("MPPEncoder init failed");
        return false;
    }

    // 6. 初始化网络发送器（1..N 个目标）
    std::vector<std::string> targets = cfg_.servers;
    if (targets.empty() && !cfg_.server_ip.empty()) targets.push_back(cfg_.server_ip);
    if (targets.size() > 1 && cfg_.backend != "gst") {
        // 自研 socket 后端目前只支持单目标，避免"配置了但只发一路"的静默行为
        LOG_WARN("channel [{}] {} targets require backend=gst, current backend={}, only first target used",
                 tag, targets.size(), cfg_.backend.c_str());
        targets.resize(1);
    }
    sender_->Init(targets.empty() ? cfg_.server_ip : targets.front(),
                  cfg_.server_port, cfg_.transport);
    sender_->SetServers(targets, cfg_.server_port);

    // 7. 逆序启动下游三阶段（sender / encoder / converter）
    //    数据源采集线程由 StartSources() 启动，实现多通道首帧对齐
    if (!sender_->Start(enc_queue_.get())) {
        LOG_ERROR("StreamSender start failed");
        return false;
    }
    if (!encoder_.Start(nv12_queue_.get(), enc_queue_.get())) {
        LOG_ERROR("MPPEncoder start failed");
        return false;
    }
    if (!converter_.Start(cap_queue_.get(), nv12_queue_.get())) {
        LOG_ERROR("RGAConverter start failed");
        return false;
    }

    prepared_.store(true);
    const char* src_name = (cfg_.source_type == SourceType::DVS_CAMERA)
                           ? "DVS" : "V4L2";
    std::string dest;
    for (size_t i = 0; i < targets.size(); ++i) {
        if (i) dest += ", ";
        dest += targets[i] + ":" + std::to_string(cfg_.server_port);
    }
    LOG_INFO("Pipeline prepared [{}]: {}x{}@{} -> {} ({} target(s), {}/{})",
             src_name, src_info.width, src_info.height,
             enc_cfg.fps, dest, targets.size(),
             cfg_.backend.c_str(),
             cfg_.transport == Transport::UDP ? "UDP" : "TCP");
    return true;
}

bool Pipeline::StartSources() {
    if (!prepared_.load()) {
        LOG_ERROR("StartSources called before Prepare, channel [{}]", cfg_.name);
        return false;
    }
    IVideoSource* src = source_ptr_;
    if (!src) {
        LOG_ERROR("StartSources: source not available, channel [{}]", cfg_.name);
        return false;
    }
    if (!src->Start(cap_queue_.get())) {
        LOG_ERROR("VideoSource start failed, channel [{}]", cfg_.name);
        return false;
    }
    running_ = true;
    LOG_INFO("Pipeline sources started [{}]", cfg_.name);
    return true;
}

bool Pipeline::PauseSources() {
    if (!running_.exchange(false)) return false;
    IVideoSource* src = source_ptr_;
    if (src) src->Stop();
    // 不推 EOS、不停下游：converter/encoder/sender 线程阻塞于空队列 Pop(~0 CPU)
    // 设备 fd 保持 open(VideoCapture::Stop 仅 STREAMOFF+join,不关 fd)
    // 恢复时调用 StartSources() 即可
    LOG_INFO("Pipeline sources paused [{}] (downstream idle)", cfg_.name);
    return true;
}

bool Pipeline::Start(const PipelineConfig& cfg) {
    if (!Prepare(cfg)) return false;
    return StartSources();
}

void Pipeline::Stop() {
    if (!running_.exchange(false)) return;

    LOG_INFO("Pipeline stopping...");
    // 数据源由工厂注入，停止采集线程
    IVideoSource* src = source_.get();
    // 1. 停止数据源（不再产生新帧）
    if (src) src->Stop();

    // 2. 向采集队列推送 EOS（队列未停止，Push 可成功入队）
    Frame eos_frame;
    eos_frame.eos = true;
    cap_queue_->Push(std::move(eos_frame));

    // 3. 停止转换器（会处理 EOS 并向 nv12_queue 传递，然后退出）
    converter_.Stop();
    cap_queue_->Stop();

    // 4. 停止编码器（会处理 EOS 并向 enc_queue 传递，然后退出）
    encoder_.Stop();
    nv12_queue_->Stop();

    // 5. 停止发送器（会处理 EOS 然后退出）
    sender_->Stop();
    // 编码器输出采用零拷贝（EncPacket 直接引用 MPP packet），
    // 必须在 encoder_ 析构（mpp_destroy）之前清空残留 packet，
    // 否则 shared_ptr 的 deleter 会在 MPP 上下文销毁后访问它。
    {
        EncPacket leftover;
        while (enc_queue_->Pop(leftover, 0)) {}
    }
    enc_queue_->Stop();

    LOG_INFO("Pipeline stopped");
}
