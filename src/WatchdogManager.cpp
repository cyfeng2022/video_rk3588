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
#include <ctime>
#include <sys/stat.h>
#include <dirent.h>
#include <algorithm>
#include <string>
#include <vector>

namespace {

// 设备恢复互斥门：采集线程 SDK 重连与应用层通道重建共用（见头文件说明）
std::timed_mutex       g_device_recovery_mtx;
std::atomic<bool>      g_device_recovery_active{false};
std::atomic<long long> g_device_recovery_begin_us{0};

long long SteadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

bool WatchdogManager::TryBeginDeviceRecovery() {
    if (!g_device_recovery_mtx.try_lock()) return false;
    g_device_recovery_begin_us.store(SteadyNowUs(), std::memory_order_relaxed);
    g_device_recovery_active.store(true, std::memory_order_release);
    return true;
}

void WatchdogManager::EndDeviceRecovery() {
    g_device_recovery_active.store(false, std::memory_order_release);
    g_device_recovery_mtx.unlock();
}

bool WatchdogManager::IsDeviceRecoveryInProgress() {
    return g_device_recovery_active.load(std::memory_order_acquire);
}

double WatchdogManager::DeviceRecoveryElapsedSec() {
    long long begin = g_device_recovery_begin_us.load(std::memory_order_relaxed);
    if (begin == 0) return 0.0;
    return static_cast<double>(SteadyNowUs() - begin) / 1e6;
}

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

void WatchdogManager::SuspendStream(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (suspended_.insert(name).second) {
        LOG_INFO("[watchdog] stream '{}' suspended (detection gate closed)", name);
    }
}

void WatchdogManager::ResumeStream(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (suspended_.erase(name) > 0) {
        // 恢复时重置计时，给通道重新出帧的宽限期；同时清零软恢复失败计数
        feed_times_[name] = std::chrono::steady_clock::now();
        soft_fail_counts_[name] = 0;
        LOG_INFO("[watchdog] stream '{}' resumed (detection gate open)", name);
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
    recover_thread_ = std::thread(&WatchdogManager::RecoverLoop, this);
    LOG_INFO("[watchdog] started, timeout={}s", cfg_.timeout_seconds);
}

void WatchdogManager::Stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();

    // 停止恢复 worker：若正在重建通道，等待其完成后再退出，避免半途析构
    {
        std::lock_guard<std::mutex> lk(mtx_);
        recover_stop_ = true;
        recover_queue_.clear();
    }
    recover_cv_.notify_all();
    if (recover_thread_.joinable()) recover_thread_.join();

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
                if (suspended_.count(name) > 0) continue;  // 门控挂起，不计超时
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
            // 1. 优先把通道投递给恢复 worker（不阻塞本线程，其它通道仍可被及时检测）
            // 2. 软恢复失败累计达到 soft_reboot_limit 后，触发系统 reboot
            int fail_count = 0;
            bool queued = false;
            bool need_reboot = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (suspended_.count(stream_name) > 0) continue;  // 门控挂起，不恢复

                fail_count = soft_fail_counts_[stream_name];
                if (soft_recover_ && fail_count < cfg_.soft_reboot_limit) {
                    // 恢复中的通道不重复入队
                    if (recovering_.insert(stream_name).second) {
                        recover_queue_.push_back(stream_name);
                        queued = true;
                    }
                } else {
                    need_reboot = true;
                }
            }

            if (queued) {
                recover_cv_.notify_one();
                continue;
            }
            if (!need_reboot) continue;   // 已有一轮恢复在进行中

            // 软件恢复达到上限，触发系统 reboot
            LOG_ERROR("[watchdog] stream '{}' timeout, soft recover exhausted ({}/{}), "
                      "triggering system reboot!",
                      stream_name, fail_count, cfg_.soft_reboot_limit);

