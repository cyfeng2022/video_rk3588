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
#include <ctime>
#include <dirent.h>
#include <unistd.h>
#include <thread>
#include <chrono>
#include <algorithm>
#include <future>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>

std::atomic<bool> Application::s_exit{false};

// 拼接推流目标描述："ip1:port, ip2:port ..."
static std::string FormatDestList(const std::vector<std::string>& ips, int port) {
    std::string out;
    for (size_t i = 0; i < ips.size(); ++i) {
        if (i) out += ", ";
        out += ips[i] + ":" + std::to_string(port);
    }
    return out;
}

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
    size_t PollEvents(DvsEvent** out_events) override {
        if (!running_) {
            *out_events = nullptr;
            return 0;
        }
        size_t n = 50;
        buf_.resize(n);
        for (size_t i = 0; i < n; ++i) {
            buf_[i].x = (uint16_t)(rand() % 1280);
            buf_[i].y = (uint16_t)(rand() % 720);
            buf_[i].timestamp = NowUs();
            buf_[i].polarity = rand() % 2;  // 0/1, 与 SDK 一致
        }
        *out_events = buf_.data();
        return n;
    }
    void Close() override { running_ = false; }
private:
    bool running_ = false;
    std::vector<DvsEvent> buf_;  // 内部事件缓冲，PollEvents 返回其视图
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

    std::string dest = FormatDestList(cfg.servers, cfg.server_port);
    LOG_INFO("[{}] starting: type={}, {}x{}@{}fps, bitrate={}, → {}",
             ch.name, ch.type, cfg.cap_width, cfg.cap_height, cfg.cap_fps,
             cfg.bitrate, dest);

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
        // 检测门控:所有通道(包括 V4L2)旁挂推流门控
        // 相机始终采集(保持 USB 活跃不 autosuspend),门控只拦截 Push 到下游队列
        if (det_enabled && detector_scheduler_) {
            src->SetStreamGate(&detector_scheduler_->stream_active);
            if (ch.type == "dvs") {
                src->SetDetectionQueue(&detector_scheduler_->det_queue);
            }
        }
        pc.pipeline->SetVideoSource(std::move(src));

        std::string dest = FormatDestList(cfg.servers, cfg.server_port);
        LOG_INFO("[{}] preparing: type={}, {}x{}@{}fps, bitrate={}, → {}",
                 ch.name, ch.type, cfg.cap_width, cfg.cap_height, cfg.cap_fps,
                 cfg.bitrate, dest);

        // 看门狗注册延后到阶段 2 StartSources 成功之后：
        // Prepare/StartSources 失败的通道不进入监控，避免"注册了但永远不喂狗"
        // 导致软恢复总是找不到 Pipeline 实例、白白耗尽 soft_reboot_limit 触发 reboot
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
    bool any_failed = false;
    for (size_t i = 0; i < prepared.size(); ++i) {
        // 用 wait_for 做超时检测,避免 camera_->start() 卡死时永久阻塞
        auto status = futures[i].wait_for(std::chrono::seconds(PREPARE_TIMEOUT_SEC));
        if (status == std::future_status::timeout) {
            // 双路缺一不可：Prepare 卡死时继续等待没有业务价值。
            // std::async 线程无法取消，返回时 future 析构仍会阻塞，
            // 因此直接落盘日志后退出进程，交给 systemd 重启。
            LOG_ERROR("[{}] pipeline prepare timed out ({}s), SDK stuck - exiting process "
                      "to let systemd restart",
                      prepared[i].name, PREPARE_TIMEOUT_SEC);
            Logger::shutdown();
            std::_Exit(1);
        } else {
            prepared[i].ok = futures[i].get();
            if (!prepared[i].ok) any_failed = true;
        }
        if (!prepared[i].ok) {
            // 任一启用通道 Prepare 失败 → 全部 abort。
            // 设计原则:两路缺一不可,单路流无业务意义。
            // 让进程退出后由 systemd 自动重启,或用户手动介入。
            LOG_ERROR("[{}] pipeline prepare FAILED - aborting (all channels required)",
                      prepared[i].name);
            continue;
        }
        LOG_INFO("[{}] prepared", prepared[i].name);
        success_count++;
    }

    if (any_failed) {
        LOG_ERROR("aborting: one or more required channels failed to prepare "
                  "(success={}/required={})", success_count, prepared.size());
        // 等待所有 async Prepare 线程收尾,避免 future 析构时阻塞主线程
        for (auto& f : futures) {
            if (f.valid()) f.wait();
        }
        return false;
    }

    // 阶段 2：同步启动所有数据源（首帧对齐）
    LOG_INFO("starting sources for all prepared channels...");
    bool start_any_failed = false;
    for (auto& pc : prepared) {
        if (!pc.ok) continue;  // Prepare 失败的通道已在上面被 any_failed 拦截
        if (!pc.pipeline->StartSources()) {
            // 任一通道 StartSources 失败 → 全部 abort
            // 设计原则:两路缺一不可
            LOG_ERROR("[{}] StartSources FAILED - aborting (all channels required)", pc.name);
            start_any_failed = true;
            continue;
        }
        LOG_INFO("[{}] running", pc.name);
        pipelines_.push_back(std::move(pc.pipeline));
        pipeline_names_.push_back(pc.name);
        // 通道真正开始出帧后才纳入看门狗监控
        watchdog_.RegisterStream(pc.name);
    }

    if (start_any_failed) {
        LOG_ERROR("aborting: one or more required channels failed to start sources "
                  "(running={}/required={})", (int)pipelines_.size(), prepared.size());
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
        // 开启推流:所有通道 ForceKeyFrame,确保接收端拿到 I 帧
        // 相机本身不 Stop/Start,因为 SetStreamGate 已让采集循环自动门控 Push
        detector_scheduler_->on_stream_start = [this]() {
            std::lock_guard<std::mutex> lk(channels_mutex_);
            for (auto& p : pipelines_) {
                if (!p) continue;
                p->ForceKeyFrame();
            }
            LOG_INFO("Detection gate: stream ACTIVE, forcing keyframes");
        };
        // 关闭推流:同样不 Stop 相机,SetStreamGate 自动拦截 Push
        detector_scheduler_->on_stream_stop = []() {
            LOG_INFO("Detection gate: stream INACTIVE (gated)");
        };
        detector_scheduler_->Start();
        LOG_INFO("Detection gate started, cameras always streaming, Push gated by stream_active");
    }
    return true;
}

