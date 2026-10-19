/*
 * Application.cpp - 应用主类实现
 *
 * 管理 config.json 配置加载、多路通道创建、信号处理与优雅退出。
 */
#include "Application.h"
#include "DvsCapture.h"
#include "SourceFactory.h"
#include "Logger.h"

#ifdef HAVE_DVSENSE
#include "DvsenseSdkAdapter.h"
#endif

#include "RknnDetector.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <thread>
#include <chrono>
#include <algorithm>
#include <future>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>

std::atomic<bool> Application::s_exit{false};

// =====================================================================
// DVS SDK 占位实现（未编译 DvsenseDriver 时使用）
// =====================================================================

class DummyDvsSdk : public IDvsSdk {
public:
    bool Open(int& out_width, int& out_height) override {
        out_width = 1280; out_height = 720;
        running_ = true;
        LOG_INFO("DummyDvsSdk opened (replace with real SDK)");
        return true;
    }
    size_t PollEvents(DvsEvent* events, size_t max_count) override {
        if (!running_) return 0;
        size_t n = std::min(max_count, (size_t)50);
        for (size_t i = 0; i < n; ++i) {
            events[i].x = (uint16_t)(rand() % 1280);
            events[i].y = (uint16_t)(rand() % 720);
            events[i].timestamp = NowUs();
            events[i].polarity = rand() % 2;  // 0/1, 与 SDK 一致
        }
        return n;
    }
    void Close() override { running_ = false; }
private:
    bool running_ = false;
};

// =====================================================================
// Application 实现
// =====================================================================

// 读取 /proc/meminfo 中 CmaFree 值（单位 kB）
static int64_t ReadCmaFreeKb() {
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[256];
    int64_t cma_free = -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "CmaFree: %ld kB", &cma_free) == 1) {
            break;
        }
    }
    fclose(f);
    return cma_free;
}

// 统计当前进程所有 dma-buf fd 的总大小（单位 kB）
// 通过遍历 /proc/self/fd/，对每个 fd readlink 判断是否为 dma-buf，
// 再读 /proc/self/fdinfo/<fd> 获取 size 字段求和。
// 这样可以区分：工程已知 dma-buf（DVS池+RGA池）vs 未知来源（SDK/内核）
static int64_t ReadProcessDmaBufTotalKb() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return -1;

    int64_t total = 0;
    int    count  = 0;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;

        // 1. readlink 判断是否为 dma-buf（anon_inode:dmabuf）
        char link_path[64];
        char target[256];
        snprintf(link_path, sizeof(link_path), "/proc/self/fd/%s", ent->d_name);
        ssize_t len = readlink(link_path, target, sizeof(target) - 1);
        if (len <= 0) continue;
        target[len] = '\0';
        if (strstr(target, "dmabuf") == nullptr) continue;

        // 2. 读 fdinfo 获取 size
        char fdinfo_path[64];
        snprintf(fdinfo_path, sizeof(fdinfo_path),
                 "/proc/self/fdinfo/%s", ent->d_name);
        FILE* f = fopen(fdinfo_path, "r");
        if (!f) continue;

        char line[256];
        while (fgets(line, sizeof(line), f)) {
            int64_t size;
            if (sscanf(line, "size: %ld", &size) == 1) {
                total += size / 1024;  // 字节 → kB
                ++count;
                break;
            }
        }
        fclose(f);
    }
    closedir(dir);
    return total;
}

void Application::PrintUsage(const char* prog) {
    std::printf(
        "Usage: %s [options]\n"
        "  -c <config>   config json (default ../config.json)\n"
        "  -s <ip:port>  override server for all channels\n"
        "  -h            help\n"
        "\n"
        "Channel configuration is in config.json (channels array).\n"
        "Each channel: type(v4l2/dvs), v4l2/dvs params, encoder, network.\n", prog);
}

void Application::SignalHandler(int) {
    s_exit.store(true);
}

bool Application::ParseArgs(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            config_path_ = argv[++i];
        } else if (std::strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            server_override_ = argv[++i];
        } else if (std::strcmp(argv[i], "-h") == 0) {
            PrintUsage(argv[0]);
            return false;
        }
    }
    return true;
}