            if (!HardRebootNow("stream '" + stream_name + "' no data for >" +
                               std::to_string(cfg_.timeout_seconds) + "s")) {
                // 重启被循环保护抑制（30min 内 ≥ 3 次 reboot）：
                // 不降级除名（两路缺一不可，单路流无意义），通道保留在监控表，
                // MonitorLoop 每秒会再次尝试 reboot，直到保护窗口滑过。
                LOG_ERROR("[watchdog] stream '{}' reboot suppressed (loop guard active), "
                          "will retry reboot every second until guard window expires. "
                          "NOT running degraded - all channels required.", stream_name);
            }
        }
    }
}

// 异步恢复 worker：串行执行各通道重建，避免阻塞 MonitorLoop 的超时检测。
void WatchdogManager::RecoverLoop() {
    for (;;) {
        std::string name;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            recover_cv_.wait(lk, [this] {
                return recover_stop_ || !recover_queue_.empty();
            });
            if (recover_queue_.empty()) {
                if (recover_stop_) break;
                continue;
            }
            name = std::move(recover_queue_.front());
            recover_queue_.pop_front();
        }

        int fail_count = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            fail_count = soft_fail_counts_[name];
        }
        LOG_WARN("[watchdog] stream '{}' timeout, attempting soft recover ({}/{})",
                 name, fail_count + 1, cfg_.soft_reboot_limit);

        bool ok = soft_recover_ ? soft_recover_(name) : false;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            recovering_.erase(name);
            if (ok) {
                soft_fail_counts_[name] = 0;
                feed_times_[name] = std::chrono::steady_clock::now();
            } else {
                ++soft_fail_counts_[name];
            }
        }

        if (ok) {
            LOG_INFO("[watchdog] stream '{}' soft recover succeeded", name);
        } else {
            LOG_ERROR("[watchdog] stream '{}' soft recover failed", name);
        }
    }
}

namespace {

constexpr int         kRebootWindowSec   = 1800;   // 保护窗口: 30 分钟
constexpr int         kRebootMaxInWindow = 3;      // 窗口内允许的最大重启次数
constexpr const char* kRebootHistoryPath = "./logs/reboot_history";

constexpr const char* kKernelLogDir  = "./logs";   // 内核日志保存目录
constexpr int         kKernelLogKeep = 10;         // 最多保留份数（每份约几十~几百 KB）

// 执行命令并把输出追加到文件；命令内部有 timeout，避免 USB 栈卡死时阻塞重启
void AppendCmdOutput(const char* cmd, FILE* fp) {
    FILE* p = ::popen(cmd, "r");
    if (!p) {
        ::fprintf(fp, "(popen failed: %s)\n", ::strerror(errno));
        return;
    }
    char buf[4096];
    size_t n = 0;
    while ((n = ::fread(buf, 1, sizeof(buf), p)) > 0) {
        ::fwrite(buf, 1, n, fp);
    }
    ::pclose(p);
}

// 删除最旧的 kernel_*.log，只保留最近 keep 份
void PruneKernelLogs(const std::string& dir, int keep) {
    std::vector<std::string> files;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (struct dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            if (n.rfind("kernel_", 0) == 0 && n.size() > 11 &&
                n.compare(n.size() - 4, 4, ".log") == 0) {
                files.push_back(dir + "/" + n);
            }
        }
        ::closedir(d);
    }
    if (static_cast<int>(files.size()) <= keep) return;
    std::sort(files.begin(), files.end());   // 文件名含时间戳，字典序即时间序
    int remove_n = static_cast<int>(files.size()) - keep;
    for (int i = 0; i < remove_n; ++i) ::unlink(files[i].c_str());
}