// 软件恢复：重启指定通道（Stop → Prepare → StartSources）
// 并发设计：
//   - channels_mutex_ 只保护槽位与重入集合，不覆盖耗时的 Stop/Prepare
//   - 同名通道由 restarting_channels_ 防重入；不同通道可并行恢复
//   - Shutdown 设置 shutting_down_ 后等待 restarts_inflight_ 归零
bool Application::RestartChannel(const std::string& name) {
    // 通道配置在启动后只读，无需加锁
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

    // === 设备恢复互斥门（仅 DVS 需要）===
    // 采集线程可能正在 DvsCapture::ReconnectSdk 里做 Close + USB 复位 + 5~9s 枚举等待。
    // 此时若并发重建，等于对同一台相机连做两轮复位，正是"刚恢复又掉线"的根因。
    // V4L2 通道没有线程内自愈路径，不参与该门，避免 DVS 重连被 USB 重建连带打断。
    const bool is_dvs = (config_.channels[idx].type == "dvs");
    constexpr double kRecoveryDeferLimitSec = 20.0;  // 超过此时长视为重连卡死，强制接管
    bool gate_locked = is_dvs && WatchdogManager::TryBeginDeviceRecovery();
    struct RecoveryGuard {
        bool held;
        ~RecoveryGuard() { if (held) WatchdogManager::EndDeviceRecovery(); }
    } recovery_guard{gate_locked};

    if (is_dvs && !gate_locked) {
        double elapsed = WatchdogManager::DeviceRecoveryElapsedSec();
        if (elapsed < kRecoveryDeferLimitSec) {
            // 采集线程正在自愈中：本轮不重复重建。
            // 返回 true 让看门狗重置失败计数并给出一个宽限期；
            // 若它最终失败，超时后会再次进来，届时 elapsed 超限 → 强制重建。
            LOG_WARN("[{}] soft recover: device recovery in progress ({:.1f}s), "
                     "defer rebuild to capture thread", name, elapsed);
            return true;
        }
        LOG_ERROR("[{}] soft recover: device recovery stalled ({:.1f}s), forcing rebuild "
                  "(Stop() will join the capture thread)", name, elapsed);
    }

    // 短锁：只做槽位定位、重入标记与旧实例摘除
    size_t slot = 0;
    std::unique_ptr<Pipeline> old_pipeline;
    {
        std::lock_guard<std::mutex> lk(channels_mutex_);
        if (shutting_down_.load()) {
            LOG_WARN("[{}] soft recover: shutting down, skip", name);
            return false;
        }
        // 防重入：如果该通道正在重启中，直接返回失败
        if (restarting_channels_.count(name) > 0) {
            LOG_WARN("[{}] soft recover: already in progress, skip", name);
            return false;
        }

        // 按通道名定位 Pipeline 槽位。
        // 注意：槽位里的指针允许为空 —— 上一次重建失败后槽位就是空的，
        // 这里必须仍能命中并按"从头重建"处理，否则后续重试会永远报
        // "pipeline instance not found"，3 次重试退化成 1 次即升级重启。
        slot = pipelines_.size();
        for (size_t i = 0; i < pipeline_names_.size(); ++i) {
            if (pipeline_names_[i] == name) {
                slot = i;
                break;
            }
        }
        if (slot == pipelines_.size()) {
            LOG_ERROR("[{}] soft recover: pipeline instance not found", name);
            return false;
        }

        restarting_channels_.insert(name);
        ++restarts_inflight_;
        old_pipeline = std::move(pipelines_[slot]);
    }

    // 作用域退出时归还重入标记与在途计数
    struct RestartGuard {
        Application* app;
        std::string  name;
        ~RestartGuard() {
            std::lock_guard<std::mutex> lk(app->channels_mutex_);
            app->restarting_channels_.erase(name);
            if (--app->restarts_inflight_ == 0) app->restarts_cv_.notify_all();
        }
    } restart_guard{this, name};

    // 先停旧实例：旧 Pipeline 持有 V4L2 设备 fd，必须在新 Prepare 之前
    // 析构释放，否则新 VideoCapture Open 同一设备会报
    // VIDIOC_S_FMT failed: Device or resource busy
    if (old_pipeline) {
        LOG_WARN("[{}] soft recover: stopping and restarting channel", name);
        old_pipeline->Stop();
        old_pipeline.reset();  // 立即析构 → VideoCapture 析构 → close(fd_)
        LOG_INFO("[{}] soft recover: pipeline stopped, rebuilding...", name);
    } else {
        LOG_WARN("[{}] soft recover: no live pipeline instance, rebuilding from scratch", name);
    }

    if (shutting_down_.load()) {
        LOG_WARN("[{}] soft recover: shutting down before rebuild, abort", name);
        return false;
    }

    // 重新创建 Pipeline
    const auto& ch = config_.channels[idx];
    auto new_pipeline = std::make_unique<Pipeline>();
    PipelineConfig cfg = BuildPipelineConfig(ch);
    cfg.name = ch.name;

    // 数据源由 SourceFactory 按 ch.type 创建并注入
    auto src = SourceFactory::Instance().Create(ch.type, ch);
    // 检测门控:所有通道(包括 V4L2)重新挂接推流门控(与 CreatePipelines 一致)
    // 否则重启后门控失效,相机 Push 不受控
    if (detector_scheduler_) {
        src->SetStreamGate(&detector_scheduler_->stream_active);
        if (ch.type == "dvs") {
            src->SetDetectionQueue(&detector_scheduler_->det_queue);
        }
    }
    new_pipeline->SetVideoSource(std::move(src));

    // 重新挂接看门狗喂狗回调(与 CreatePipelines 一致)
    // 否则重启后的通道不再喂狗,看门狗超时后会反复软恢复直至触发系统 reboot
    new_pipeline->SetWatchdogFeed([this, name = ch.name]() {
        watchdog_.Feed(name);
    });

    // Prepare（Open + Init + 启动下游）
    if (!new_pipeline->Prepare(cfg)) {
        LOG_ERROR("[{}] soft recover: Prepare failed, will retry from scratch", name);
        return false;  // 槽位保持为空，下一次调用会按"从头重建"处理
    }
    // 重启后始终 StartSources（USB 必须立即 StreamOn 保持活跃，
    // 门控通过 SetStreamGate 拦截 Push 即可，不需要 Stop 相机）
    if (!new_pipeline->StartSources()) {
        LOG_ERROR("[{}] soft recover: StartSources failed, will retry from scratch", name);
        return false;
    }

    // 短锁提交：若期间已开始退出，则丢弃新实例
    bool committed = false;
    {
        std::lock_guard<std::mutex> lk(channels_mutex_);
        if (!shutting_down_.load() && slot < pipelines_.size()) {
            pipelines_[slot] = std::move(new_pipeline);
            committed = true;
        }
    }
    if (!committed) {
        LOG_WARN("[{}] soft recover: shutdown in progress, discard rebuilt channel", name);
        new_pipeline->Stop();
        return false;
    }

    // 重启成功，恢复监控并重置超时计数
    watchdog_.ResumeStream(name);
    LOG_INFO("[{}] soft recover: channel restarted successfully, Push gated by stream_active", name);
    return true;
}

