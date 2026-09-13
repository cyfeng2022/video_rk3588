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
    // 渲染配色（仅 BGR888 生效）
    if (ch.dvs.render_mode == "blue_white")        dvs_cfg.render_mode = RenderMode::BLUE_WHITE;
    else if (ch.dvs.render_mode == "gray")         dvs_cfg.render_mode = RenderMode::GRAY;
    else if (ch.dvs.render_mode == "gray_reverse") dvs_cfg.render_mode = RenderMode::GRAY_REVERSE;
    else if (ch.dvs.render_mode == "dark")         dvs_cfg.render_mode = RenderMode::DARK;
    else                                           dvs_cfg.render_mode = RenderMode::RED_GREEN;
    dvs->SetConfig(dvs_cfg);
    dvs->SetReconnectParams(ch.reconnect.no_event_threshold,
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
        pc.pipeline->SetVideoSource(SourceFactory::Instance().Create(ch.type, ch));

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
    for (size_t i = 0; i < prepared.size(); ++i) {
        prepared[i].ok = futures[i].get();
        if (!prepared[i].ok) {
            LOG_ERROR("[{}] pipeline prepare failed", prepared[i].name);
            return false;
        }
        LOG_INFO("[{}] prepared", prepared[i].name);
    }

    // 阶段 2：同步启动所有数据源（首帧对齐）
    LOG_INFO("All channels prepared, starting sources simultaneously...");
    for (auto& pc : prepared) {
        if (!pc.pipeline->StartSources()) {
            LOG_ERROR("[{}] StartSources failed", pc.name);
            return false;
        }
        LOG_INFO("[{}] running", pc.name);
        pipelines_.push_back(std::move(pc.pipeline));
    }

    // 设置看门狗软件恢复回调：超时时重启指定通道而非直接 reboot 系统
    // 恢复流程：Stop 通道 → 重新 Prepare + StartSources
    watchdog_.SetSoftRecoverCallback([this](const std::string& name) -> bool {
        return RestartChannel(name);
    });

    // 所有通道启动后开启看门狗监控
    watchdog_.Start();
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
        if (pipelines_[i] && config_.channels[i].name == name) {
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
            new_pipeline->SetVideoSource(SourceFactory::Instance().Create(ch.type, ch));

            // Prepare（Open + Init + 启动下游）
            if (!new_pipeline->Prepare(cfg)) {
                LOG_ERROR("[{}] soft recover: Prepare failed", name);
                restarting_channels_.erase(name);
                return false;
            }
            // StartSources（启动采集线程）
            if (!new_pipeline->StartSources()) {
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

void Application::WaitExit() {
    LOG_INFO("All {} channel(s) running. Press Ctrl+C to stop.", pipelines_.size());

    // 启动心跳线程
    heartbeat_running_.store(true);
    heartbeat_thread_ = std::thread(&Application::HeartbeatLoop, this);

    // 记录初始 CMA，用于计算运行期间消耗量
    int64_t cma_initial = ReadCmaFreeKb();
    int tick = 0;
    while (!s_exit.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        // 每秒打印一次 CMA + 进程 dma-buf 统计
        if (++tick % 5 == 0) {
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
    // 先停止心跳线程
    heartbeat_running_.store(false);
    if (heartbeat_thread_.joinable()) {
        heartbeat_thread_.join();
    }

    // 先停止看门狗，避免退出过程中误触发复位
    watchdog_.Stop();

    // 加锁保护，防止与 Watchdog 软恢复并发
    std::lock_guard<std::mutex> lk(channels_mutex_);
    for (size_t i = 0; i < pipelines_.size(); ++i) {
        pipelines_[i]->Stop();
        LOG_INFO("[{}] stopped", config_.channels[i].name);
    }
    pipelines_.clear();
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
