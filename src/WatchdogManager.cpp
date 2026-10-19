/*
 * WatchdogManager.cpp - 看门狗管理器实现
 */
#include "WatchdogManager.h"
#include "Logger.h"

#include <fcntl.h>
#include <unistd.h>
#include <linux/reboot.h>
#include <sys/reboot.h>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include <vector>

WatchdogManager::WatchdogManager() {}

WatchdogManager::~WatchdogManager() {
    Stop();
}

void WatchdogManager::Init(const WatchdogConfig& cfg) {
    cfg_ = cfg;
}

void WatchdogManager::RegisterStream(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    feed_times_[name] = std::chrono::steady_clock::now();
    LOG_INFO("[watchdog] registered stream: {}", name);
}

void WatchdogManager::UnregisterStream(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    feed_times_.erase(name);
}

void WatchdogManager::Feed(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = feed_times_.find(name);
    if (it != feed_times_.end()) {
        it->second = std::chrono::steady_clock::now();
    }
}

void WatchdogManager::FeedHwWatchdog() {
    if (hw_fd_ >= 0) {
        ::write(hw_fd_, "V", 1);
    }
}

void WatchdogManager::Start() {
    if (!cfg_.enabled) {
        LOG_INFO("[watchdog] disabled by config");
        return;
    }

    // 打开硬件看门狗（可选）
    if (cfg_.use_hw_watchdog) {
        hw_fd_ = ::open(cfg_.device_path.c_str(), O_WRONLY);
        if (hw_fd_ < 0) {
            LOG_WARN("[watchdog] failed to open {}: {}, software only",
                      cfg_.device_path, strerror(errno));
        } else {
            LOG_INFO("[watchdog] hardware watchdog enabled: {}", cfg_.device_path);
        }
    }

    running_ = true;
    thread_ = std::thread(&WatchdogManager::MonitorLoop, this);
    LOG_INFO("[watchdog] started, timeout={}s", cfg_.timeout_seconds);
}

void WatchdogManager::Stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();

    // 关闭硬件看门狗（写 'V' magic close，停止硬件看门狗）
    if (hw_fd_ >= 0) {
        ::write(hw_fd_, "V", 1);
        ::close(hw_fd_);
        hw_fd_ = -1;
    }
    LOG_INFO("[watchdog] stopped");
}

void WatchdogManager::MonitorLoop() {
    while (running_) {
        // 每秒检查一次
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!running_) break;

        // 喂硬件看门狗
        FeedHwWatchdog();

        // 检查所有注册的流
        auto now = std::chrono::steady_clock::now();
        std::vector<std::string> timed_out_streams;
        int active_count = 0;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& [name, last_feed] : feed_times_) {
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    now - last_feed).count();
                if (elapsed > cfg_.timeout_seconds) {
                    timed_out_streams.push_back(name);
                } else {
                    active_count++;
                }
            }
        }

        for (const auto& stream_name : timed_out_streams) {
            // 分级恢复策略：
            // 1. 优先尝试软件恢复（重启该通道 Pipeline）
            // 2. 软件恢复失败累计达到 soft_reboot_limit 后，触发系统 reboot
            int fail_count = 0;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                fail_count = soft_fail_counts_[stream_name];
            }

            if (soft_recover_ && fail_count < cfg_.soft_reboot_limit) {
                LOG_WARN("[watchdog] stream '{}' timeout, attempting soft recover ({}/{})",
                          stream_name, fail_count + 1, cfg_.soft_reboot_limit);
                bool ok = soft_recover_(stream_name);
                if (ok) {
                    LOG_INFO("[watchdog] stream '{}' soft recover succeeded", stream_name);
                    std::lock_guard<std::mutex> lk(mtx_);
                    soft_fail_counts_[stream_name] = 0;
                    // 重新注册喂狗时间，给恢复后的通道一个宽限期
                    feed_times_[stream_name] = std::chrono::steady_clock::now();
                } else {
                    LOG_ERROR("[watchdog] stream '{}' soft recover failed", stream_name);
                    std::lock_guard<std::mutex> lk(mtx_);
                    soft_fail_counts_[stream_name]++;
                }
                continue;
            }

            // 软件恢复达到上限，触发系统 reboot
            LOG_ERROR("[watchdog] stream '{}' timeout, soft recover exhausted ({}/{}), "
                      "triggering system reboot!",
                      stream_name, cfg_.soft_reboot_limit, cfg_.soft_reboot_limit);

            HardRebootNow();
        }
    }
}

void WatchdogManager::HardRebootNow() {
    Logger::shutdown();              // 先落盘: reboot 成功后不再有机会写日志
    ::sync();
    ::reboot(LINUX_REBOOT_CMD_RESTART);
    // 仅 reboot() 失败能走到这里(最常见: 非 root 运行, errno=EPERM)。
    // Logger 已关闭, 直接写 stderr 并追加到日志文件, 避免静默退出。
    int e = errno;
    fprintf(stderr, "[FATAL] reboot() failed: %s (errno=%d, need root/CAP_SYS_BOOT)\n",
            strerror(e), e);
    int fd = ::open("./logs/video_streamer.log", O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd >= 0) {
        dprintf(fd, "[FATAL] reboot() failed: %s (errno=%d, need root/CAP_SYS_BOOT)\n",
                strerror(e), e);
        ::close(fd);
    }
    _exit(1);
}