void Application::HeartbeatLoop() {
    int port = config_.heartbeat.port;
    int interval = config_.heartbeat.interval_seconds;
    if (port <= 0 || interval <= 0) {
        LOG_INFO("Heartbeat disabled (port={}, interval={})", port, interval);
        return;
    }

    // 收集所有启用通道的推流目标（支持 1..N 台服务器）
    std::vector<std::string> target_ips;
    for (const auto& ch : config_.channels) {
        if (!ch.enabled) continue;
        for (const auto& ip : ch.network.servers) {
            if (!ip.empty()) target_ips.push_back(ip);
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
        WatchdogManager::HardRebootNow(std::string("remote command from ") + from_ip);  // 含 reboot 失败日志,不返回
        break;  // 不可达(HardRebootNow 内部 _exit),防御编译器告警
    }

    ::close(sockfd);
    LOG_INFO("Remote command stopped");
}

void Application::WaitExit() {
    LOG_INFO("All {} channel(s) running. Press Ctrl+C to stop.", pipelines_.size());

    // DVS SDK 的具名 logger 可能到初始化后期才创建，这里再挂一次文件 sink（幂等）
    Logger::attachToRegisteredLoggers();

    // 启动心跳线程
    heartbeat_running_.store(true);
    heartbeat_thread_ = std::thread(&Application::HeartbeatLoop, this);

    // 启动远程指令线程
    command_running_.store(true);
    command_thread_ = std::thread(&Application::CommandLoop, this);

    // 记录初始 CMA，用于计算运行期间消耗量
    int64_t cma_initial = ReadCmaFreeKb();
    int cma_low_samples = 0;   // CMA 连续低于阈值的采样次数（采样周期 3s）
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

            // 维保重启检查（config.json 未开启则内部直接返回）
            CheckMaintenanceReboot(cma_free, cma_low_samples);
        }
    }
}