bool Application::LoadAndInit() {
    // 加载配置
    ConfigLoader loader;
    if (!loader.Load(config_path_)) {
        std::fprintf(stderr, "config.json not found or invalid: %s\n", config_path_.c_str());
        return false;
    }
    config_ = std::move(loader.Get());

    if (config_.channels.empty()) {
        std::fprintf(stderr, "no channels configured in config.json\n");
        return false;
    }

    // 命令行 -s 覆盖所有通道的服务器地址
    if (!server_override_.empty()) {
        auto pos = server_override_.find(':');
        if (pos != std::string::npos) {
            std::string ip = server_override_.substr(0, pos);
            int port = std::atoi(server_override_.substr(pos + 1).c_str());
            for (auto& ch : config_.channels) {
                ch.network.server_ip = ip;
                ch.network.server_port = port;
            }
        }
    }

    // 初始化日志
    Logger::init(config_.log);

    // 初始化看门狗
    watchdog_.Init(config_.watchdog);

    ::signal(SIGINT, SignalHandler);
    ::signal(SIGTERM, SignalHandler);
    return true;
}

// 静态注册 DVS 数据源到 SourceFactory（main 前执行）
// DVS 创建器在此文件实现，因依赖 DummyDvsSdk/DvsenseSdkAdapter（与 HAVE_DVSENSE 编译开关绑定）
static SourceRegistrar g_reg_dvs("dvs", &Application::CreateDvsSource);

std::unique_ptr<IVideoSource> Application::CreateDvsSource(const ChannelConfig& ch) {
    auto dvs = std::make_unique<DvsCapture>();

    // 设置 DVS 采集配置（fps、分辨率、渲染格式、缓冲池等）
    // 必须在 Open 前调用，否则 CaptureLoop 中 frame_dur 使用默认 fps=30
    DvsConfig dvs_cfg;
    dvs_cfg.width       = ch.dvs.width;
    dvs_cfg.height      = ch.dvs.height;
    dvs_cfg.fps         = ch.dvs.fps;
    dvs_cfg.out_format  = ParseFormat(ch.dvs.output_format);
    dvs_cfg.pool_size   = ch.dvs.pool_size;
    dvs_cfg.event_batch = ch.dvs.event_batch;
    dvs_cfg.render_brightness = ch.dvs.render_brightness;
    dvs_cfg.vid = ch.dvs.vid;   // USB VID（断流重置定位用）
    dvs_cfg.pid = ch.dvs.pid;   // USB PID（断流重置定位用）
    dvs_cfg.event_rate_threshold = ch.dvs.event_rate_threshold;  // 事件率阈值(MEv/s)，0=禁用
    // 矩阵变换（DVS→IR 事件坐标正向映射）
    dvs_cfg.enable_transform = ch.dvs.enable_transform;
    dvs_cfg.calib_path       = ch.dvs.calib_path;
    // 渲染配色（仅 BGR888 生效）
    if (ch.dvs.render_mode == "blue_white")        dvs_cfg.render_mode = RenderMode::BLUE_WHITE;
    else if (ch.dvs.render_mode == "gray")         dvs_cfg.render_mode = RenderMode::GRAY;
    else if (ch.dvs.render_mode == "gray_reverse") dvs_cfg.render_mode = RenderMode::GRAY_REVERSE;
    else if (ch.dvs.render_mode == "dark")         dvs_cfg.render_mode = RenderMode::DARK;
    else                                           dvs_cfg.render_mode = RenderMode::RED_GREEN;
    dvs->SetConfig(dvs_cfg);
    dvs->SetReconnectParams(ch.reconnect.strategy,
                            ch.reconnect.no_event_threshold,
                            ch.reconnect.max_reconnect,
                            ch.reconnect.reconnect_delay_s);

    if (ch.dvs.mock) {
        // === Mock 模式：不使用真实 SDK，模拟产生大量事件 ===
        // 用于验证工程代码是否存在 CMA 泄漏
        LOG_INFO("[{}] DVS mock mode: {} events/s (no real SDK)",
                 ch.name, ch.dvs.mock_events_per_sec);
        auto mock_sdk = std::make_unique<MockDvsSdk>(
            ch.dvs.width, ch.dvs.height, ch.dvs.mock_events_per_sec);
        dvs->SetSdk(std::move(mock_sdk));
    }
#ifdef HAVE_DVSENSE
    else {
        auto sdk = std::make_unique<DvsenseSdkAdapter>();
        sdk->SetSerial(ch.dvs.serial);
        sdk->SetMode(ch.dvs.mode == "sync" ? DvsMode::SYNC : DvsMode::ASYNC);
        sdk->SetSyncBatchTimeUs(ch.dvs.sync_batch_time_us);
        sdk->SetMaxBufferEvents(ch.dvs.max_buffer_events);
        sdk->SetRecording(ch.dvs.record_enabled, ch.dvs.record_path);
        sdk->SetConfigParamsPath(ch.dvs.config_params_path);
        sdk->SetExportConfigPath(ch.dvs.export_config_path);
        dvs->SetSdk(std::move(sdk));
    }
#else
    else {
        LOG_WARN("[{}] Dvsense SDK not compiled, using dummy", ch.name);
        dvs->SetSdk(std::make_unique<DummyDvsSdk>());
    }
#endif

    return dvs;
}

