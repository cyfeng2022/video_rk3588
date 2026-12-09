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
    // 同一实例只允许 Prepare 一次：队列会被重建，而下游线程持有其裸指针，
    // 重复 Prepare 会造成悬垂访问。需要重建通道请创建新的 Pipeline 实例。
    if (prepare_called_.exchange(true)) {
        LOG_ERROR("Prepare() already called on this Pipeline instance, channel [{}]", cfg.name);
        return false;
    }
    if (torn_down_.load()) {
        LOG_ERROR("Prepare() after Stop() is not supported, channel [{}]", cfg.name);
        return false;
    }

    cfg_ = cfg;

    // 0. 设置各模块日志标识（通道名）
    const std::string& tag = cfg_.name;
    converter_.SetLogTag(tag);
    encoder_.SetLogTag(tag);

    // === 配置校验：先于耗时的设备初始化执行 ===
    if (cfg_.queue_cap < 1) {
        LOG_ERROR("invalid queue_cap={} (must be >= 1), channel [{}]", cfg_.queue_cap, tag);
        return false;
    }
    if (cfg_.server_port <= 0 || cfg_.server_port > 65535) {
        LOG_ERROR("invalid server_port={}, channel [{}]", cfg_.server_port, tag);
        return false;
    }

    // 推流目标：servers 优先，其次 server_ip；空目标直接失败，
    // 避免“准备成功但永远不出流”的静默通道。
    std::vector<std::string> targets = cfg_.servers;
    if (targets.empty() && !cfg_.server_ip.empty()) targets.push_back(cfg_.server_ip);
    if (targets.empty()) {
        LOG_ERROR("no stream target configured (servers/server_ip empty), channel [{}]", tag);
        return false;
    }
    if (targets.size() > 1 && cfg_.backend != "gst") {
        // 自研 socket 后端目前只支持单目标，避免"配置了但只发一路"的静默行为
        LOG_WARN("channel [{}] {} targets require backend=gst, current backend={}, only first target used",
                 tag, targets.size(), cfg_.backend.c_str());
        targets.resize(1);
    }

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
        LOG_ERROR("[{}] VideoSource open failed", tag);
        AbortPrepare();
        return false;
    }
    const FrameInfo& src_info = src->GetFrameInfo();
    if (src_info.width <= 0 || src_info.height <= 0) {
        LOG_ERROR("[{}] invalid source frame size {}x{}", tag,
                  src_info.width, src_info.height);
        AbortPrepare();
        return false;
    }

    // 4. 初始化 RGA 转换器（输出 NV12）
    FrameInfo nv12_info;
    nv12_info.width    = src_info.width;
    nv12_info.height   = src_info.height;
    nv12_info.stride_w = AlignUp(src_info.width, 16);
    nv12_info.stride_h = AlignUp(src_info.height, 16);
    nv12_info.format   = PixelFmt::NV12;
    if (!converter_.Init(nv12_info, cap + 1)) {
        LOG_ERROR("[{}] RGAConverter init failed", tag);
        AbortPrepare();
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
        LOG_ERROR("[{}] MPPEncoder init failed", tag);
        AbortPrepare();
        return false;
    }

    // 6. 初始化网络发送器（1..N 个目标，targets 已在前置校验中解析）
    sender_->Init(targets.front(), cfg_.server_port, cfg_.transport);
    sender_->SetServers(targets, cfg_.server_port);

    // 7. 逆序启动下游三阶段（sender / encoder / converter）
    //    数据源采集线程由 StartSources() 启动，实现多通道首帧对齐
    if (!sender_->Start(enc_queue_.get())) {
        LOG_ERROR("[{}] StreamSender start failed", tag);
        AbortPrepare();
        return false;
    }
    if (!encoder_.Start(nv12_queue_.get(), enc_queue_.get())) {
        LOG_ERROR("[{}] MPPEncoder start failed", tag);
        AbortPrepare();
        return false;
    }
    if (!converter_.Start(cap_queue_.get(), nv12_queue_.get())) {
        LOG_ERROR("[{}] RGAConverter start failed", tag);
        AbortPrepare();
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
    if (torn_down_.load()) {
        LOG_ERROR("StartSources called after Stop, channel [{}]", cfg_.name);
        return false;
    }
    if (!prepared_.load()) {
        LOG_ERROR("StartSources called before Prepare, channel [{}]", cfg_.name);
        return false;
    }
    if (running_.exchange(true)) {
        LOG_WARN("StartSources called while sources already running, channel [{}]",
                 cfg_.name);
        return false;
    }
    IVideoSource* src = source_ptr_;
    if (!src) {
        running_.store(false);
        LOG_ERROR("StartSources: source not available, channel [{}]", cfg_.name);
        return false;
    }
    if (!src->Start(cap_queue_.get())) {
        running_.store(false);
        LOG_ERROR("VideoSource start failed, channel [{}]", cfg_.name);
        return false;
    }
    LOG_INFO("Pipeline sources started [{}]", cfg_.name);
    return true;
}