// 维保重启：整机 reboot，用于回收 CMA。
// 注意：进程重启无法归还内核 CMA（实测泄漏在进程 dma-buf 之外），只有 reboot 能回收。
// 触发条件（必须同时满足）：
//   1) 当前处于每日维护窗口 [window_start_hour, window_end_hour)
//   2) 可用 CMA 连续低于阈值达 cma_persist_sec 秒
// 每天最多执行一次：用日期戳文件防止重启后在同一窗口内反复触发。
void Application::CheckMaintenanceReboot(int64_t cma_free_kb, int& cma_low_samples) {
    const auto& mr = config_.maintenance_reboot;
    if (!mr.enabled || cma_free_kb < 0) return;

    // ---------- 1) 跟踪连续低水位（窗口外也跟踪，进窗口时可立即判断）----------
    const int64_t threshold_kb = static_cast<int64_t>(mr.cma_threshold_mb) * 1024;
    if (cma_free_kb >= threshold_kb) {
        cma_low_samples = 0;
        return;                       // CMA 正常，无需任何动作
    }
    ++cma_low_samples;

    // ---------- 2) 只在维护窗口内才允许重启 ----------
    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    if (::localtime_r(&now, &tm_now) == nullptr) return;
    if (tm_now.tm_hour < mr.window_start_hour || tm_now.tm_hour >= mr.window_end_hour) {
        return;                       // 窗口外：即使 CMA 耗尽也不重启
    }

    // ---------- 3) 窗口内且低水位持续够久 → 重启（每天最多一次）----------
    const int need_samples = std::max(1, mr.cma_persist_sec / 3);
    if (cma_low_samples < need_samples) {
        // 每 30s 打印一次进度，避免每 3s 刷屏
        if (cma_low_samples % 10 == 0) {
            LOG_WARN("[maintenance] in window, CMA free {} KB < {} MB ({}/{}s), watching...",
                     cma_free_kb, mr.cma_threshold_mb,
                     cma_low_samples * 3, mr.cma_persist_sec);
        }
        return;
    }

    char today[16] = {0};
    std::strftime(today, sizeof(today), "%Y-%m-%d", &tm_now);

    static const char* kStampPath = "./logs/maintenance_reboot_date";
    char last[32] = {0};
    if (FILE* f = std::fopen(kStampPath, "r")) {
        if (std::fgets(last, sizeof(last), f)) {
            last[std::strcspn(last, "\r\n")] = '\0';
        }
        std::fclose(f);
    }
    if (std::strcmp(last, today) == 0) return;  // 今天已执行过

    // 先落日期戳再重启：重启后进程重新进入窗口时据此跳过，避免窗口内反复重启
    ::mkdir("./logs", 0755);
    if (FILE* f = std::fopen(kStampPath, "w")) {
        std::fprintf(f, "%s\n", today);
        std::fclose(f);
    }
    LOG_ERROR("[maintenance] CMA free {} KB < {} MB for {}s within window {:02d}:00-{:02d}:00, "
              "rebooting to reclaim CMA",
              cma_free_kb, mr.cma_threshold_mb, mr.cma_persist_sec,
              mr.window_start_hour, mr.window_end_hour);
    if (WatchdogManager::HardRebootNow("maintenance: CMA reclaim")) return;  // 不返回
    // 被循环保护抑制：撤销日期戳，下一轮继续尝试
    ::unlink(kStampPath);
    cma_low_samples = 0;
    LOG_ERROR("[maintenance] reboot suppressed by reboot loop guard, will retry after another {}s",
              mr.cma_persist_sec);
}

