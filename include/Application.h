/*
 * Application.h - 应用主类
 *
 * 封装整个视频流水线应用的启动、运行、停止逻辑。
 * 支持从 config.json 加载多路通道配置，并行启动多个 Pipeline 实例。
 *
 * 用法：
 *   Application app;
 *   return app.Run(argc, argv);
 */
#ifndef VIDEO_PIPELINE_APPLICATION_H
#define VIDEO_PIPELINE_APPLICATION_H

#include "Pipeline.h"
#include "ConfigLoader.h"
#include "IVideoSource.h"
#include "WatchdogManager.h"

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <set>

class Application {
public:
    // 入口：解析参数 → 加载配置 → 创建通道 → 等待退出 → 清理
    // 返回进程退出码
    int Run(int argc, char** argv);

private:
    // --- 启动流程 ---
    bool ParseArgs(int argc, char** argv);
    bool LoadAndInit();
    bool CreatePipelines();

    // --- 通道创建 ---
    std::unique_ptr<Pipeline>     CreateChannel(const ChannelConfig& ch);
    // DVS 数据源创建器（static：不依赖实例状态，供 SourceFactory 注册）
    static std::unique_ptr<IVideoSource> CreateDvsSource(const ChannelConfig& ch);

    // --- 软件恢复：重启指定通道（Stop → Prepare → StartSources）---
    bool RestartChannel(const std::string& name);

    // --- 运行与停止 ---
    void WaitExit();
    void Shutdown();

    // --- 设备心跳：定时 UDP 通知服务器设备在线 ---
    void HeartbeatLoop();

    // --- 辅助 ---
    void PrintUsage(const char* prog);
    static void SignalHandler(int);

    // --- 成员 ---
    std::string  config_path_ = "./config.json";
    std::string  server_override_;       // -s 覆盖所有通道服务器地址
    AppConfig    config_;
    std::vector<std::unique_ptr<Pipeline>> pipelines_;
    WatchdogManager watchdog_;
    static std::atomic<bool> s_exit;

    std::thread         heartbeat_thread_;
    std::atomic<bool>   heartbeat_running_{false};

    // --- 并发安全：保护 pipelines_ 的读写，防止 Watchdog 软恢复与主线程并发访问 ---
    std::mutex                   channels_mutex_;
    // 正在重启的通道名集合，防止 Watchdog 对同一通道并发重入
    std::set<std::string>        restarting_channels_;
};

#endif // VIDEO_PIPELINE_APPLICATION_H