bool Pipeline::PauseSources() {
    if (torn_down_.load()) return false;
    if (!running_.exchange(false)) return false;
    IVideoSource* src = source_ptr_;
    if (src) src->Stop();
    // 不推 EOS、不停下游：converter/encoder/sender 线程阻塞于空队列 Pop(~0 CPU)
    // 设备 fd 保持 open(VideoCapture::Stop 仅 STREAMOFF+join,不关 fd)
    // 恢复时调用 StartSources() 即可
    // 注意：暂停期间采集线程不再喂狗，调用方需同步暂停看门狗监控，
    // 否则长时间暂停会被判定为通道故障并触发重建。
    LOG_INFO("Pipeline sources paused [{}] (downstream idle)", cfg_.name);
    return true;
}

bool Pipeline::Start(const PipelineConfig& cfg) {
    if (!Prepare(cfg)) return false;
    if (!StartSources()) {
        Stop();   // 采集启动失败：回收已启动的下游与资源
        return false;
    }
    return true;
}

void Pipeline::AbortPrepare() {
    // Prepare 失败时的逆序回收。各模块 Stop 均为幂等，未启动时无副作用。
    converter_.Stop();
    if (cap_queue_) cap_queue_->Stop();
    encoder_.Stop();
    if (nv12_queue_) nv12_queue_->Stop();
    if (sender_) sender_->Stop();
    if (enc_queue_) {
        EncPacket leftover;
        while (enc_queue_->Pop(leftover, 0)) {}
        enc_queue_->Stop();
    }
    prepared_.store(false);
}

void Pipeline::Stop() {
    if (torn_down_.exchange(true)) return;

    // running_ 仅表示采集线程是否在跑（Pause 后为 false）。
    // 即使采集从未启动，只要 Prepare 过仍需停止下游并清理队列。
    if (running_.exchange(false) && source_ptr_) {
        source_ptr_->Stop();
    }

    LOG_INFO("Pipeline stopping...");

    // 1. 向采集队列推 EOS（有界等待，避免下游异常时 Stop 永久阻塞）
    if (cap_queue_ && !cap_queue_->IsStopped()) {
        Frame eos_frame;
        eos_frame.eos = true;
        if (!cap_queue_->Push(std::move(eos_frame), 500)) {
            LOG_WARN("[{}] push EOS to capture queue timed out, force stop", cfg_.name);
        }
    }

    // 2. 等待 converter 处理完 EOS 后自然退出，再 Stop/join。
    //    直接 Stop() 会先翻转 running_，导致 EOS 被丢弃、尾部帧丢失。
    if (!converter_.WaitFinished(1000)) {
        LOG_WARN("[{}] converter did not exit on EOS within 1s, force stop", cfg_.name);
    }
    converter_.Stop();
    if (cap_queue_) cap_queue_->Stop();

    // 3. encoder 同理：收到 EOS 后先 flush，再退出
    if (!encoder_.WaitFinished(1000)) {
        LOG_WARN("[{}] encoder did not exit on EOS within 1s, force stop", cfg_.name);
    }
    encoder_.Stop();
    if (nv12_queue_) nv12_queue_->Stop();

    // 4. sender 同理：把队列内剩余码流和 EOS 发完再退出
    if (sender_) {
        if (!sender_->WaitFinished(1000)) {
            LOG_WARN("[{}] sender did not exit on EOS within 1s, force stop", cfg_.name);
        }
        sender_->Stop();
    }

    // 5. 编码器输出采用零拷贝（EncPacket 直接引用 MPP packet），
    //    必须在 encoder_ 析构（mpp_destroy）之前清空残留 packet，
    //    否则 shared_ptr 的 deleter 会在 MPP 上下文销毁后访问它。
    if (enc_queue_) {
        EncPacket leftover;
        while (enc_queue_->Pop(leftover, 0)) {}
        enc_queue_->Stop();
    }

    prepared_.store(false);
    LOG_INFO("Pipeline stopped");
}