void Application::Shutdown() {
    // 0. 禁止新的通道重建，并等待已开始的恢复收尾
    shutting_down_.store(true);

    // 1. 先停独立后台线程与看门狗（停止软恢复回调的触发源）
    heartbeat_running_.store(false);
    if (heartbeat_thread_.joinable()) {
        heartbeat_thread_.join();
    }

    command_running_.store(false);
    if (command_thread_.joinable()) {
        command_thread_.join();
    }

    watchdog_.Stop();

    // 看门狗 worker 已 join；这里兜底等待极少数在途重建结束（例如外部直接调用）
    {
        std::unique_lock<std::mutex> lk(channels_mutex_);
        restarts_cv_.wait_for(lk, std::chrono::seconds(30), [this] {
            return restarts_inflight_ == 0;
        });
    }

    // 2. 先停采集/编码/发送线程：此时 detector_scheduler_ 仍存活，
    //    采集线程访问 stream_active / det_queue 是安全的。
    //    槽位可能为空（软恢复 Prepare/StartSources 失败后未重建），必须判空。
    {
        std::lock_guard<std::mutex> lk(channels_mutex_);
        for (size_t i = 0; i < pipelines_.size(); ++i) {
            if (!pipelines_[i]) continue;
            pipelines_[i]->Stop();
            if (i < pipeline_names_.size()) {
                LOG_INFO("[{}] stopped", pipeline_names_[i]);
            }
        }
        pipelines_.clear();
        pipeline_names_.clear();
    }

    // 3. 采集线程已全部退出，最后停止并销毁检测调度器
    //    反序会在采集线程仍运行时释放 det_queue/stream_active → use-after-free
    if (detector_scheduler_) {
        detector_scheduler_->Stop();
        detector_scheduler_.reset();
    }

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