std::unique_ptr<Pipeline> Application::CreateChannel(const ChannelConfig& ch) {
    // 兼容旧接口：等价于 Prepare + StartSources
    auto pipeline = std::make_unique<Pipeline>();
    PipelineConfig cfg = BuildPipelineConfig(ch);
    cfg.name = ch.name;  // 通道名用于日志标识

    // 数据源由 SourceFactory 按 ch.type 创建并注入（v4l2/dvs 均走工厂，新增类型无需改此处）
    pipeline->SetVideoSource(SourceFactory::Instance().Create(ch.type, ch));

    LOG_INFO("[{}] starting: type={}, {}x{}@{}fps, bitrate={}, → {}:{}",
             ch.name, ch.type, cfg.cap_width, cfg.cap_height, cfg.cap_fps,
             cfg.bitrate, cfg.server_ip, cfg.server_port);

    // 注册看门狗：每帧采集成功后喂狗，超时无数据即触发系统复位
    watchdog_.RegisterStream(ch.name);
    pipeline->SetWatchdogFeed([this, name = ch.name]() {
        watchdog_.Feed(name);
    });

    if (!pipeline->Start(cfg)) {
        LOG_ERROR("[{}] pipeline start failed", ch.name);
        return nullptr;
    }

    LOG_INFO("[{}] running", ch.name);
    return pipeline;
}

