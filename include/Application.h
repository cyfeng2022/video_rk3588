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
#include "DetectorScheduler.h"

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <set>

class Application {
public:
    // 入口：解析参数 → 加载配置 → 创建通道 → 等待退出 → 清理
    // 返回进程退出码
    int Run(int argc, char** argv);

    // DVS 数据源创建器（static：不依赖实例状态，供 SourceFactory 注册）
    // 声明为 public，便于源文件作用域内的 SourceRegistrar 取地址注册
    static std::unique_ptr<IVideoSource> CreateDvsSource(const ChannelConfig& ch);

private:
    // --- 启动流程 ---
    bool ParseArgs(int argc, char** argv);
    bool LoadAndInit();
    bool CreatePipelines();

    // --- 通道创建 ---
    std::unique_ptr<Pipeline>     CreateChannel(const ChannelConfig& ch);

    // --- 软件恢复：重启指定通道（Stop → Prepare → StartSources）---
    bool RestartChannel(const std::string& name);

    // --- 运行与停止 ---
    void WaitExit();
    void Shutdown();

    // --- 设备心跳：定时 UDP 通知服务器设备在线 ---
    void HeartbeatLoop();

    // --- 远程指令：UDP 接收服务器指令（reboot 等），与心跳对称 ---
    void CommandLoop();

    // --- 维保重启：CMA 兜底 + 每日低峰窗口，触发整机 reboot ---
    // 采样周期固定 3s；cma_low_samples 为连续低于阈值的采样次数（由调用方维护）
    void CheckMaintenanceReboot(int64_t cma_free_kb, int& cma_low_samples);

    // --- 辅助 ---
    void PrintUsage(const char* prog);
    static void SignalHandler(int);

    // --- 成员 ---
    std::string  config_path_ = "./config.json";
    std::string  server_override_;       // -s 覆盖所有通道服务器地址
    AppConfig    config_;
    std::vector<std::unique_ptr<Pipeline>> pipelines_;
    std::vector<std::string> pipeline_names_;  // 与 pipelines_ 一一对应的通道名,禁用/失败的通道不入库
    WatchdogManager watchdog_;
    static std::atomic<bool> s_exit;

    std::thread         heartbeat_thread_;
    std::atomic<bool>   heartbeat_running_{false};

    std::thread         command_thread_;
    std::atomic<bool>   command_running_{false};

    // --- 检测门控：DVS 帧先检测,有目标才推两路流 ---
    std::unique_ptr<DetectorScheduler> detector_scheduler_;

    // --- 并发安全：保护 pipelines_ 的读写，防止 Watchdog 软恢复与主线程并发访问 ---
    // 注意：该锁只保护槽位读写，不跨 Stop()/Prepare() 等耗时操作持有
    std::mutex                   channels_mutex_;
    // 正在重启的通道名集合，防止 Watchdog 对同一通道并发重入
    std::set<std::string>        restarting_channels_;

    // 退出协调：Shutdown 后禁止新的通道重建；并等待已开始的重建收尾
    std::atomic<bool>            shutting_down_{false};
    int                          restarts_inflight_ = 0;   // 受 channels_mutex_ 保护
    std::condition_variable      restarts_cv_;             // 重建计数归零时通知
};

#endif // VIDEO_PIPELINE_APPLICATION_H
