/*
 * WatchdogManager.h - 看门狗管理器
 *
 * 功能：监控所有摄像头数据流，任一路超时无数据时按"通道软恢复 → 整机重启"分级处理。
 *
 * 工作原理：
 *   1. 每路摄像头注册到 WatchdogManager，获得独立的时间戳
 *   2. 摄像头每产出一帧调用 Feed()，更新该路时间戳
 *   3. 监控线程每秒检查所有注册的流，超时后把通道投递给恢复线程
 *   4. 恢复线程重建该通道；连续失败达到 soft_reboot_limit 次才触发系统 reboot
 *      （恢复在独立线程执行，一路重建不会阻塞其它通道的超时检测）
 *
 * 硬件看门狗（可选）：
 *   打开 /dev/watchdog0，定期写入 'V' 喂狗
 *   如果进程崩溃，硬件看门狗超时后自动复位系统
 */
#ifndef VIDEO_PIPELINE_WATCHDOG_MANAGER_H
#define VIDEO_PIPELINE_WATCHDOG_MANAGER_H

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <mutex>
#include <condition_variable>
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

    // 挂起一路监控：检测门控关闭期间 V4L2 通道故意不出帧，不应计超时
    void SuspendStream(const std::string& name);

    // 恢复一路监控：门控开启，重置该路计时并清零软恢复失败计数
    void ResumeStream(const std::string& name);

    // 设置软件恢复回调（超时时优先调用，重启指定通道）
    // 回调返回 true 表示恢复成功，false 表示恢复失败
    using SoftRecoverCallback = std::function<bool(const std::string& stream_name)>;
    void SetSoftRecoverCallback(SoftRecoverCallback cb) { soft_recover_ = std::move(cb); }

    // 启动监控线程
    void Start();

    // 停止监控线程
    void Stop();

    // 执行硬重启: 先把内核日志(dmesg/lsusb)落盘,再落盘应用日志+sync,
    // 最后 reboot() 系统调用(需 root/CAP_SYS_BOOT)。
    // reason 会写入内核日志文件名头部，便于区分是哪条路径触发的重启。
    // 成功路径不返回; 失败(如权限不足 EPERM)会记录错误到 stderr 与日志文件后 _exit(1)。
    // 返回 false 表示被"重启循环保护"抑制(未重启)，调用方应降级运行。
    static bool HardRebootNow(const std::string& reason = "unspecified");

    // --- 设备恢复互斥门 ---
    // 采集线程内的 SDK 重连(DvsCapture::ReconnectSdk)与应用层的通道重建
    // (Application::RestartChannel)会操作同一路 USB 设备，并发执行等于对同一台
    // 相机连续做 Close / USB 复位 / Open，导致"刚恢复又掉线"。
    // 两者必须通过该门串行化：同一时刻只允许一个恢复者。
    // TryBegin 为非阻塞；End 必须由加锁的同一线程调用。
    static bool   TryBeginDeviceRecovery();
    static void   EndDeviceRecovery();
    static bool   IsDeviceRecoveryInProgress();
    // 当前恢复已持续时长（秒），无恢复进行中返回 0
    static double DeviceRecoveryElapsedSec();

private:
    void MonitorLoop();
    void RecoverLoop();   // 异步通道恢复 worker（避免 MonitorLoop 被耗时重建阻塞）
    void FeedHwWatchdog();

    WatchdogConfig    cfg_;
    std::atomic<bool> running_{false};
    std::thread       thread_;

    // 异步恢复：MonitorLoop 只负责发现超时并投递任务，恢复动作在独立线程执行。
    // 这样一路重建（可达数秒~数十秒）不会阻塞其它通道的超时检测。
    std::thread                  recover_thread_;
    std::condition_variable      recover_cv_;
    std::deque<std::string>      recover_queue_;   // 待恢复通道（恢复中不重复入队）
    std::unordered_set<std::string> recovering_;   // 正在恢复中的通道
    bool                         recover_stop_ = false;

    // 各路最后喂狗时间
    std::mutex  mtx_;
    std::unordered_map<std::string,
        std::chrono::steady_clock::time_point> feed_times_;

    // 各路软件恢复失败次数（累计达到 soft_reboot_limit 后触发系统 reboot）
    std::unordered_map<std::string, int> soft_fail_counts_;

    // 被挂起的流（检测门控关闭期间），监控线程跳过超时判定
    std::unordered_set<std::string> suspended_;

    // 硬件看门狗 fd
    int hw_fd_ = -1;

    // 软件恢复回调（由 Application 设置）
    SoftRecoverCallback soft_recover_;
};

#endif // VIDEO_PIPELINE_WATCHDOG_MANAGER_H