bool Application::CreatePipelines() {
    // === 检测门控初始化 ===
    bool det_enabled = config_.detection.enabled;
    if (det_enabled) {
        detector_scheduler_ = std::make_unique<DetectorScheduler>();
        detector_scheduler_->SetHysteresis(config_.detection.target_persist_sec,
                                            config_.detection.no_target_persist_sec);

        const std::string& mode = config_.detection.mode;
        if (mode == "event_count") {
            // 事件量阈值模式:无需模型,SDK 事件率超过阈值即判定有目标
            detector_scheduler_->SetMode(DetMode::EVENT_COUNT);
            detector_scheduler_->SetEventCountThreshold(config_.detection.event_count_threshold);
            LOG_INFO("Detection gate enabled: mode=event_count, threshold={} events/sec, "
                     "target_persist={}s, no_target_persist={}s",
                     config_.detection.event_count_threshold,
                     config_.detection.target_persist_sec,
                     config_.detection.no_target_persist_sec);
        } else {
            // RKNN NPU 推理模式(默认)
            detector_scheduler_->SetMode(DetMode::RKNN);
            auto detector = std::make_unique<RknnDetector>();
            detector->SetConfidenceThreshold(config_.detection.confidence_threshold);
            if (!detector->Init(config_.detection.model_path)) {
                LOG_ERROR("RKNN detector init failed (model={}), falling back to continuous streaming",
                         config_.detection.model_path);
                det_enabled = false;
                detector_scheduler_.reset();
            } else {
                detector_scheduler_->SetDetector(std::move(detector));
                LOG_INFO("Detection gate enabled: mode=rknn, model={}, target_persist={}s, "
                         "no_target_persist={}s",
                         config_.detection.model_path,
                         config_.detection.target_persist_sec,
                         config_.detection.no_target_persist_sec);
            }
        }
    }

    // 阶段 1：并行 Prepare 所有通道
    //   各通道 Open + 各模块 Init + 启动下游(sender/encoder/converter)
    //   DVS SDK 初始化(数秒) 与 V4L2 初始化 重叠进行，消除串行滞后
    //
    // 阶段 2：统一 StartSources 所有通道
    //   同一时刻启动所有数据源采集线程，保证多路首帧对齐
    //   （V4L2 流与 DVS 流几乎同时上线，接收端看到的两路画面同步）

    struct PreparedChannel {
        std::unique_ptr<Pipeline> pipeline;
        std::string name;
        bool ok = false;
    };
    std::vector<PreparedChannel> prepared;
    prepared.reserve(config_.channels.size());

    // 收集启用的通道
    for (const auto& ch : config_.channels) {
        if (!ch.enabled) {
            LOG_INFO("[{}] disabled, skipping", ch.name);
            continue;
        }
        PreparedChannel pc;
        pc.pipeline = std::make_unique<Pipeline>();
        pc.name = ch.name;

        PipelineConfig cfg = BuildPipelineConfig(ch);
        cfg.name = pc.name;

        // 数据源由 SourceFactory 按 ch.type 创建并注入
        auto src = SourceFactory::Instance().Create(ch.type, ch);
        // 检测门控:DVS 通道旁挂检测队列 + 推流门控
        if (det_enabled && ch.type == "dvs" && detector_scheduler_) {
            src->SetDetectionQueue(&detector_scheduler_->det_queue);
            src->SetStreamGate(&detector_scheduler_->stream_active);
        }
        pc.pipeline->SetVideoSource(std::move(src));

        LOG_INFO("[{}] preparing: type={}, {}x{}@{}fps, bitrate={}, → {}:{}",
                 ch.name, ch.type, cfg.cap_width, cfg.cap_height, cfg.cap_fps,
                 cfg.bitrate, cfg.server_ip, cfg.server_port);

        watchdog_.RegisterStream(ch.name);
        pc.pipeline->SetWatchdogFeed([this, name = ch.name]() {
            watchdog_.Feed(name);
        });

        prepared.push_back(std::move(pc));
    }

    // 并行 Prepare：用 std::async 在独立线程执行各通道的 Open + Init
    std::vector<std::future<bool>> futures;
    futures.reserve(prepared.size());
    for (auto& pc : prepared) {
        const auto& ch = *std::find_if(config_.channels.begin(), config_.channels.end(),
            [&](const ChannelConfig& c){ return c.name == pc.name; });
        PipelineConfig cfg = BuildPipelineConfig(ch);
        cfg.name = pc.name;
        Pipeline* raw = pc.pipeline.get();
        futures.push_back(std::async(std::launch::async, [raw, cfg]() {
            return raw->Prepare(cfg);
        }));
    }
    int success_count = 0;
    // Prepare 超时阈值(秒):SDK 卡死时避免主线程永久阻塞
    // DVS 相机初始化(含 ERC)正常需 ~15s,留余量设 60s
    const int PREPARE_TIMEOUT_SEC = 60;
    for (size_t i = 0; i < prepared.size(); ++i) {
        // 用 wait_for 做超时检测,避免 camera_->start() 卡死时永久阻塞
        auto status = futures[i].wait_for(std::chrono::seconds(PREPARE_TIMEOUT_SEC));
        if (status == std::future_status::timeout) {
            LOG_ERROR("[{}] pipeline prepare timed out ({}s), SDK may be stuck - "
                      "try killall video_pipeline and replug USB",
                      prepared[i].name, PREPARE_TIMEOUT_SEC);
            prepared[i].ok = false;
            // 注意:future 仍 valid,析构时 async 线程会被强制清理
        } else {
            prepared[i].ok = futures[i].get();
        }
        if (!prepared[i].ok) {
            // 单通道失败不致命:跳过该通道,剩余通道继续运行
            LOG_WARN("[{}] pipeline prepare failed, skipping this channel", prepared[i].name);
            continue;
        }
        LOG_INFO("[{}] prepared", prepared[i].name);
        success_count++;
    }

    // 全部通道 Prepare 失败才退出
    if (success_count == 0) {
        LOG_ERROR("all channels failed to prepare, aborting");
        return false;
    }

    // 阶段 2：同步启动所有数据源（首帧对齐）
    LOG_INFO("{} channel(s) prepared, starting sources...", success_count);
    for (auto& pc : prepared) {
        if (!pc.ok) continue;  // 跳过 Prepare 失败的通道

        // 检测门控启用时,V4L2 通道暂不启动采集(等检测到目标再 StartSources)
        bool skip_start = false;
        if (det_enabled) {
            const auto& ch = *std::find_if(config_.channels.begin(), config_.channels.end(),
                [&](const ChannelConfig& c){ return c.name == pc.name; });
            if (ch.type != "dvs") {
                skip_start = true;
                LOG_INFO("[{}] detection gate: prepared, waiting for target before streaming", pc.name);
            }
        }
        if (!skip_start) {
            if (!pc.pipeline->StartSources()) {
                // StartSources 失败不致命:跳过该通道
                LOG_WARN("[{}] StartSources failed, skipping this channel", pc.name);
                continue;
            }
            LOG_INFO("[{}] running", pc.name);
        }
        pipelines_.push_back(std::move(pc.pipeline));
        pipeline_names_.push_back(pc.name);
    }

    // 全部通道启动失败才退出
    if (pipelines_.empty()) {
        LOG_ERROR("no channel started successfully, aborting");
        return false;
    }

    // 设置看门狗软件恢复回调：超时时重启指定通道而非直接 reboot 系统
    // 恢复流程：Stop 通道 → 重新 Prepare + StartSources
    watchdog_.SetSoftRecoverCallback([this](const std::string& name) -> bool {
        return RestartChannel(name);
    });

    // 所有通道启动后开启看门狗监控
    watchdog_.Start();

    // === 检测门控:设置回调并启动检测线程 ===
    if (det_enabled && detector_scheduler_) {
        // 辅助:按通道名查找 config_.channels 中的配置
        auto find_ch = [this](const std::string& name) -> const ChannelConfig* {
            for (const auto& ch : config_.channels)
                if (ch.name == name) return &ch;
            return nullptr;
        };

        // 开启推流:启动 V4L2 采集 + 两路 ForceKeyFrame
        detector_scheduler_->on_stream_start = [this, find_ch]() {
            std::lock_guard<std::mutex> lk(channels_mutex_);
            for (size_t i = 0; i < pipelines_.size(); ++i) {
                if (!pipelines_[i]) continue;
                const ChannelConfig* ch = find_ch(pipeline_names_[i]);
                if (ch && ch->type != "dvs") {
                    if (!pipelines_[i]->IsRunning()) {
                        pipelines_[i]->StartSources();
                        LOG_INFO("[{}] detection gate: V4L2 sources started",
                                 pipeline_names_[i]);
                    }
                }
                // 所有通道都 ForceKeyFrame,确保接收端拿到 I 帧
                pipelines_[i]->ForceKeyFrame();
            }
        };
        // 关闭推流:暂停 V4L2 采集(下游 idle,DVS 由 stream_active 门控自动跳过 Push)
        detector_scheduler_->on_stream_stop = [this, find_ch]() {
            std::lock_guard<std::mutex> lk(channels_mutex_);
            for (size_t i = 0; i < pipelines_.size(); ++i) {
                if (!pipelines_[i]) continue;
                const ChannelConfig* ch = find_ch(pipeline_names_[i]);
                if (ch && ch->type != "dvs") {
                    if (pipelines_[i]->IsRunning()) {
                        pipelines_[i]->PauseSources();
                        LOG_INFO("[{}] detection gate: V4L2 sources paused",
                                 pipeline_names_[i]);
                    }
                }
            }
        };
        detector_scheduler_->Start();
        LOG_INFO("Detection gate started, V4L2 waiting for first target detection");
    }
    return true;
}