// 重启前保存内核日志。
// 相机固件卡死时，dmesg 里通常留有 USB disconnect/reset/-71/-110 等线索，
// 但 ring buffer 在重启后就没了，所以必须在 reboot() 之前落盘。
void DumpKernelLog(const std::string& reason) {
    ::mkdir(kKernelLogDir, 0755);
    PruneKernelLogs(kKernelLogDir, kKernelLogKeep - 1);  // 预留本次要写的那份

    std::time_t now = std::time(nullptr);
    char stamp[32] = {0};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));

    std::string path = std::string(kKernelLogDir) + "/kernel_" + stamp + ".log";
    FILE* fp = ::fopen(path.c_str(), "w");
    if (!fp) {
        LOG_ERROR("[watchdog] failed to create kernel log {}: {}", path, ::strerror(errno));
        return;
    }

    char timebuf[64] = {0};
    std::strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    double uptime = 0.0;
    if (FILE* u = ::fopen("/proc/uptime", "r")) {
        if (::fscanf(u, "%lf", &uptime) != 1) uptime = 0.0;
        ::fclose(u);
    }

    ::fprintf(fp, "== kernel log dump before reboot ==\n"
                  "time   : %s (epoch %ld)\n"
                  "uptime : %.1f s\n"
                  "reason : %s\n\n",
                  timebuf, static_cast<long>(now), uptime, reason.c_str());

    ::fprintf(fp, "----- dmesg -----\n");
    AppendCmdOutput("timeout 5 dmesg --time-format iso 2>&1 || timeout 5 dmesg 2>&1", fp);

    ::fprintf(fp, "\n----- lsusb -t -----\n");
    AppendCmdOutput("timeout 3 lsusb -t 2>&1", fp);

    ::fprintf(fp, "\n----- usb devices -----\n");
    AppendCmdOutput("timeout 3 sh -c 'for d in /sys/bus/usb/devices/*; do "
                    "echo \"$d idVendor=$(cat $d/idVendor 2>/dev/null) "
                    "idProduct=$(cat $d/idProduct 2>/dev/null) "
                    "product=$(cat $d/product 2>/dev/null) "
                    "authorized=$(cat $d/authorized 2>/dev/null)\"; done' 2>&1", fp);

    ::fflush(fp);
    ::fsync(::fileno(fp));
    ::fclose(fp);
    LOG_WARN("[watchdog] kernel log dumped to {} before reboot (reason: {})", path, reason);
}


// 重启循环保护：某些硬件故障（如 DVS 需断电才能复位）重启无法恢复，
// 此时无限重启比降级运行更糟。
// 返回 true = 允许重启（并已记录本次）；false = 命中循环保护，拒绝重启。
bool RebootGuardAllow() {
    std::vector<long> all;
    if (FILE* f = ::fopen(kRebootHistoryPath, "r")) {
        long v = 0;
        while (::fscanf(f, "%ld", &v) == 1) all.push_back(v);
        ::fclose(f);
    }

    long now = static_cast<long>(::time(nullptr));
    std::vector<long> recent;
    recent.reserve(all.size() + 1);
    for (long t : all) {
        if (now - t >= 0 && now - t < kRebootWindowSec) recent.push_back(t);
    }

    if (static_cast<int>(recent.size()) >= kRebootMaxInWindow) {
        LOG_ERROR("[watchdog] reboot suppressed: {} reboots within {}s, "
                  "reboot loop protection active - running degraded",
                  static_cast<int>(recent.size()), kRebootWindowSec);
        return false;
    }

    recent.push_back(now);
    ::mkdir("./logs", 0755);
    if (FILE* f = ::fopen(kRebootHistoryPath, "w")) {
        for (long t : recent) ::fprintf(f, "%ld\n", t);
        ::fclose(f);
    }
    return true;
}

}  // namespace

bool WatchdogManager::HardRebootNow(const std::string& reason) {
    // 检查必须在 Logger::shutdown() 之前：被抑制时要保持日志可用
    if (!RebootGuardAllow()) return false;

    // 重启后内核 ring buffer 会清空：先把 dmesg / USB 拓扑落盘，供事后定位故障
    DumpKernelLog(reason);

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
