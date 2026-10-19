/*
 * WatchdogManager.h - 看门狗管理器
 *
 * 功能：监控所有摄像头数据流，任一路超时无数据即触发系统复位。
 *
 * 工作原理：
 *   1. 每路摄像头注册到 WatchdogManager，获得独立的时间戳
 *   2. 摄像头每产出一帧调用 Feed()，更新该路时间戳
 *   3. 监控线程每秒检查所有注册的流
 *   4. 任一路超过 timeout_seconds 未喂狗 → 触发系统 reboot
 *
 * 硬件看门狗（可选）：
 *   打开 /dev/watchdog0，定期写入 'V' 喂狗
 *   如果进程崩溃，硬件看门狗超时后自动复位系统
 */
#ifndef VIDEO_PIPELINE_WATCHDOG_MANAGER_H
#define VIDEO_PIPELINE_WATCHDOG_MANAGER_H

#include <string>
#include <unordered_map>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>

struct WatchdogConfig {
    bool        enabled            = true;
    int         timeout_seconds    = 10;       // 任一路无数据超时（秒）
    std::string device_path        = "/dev/watchdog0";
    bool        use_hw_watchdog    = false;    // 是否启用硬件看门狗
    int         soft_reboot_limit   = 3;       // 软件重启次数上限（超过后触发系统 reboot）
};

class WatchdogManager {
public:
    WatchdogManager();
    ~WatchdogManager();

    void Init(const WatchdogConfig& cfg);

    // 注册一路数据流（启动前调用）
    void RegisterStream(const std::string& name);

    // 注销一路数据流
    void UnregisterStream(const std::string& name);

    // 喂狗：某路数据流产出一帧时调用
    void Feed(const std::string& name);

    // 设置软件恢复回调（超时时优先调用，重启指定通道）
    // 回调返回 true 表示恢复成功，false 表示恢复失败
    using SoftRecoverCallback = std::function<bool(const std::string& stream_name)>;
    void SetSoftRecoverCallback(SoftRecoverCallback cb) { soft_recover_ = std::move(cb); }

    // 启动监控线程
    void Start();

    // 停止监控线程
    void Stop();

    // 执行硬重启: 先落盘日志+sync,再 reboot() 系统调用(需 root/CAP_SYS_BOOT)。
    // 成功路径不返回; 失败(如权限不足 EPERM)会记录错误到 stderr 与日志文件后 _exit(1)。
    static void HardRebootNow();

private:
    void MonitorLoop();
    void FeedHwWatchdog();

    WatchdogConfig    cfg_;
    std::atomic<bool> running_{false};
    std::thread       thread_;

    // 各路最后喂狗时间
    std::mutex  mtx_;
    std::unordered_map<std::string,
        std::chrono::steady_clock::time_point> feed_times_;

    // 各路软件恢复失败次数（累计达到 soft_reboot_limit 后触发系统 reboot）
    std::unordered_map<std::string, int> soft_fail_counts_;

    // 硬件看门狗 fd
    int hw_fd_ = -1;

    // 软件恢复回调（由 Application 设置）
    SoftRecoverCallback soft_recover_;
};

#endif // VIDEO_PIPELINE_WATCHDOG_MANAGER_H