// 软件恢复：重启指定通道（Stop → Prepare → StartSources）
// 加锁保护：防止 Watchdog 与主线程并发访问 pipelines_，防止对同一通道重入
bool Application::RestartChannel(const std::string& name) {
    LOG_WARN("[{}] soft recover: stopping and restarting channel", name);

    // 加锁：保护 pipelines_ 读写 + 防止同一通道并发重入
    std::lock_guard<std::mutex> lk(channels_mutex_);

    // 防重入：如果该通道正在重启中，直接返回失败
    if (restarting_channels_.count(name) > 0) {
        LOG_WARN("[{}] soft recover: already in progress, skip", name);
        return false;
    }

    // 找到对应的通道索引
    size_t idx = 0;
    bool found = false;
    for (size_t i = 0; i < config_.channels.size(); ++i) {
        if (config_.channels[i].name == name) {
            idx = i;
            found = true;
            break;
        }
    }
    if (!found) {
        LOG_ERROR("[{}] soft recover: channel not found in config", name);
        return false;
    }

    // 找到对应的 Pipeline 实例并停止
    for (size_t i = 0; i < pipelines_.size(); ++i) {
        if (pipelines_[i] && pipeline_names_[i] == name) {
            // 标记正在重启，防止重入
            restarting_channels_.insert(name);
            pipelines_[i]->Stop();
            LOG_INFO("[{}] soft recover: pipeline stopped, rebuilding...", name);

            // 重新创建 Pipeline
            const auto& ch = config_.channels[idx];
            auto new_pipeline = std::make_unique<Pipeline>();
            PipelineConfig cfg = BuildPipelineConfig(ch);
            cfg.name = ch.name;

            // 数据源由 SourceFactory 按 ch.type 创建并注入
            auto src = SourceFactory::Instance().Create(ch.type, ch);
            // 检测门控:DVS 通道重新挂接检测队列 + 推流门控(与 CreatePipelines 一致)
            // 否则重启后检测线程收不到帧,会按"持续无目标"处理并关闭推流
            if (detector_scheduler_ && ch.type == "dvs") {
                src->SetDetectionQueue(&detector_scheduler_->det_queue);
                src->SetStreamGate(&detector_scheduler_->stream_active);
            }
            new_pipeline->SetVideoSource(std::move(src));

            // 重新挂接看门狗喂狗回调(与 CreatePipelines 一致)
            // 否则重启后的通道不再喂狗,看门狗超时后会反复软恢复直至触发系统 reboot
            new_pipeline->SetWatchdogFeed([this, name = ch.name]() {
                watchdog_.Feed(name);
            });

            // Prepare（Open + Init + 启动下游）
            if (!new_pipeline->Prepare(cfg)) {
                LOG_ERROR("[{}] soft recover: Prepare failed", name);
                restarting_channels_.erase(name);
                return false;
            }
            // 检测门控启用且当前无目标时,V4L2 通道不启动采集(等 on_stream_start 回调),
            // 避免重启后在门控关闭期间绕过门控直接推流
            bool skip_start = detector_scheduler_ && ch.type != "dvs" &&
                              !detector_scheduler_->stream_active.load();
            if (skip_start) {
                LOG_INFO("[{}] soft recover: gate closed, waiting for target before streaming", name);
            } else if (!new_pipeline->StartSources()) {
                LOG_ERROR("[{}] soft recover: StartSources failed", name);
                restarting_channels_.erase(name);
                return false;
            }

            // 替换旧实例
            pipelines_[i] = std::move(new_pipeline);
            restarting_channels_.erase(name);
            LOG_INFO("[{}] soft recover: channel restarted successfully", name);
            return true;
        }
    }
    LOG_ERROR("[{}] soft recover: pipeline instance not found", name);
    return false;
}

void Application::HeartbeatLoop() {
    int port = config_.heartbeat.port;
    int interval = config_.heartbeat.interval_seconds;
    if (port <= 0 || interval <= 0) {
        LOG_INFO("Heartbeat disabled (port={}, interval={})", port, interval);
        return;
    }

    // 收集所有启用通道的 server_ip
    std::vector<std::string> target_ips;
    for (const auto& ch : config_.channels) {
        if (ch.enabled && !ch.network.server_ip.empty()) {
            target_ips.push_back(ch.network.server_ip);
        }
    }
    if (target_ips.empty()) {
        LOG_WARN("Heartbeat: no enabled channels, skip");
        return;
    }

    // 去重
    std::sort(target_ips.begin(), target_ips.end());
    target_ips.erase(std::unique(target_ips.begin(), target_ips.end()), target_ips.end());

    // 心跳内容：仅发送配置文件中的 device_id 字符串（如 "SN0001"）
    // 服务器据此识别在线设备
    const std::string& device_id = config_.heartbeat.device_id;
    LOG_INFO("Heartbeat started: {} server(s), port={}, interval={}s, device_id={}",
             target_ips.size(), port, interval, device_id);

    int sockfd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) {
        LOG_ERROR("Heartbeat create socket failed: {}", strerror(errno));
        return;
    }

    while (heartbeat_running_.load()) {
        for (const auto& ip : target_ips) {
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port   = htons(static_cast<uint16_t>(port));
            if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
                LOG_WARN("Heartbeat invalid ip: {}", ip);
                continue;
            }
            // 只发送 device_id 字符串内容
            ssize_t n = ::sendto(sockfd, device_id.data(), device_id.size(), 0,
                                 reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
            if (n < 0) {
                LOG_WARN("Heartbeat send to {}:{} failed: {}", ip, port, strerror(errno));
            } else {
                LOG_DEBUG("Heartbeat sent to {}:{} (device_id={})", ip, port, device_id);
            }
        }

        // 按 interval 秒间隔 sleep，每 100ms 检查一次退出标志
        int waited = 0;
        while (waited < interval * 1000 && heartbeat_running_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            waited += 100;
        }
    }

    ::close(sockfd);
    LOG_INFO("Heartbeat stopped");
}

// 远程指令接收循环：监听 UDP 端口，接收服务器指令（当前支持 reboot）
// 指令格式: cmd:device_id[:token]，例: "reboot:SN0001" / "reboot:ALL"
// 与心跳对称：心跳=设备→服务器(发)，指令=服务器→设备(收)
void Application::CommandLoop() {
    const auto& rc = config_.remote_command;
    if (!rc.enabled || rc.port <= 0) {
        LOG_INFO("Remote command disabled (enabled={}, port={})", rc.enabled, rc.port);
        return;
    }

    int sockfd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) {
        LOG_ERROR("Remote command create socket failed: {}", strerror(errno));
        return;
    }

    // 100ms 接收超时，便于及时响应退出标志
    struct timeval tv{0, 100000};
    ::setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(static_cast<uint16_t>(rc.port));
    if (::bind(sockfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        LOG_ERROR("Remote command bind port {} failed: {}", rc.port, strerror(errno));
        ::close(sockfd);
        return;
    }
    LOG_INFO("Remote command listening on UDP port {} (device_id={}, token={})",
             rc.port, config_.heartbeat.device_id, rc.token.empty() ? "off" : "on");

    char buf[256];
    while (command_running_.load()) {
        struct sockaddr_in from{};
        socklen_t fromlen = sizeof(from);
        ssize_t n = ::recvfrom(sockfd, buf, sizeof(buf) - 1, 0,
                               reinterpret_cast<struct sockaddr*>(&from), &fromlen);
        if (n <= 0) continue;  // 超时或错误，回到循环检查退出标志
        buf[n] = '\0';

        char from_ip[INET_ADDRSTRLEN] = {0};
        ::inet_ntop(AF_INET, &from.sin_addr, from_ip, sizeof(from_ip));
        LOG_INFO("Remote command from {}:{}: {}", from_ip, ntohs(from.sin_port), buf);

        // 解析 cmd:device_id[:token]
        std::string msg(buf);
        auto p1 = msg.find(':');
        if (p1 == std::string::npos) continue;
        std::string cmd = msg.substr(0, p1);
        std::string dev = msg.substr(p1 + 1);
        std::string tok;
        auto p2 = dev.find(':');
        if (p2 != std::string::npos) {
            tok = dev.substr(p2 + 1);
            dev = dev.substr(0, p2);
        }

        // status 状态探测:应用层 ping,匹配 device_id 即回 OK
        // (禁 ping/跨网段环境下,服务器可主动探测设备在线状态,补充心跳的被动上报)
        if (cmd == "status") {
            if (dev != config_.heartbeat.device_id && dev != "ALL") continue;
            if (!rc.token.empty() && tok != rc.token) {
                LOG_WARN("Remote command token mismatch from {}, ignored", from_ip);
                continue;
            }
            std::string resp = "OK status:" + config_.heartbeat.device_id;
            ::sendto(sockfd, resp.data(), resp.size(), 0,
                     reinterpret_cast<struct sockaddr*>(&from), fromlen);
            LOG_INFO("Remote status probe from {} answered", from_ip);
            continue;
        }
        if (cmd != "reboot") {
            LOG_WARN("Remote command unknown cmd '{}', ignored", cmd);
            continue;
        }
        // 设备过滤：仅响应本机 device_id 或广播 ALL（不匹配的包多为发给其他设备的广播，静默丢弃）
        if (dev != config_.heartbeat.device_id && dev != "ALL") {
            continue;
        }
        // token 校验（配置了 token 时必须匹配）
        if (!rc.token.empty() && tok != rc.token) {
            LOG_WARN("Remote command token mismatch from {}, ignored", from_ip);
            continue;
        }

        // 回 ACK 后延迟 1s 再 reboot（保证 ACK 发出 + 日志落盘）
        // ACK 只回 recvfrom 的对端地址，不回广播地址，避免广播风暴
        std::string ack = "OK reboot:" + config_.heartbeat.device_id;
        ::sendto(sockfd, ack.data(), ack.size(), 0,
                 reinterpret_cast<struct sockaddr*>(&from), fromlen);
        LOG_WARN("Remote reboot accepted from {}, rebooting in 1s...", from_ip);
        std::this_thread::sleep_for(std::chrono::seconds(1));

        // 与看门狗硬重启路径一致：不走优雅退出（DVS SDK/USB 停止可能卡住导致 reboot 执行不到）
        WatchdogManager::HardRebootNow();  // 含 reboot 失败日志,不返回
        break;  // 不可达(HardRebootNow 内部 _exit),防御编译器告警
    }

    ::close(sockfd);
    LOG_INFO("Remote command stopped");
}

void Application::WaitExit() {
    LOG_INFO("All {} channel(s) running. Press Ctrl+C to stop.", pipelines_.size());

    // 启动心跳线程
    heartbeat_running_.store(true);
    heartbeat_thread_ = std::thread(&Application::HeartbeatLoop, this);

    // 启动远程指令线程
    command_running_.store(true);
    command_thread_ = std::thread(&Application::CommandLoop, this);

    // 记录初始 CMA，用于计算运行期间消耗量
    int64_t cma_initial = ReadCmaFreeKb();
    int tick = 0;
    while (!s_exit.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        // 每3秒打印一次 CMA + 进程 dma-buf 统计
        if (++tick % 15 == 0) {
            int64_t cma_free  = ReadCmaFreeKb();
            int64_t dmabuf_kb = ReadProcessDmaBufTotalKb();
            int64_t cma_consumed = (cma_initial > 0 && cma_free > 0)
                                   ? (cma_initial - cma_free) : -1;

            if (cma_free >= 0 && dmabuf_kb >= 0) {
                LOG_INFO("CMA free: {} MB (consumed: {} MB) | process dma-buf: {} MB",
                         cma_free / 1024,
                         cma_consumed > 0 ? cma_consumed / 1024 : -1,
                         dmabuf_kb / 1024);
            } else {
                LOG_WARN("CMA/dma-buf stats unavailable (read /proc failed)");
            }
        }
    }
}

void Application::Shutdown() {
    // 先停止检测调度器(避免回调访问已销毁的 pipelines_)
    if (detector_scheduler_) {
        detector_scheduler_->Stop();
        detector_scheduler_.reset();
    }

    // 先停止心跳线程
    heartbeat_running_.store(false);
    if (heartbeat_thread_.joinable()) {
        heartbeat_thread_.join();
    }

    // 停止远程指令线程
    command_running_.store(false);
    if (command_thread_.joinable()) {
        command_thread_.join();
    }

    // 先停止看门狗，避免退出过程中误触发复位
    watchdog_.Stop();

    // 加锁保护，防止与 Watchdog 软恢复并发
    std::lock_guard<std::mutex> lk(channels_mutex_);
    for (size_t i = 0; i < pipelines_.size(); ++i) {
        pipelines_[i]->Stop();
        LOG_INFO("[{}] stopped", pipeline_names_[i]);
    }
    pipelines_.clear();
    pipeline_names_.clear();
    LOG_INFO("Exited cleanly.");
    Logger::shutdown();
}

int Application::Run(int argc, char** argv) {
    if (!ParseArgs(argc, argv)) return 0;
    if (!LoadAndInit())         return 1;
    if (!CreatePipelines())     { Logger::shutdown(); return 1; }

    WaitExit();
    Shutdown();
    return 0;
}
