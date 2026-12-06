/*
 * ConfigLoader.cpp - 统一配置加载器实现
 */
#include "ConfigLoader.h"
#include "Pipeline.h"

#include <fstream>
#include <cctype>
#include <algorithm>
#include <arpa/inet.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

// 安全读取 JSON 字段，缺失时保持默认值
template <typename T>
static void GetVal(const json& j, const char* key, T& out) {
    if (j.contains(key)) out = j[key].get<T>();
}

// 解析事件计数：支持整数或带 K/M 后缀的字符串
//   524288       → 524288
//   "512K"/"512k" → 524288  (512 × 1024)
//   "4M"/"4m"     → 4194304 (4 × 1024 × 1024)
// 用于 event_batch / max_buffer_events 等事件计数字段，提升可读性
static void ParseEventCount(const json& j, const char* key, size_t& out) {
    if (!j.contains(key)) return;
    const auto& v = j[key];
    if (v.is_number()) {
        out = v.get<size_t>();
    } else if (v.is_string()) {
        std::string s = v.get<std::string>();
        if (s.empty()) return;
        char suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(s.back())));
        std::string num_str = s;
        uint64_t mult = 1;
        if (suffix == 'k')      { mult = 1024ULL;          num_str.pop_back(); }
        else if (suffix == 'm') { mult = 1024ULL * 1024;   num_str.pop_back(); }
        try {
            out = static_cast<size_t>(std::stoull(num_str) * mult);
        } catch (...) {
            std::fprintf(stderr, "parse %s failed: invalid value '%s'\n", key, s.c_str());
        }
    }
}

// 去除首尾空白
static std::string TrimCopy(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 严格 IPv4 校验
static bool IsValidIpv4(const std::string& ip) {
    struct in_addr a{};
    return ::inet_pton(AF_INET, ip.c_str(), &a) == 1;
}

// 读取字符串列表：支持 JSON 数组，也容错接受 "a,b,c" 单字符串
static std::vector<std::string> GetStringArray(const json& j, const char* key) {
    std::vector<std::string> out;
    if (!j.contains(key)) return out;
    const auto& v = j[key];
    if (v.is_array()) {
        for (const auto& it : v) {
            if (it.is_string()) out.push_back(it.get<std::string>());
        }
        return out;
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        size_t p = 0;
        while (p <= s.size()) {
            size_t q = s.find(',', p);
            if (q == std::string::npos) q = s.size();
            out.push_back(s.substr(p, q - p));
            if (q == s.size()) break;
            p = q + 1;
        }
    }
    return out;
}

// 归一化服务器列表：去空、校验 IPv4、保序去重
static std::vector<std::string> NormalizeServerList(const std::vector<std::string>& in,
                                                    const std::string& owner) {
    std::vector<std::string> out;
    for (const auto& raw : in) {
        const std::string ip = TrimCopy(raw);
        if (ip.empty()) continue;
        if (!IsValidIpv4(ip)) {
            std::fprintf(stderr, "[Config]   [%s] 非法服务器地址已忽略: %s\n",
                         owner.c_str(), ip.c_str());
            continue;
        }
        if (std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip);
    }
    return out;
}

bool ConfigLoader::Load(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        std::fprintf(stderr, "[ConfigError] cannot open config: %s\n", path.c_str());
        return false;
    }

    try {
        json j;
        ifs >> j;
        ParseLog(j);
        ParseChannels(j);
        ParseWatchdog(j);
        ParseHeartbeat(j);
        ParseRemoteCommand(j);
        ParseMaintenanceReboot(j);
        ParseDetection(j);
        ParseNetwork(j);

        // === 端口派生：channel.server_port==0 时按 device_id 从顶层 network 派生 ===
        DerivePorts();

        // === 必填字段校验：缺失关键字段立即报错退出，避免运行时崩溃 ===
        std::string err;
        if (!Validate(err)) {
            std::fprintf(stderr, "[ConfigError] validation failed: %s\n", err.c_str());
            return false;
        }
        // 启动摘要日志：打印关键配置供排错
        PrintSummary();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[ConfigError] parse config.json failed: %s\n", e.what());
        return false;
    }
    return true;
}

// 必填字段校验：返回 false 表示校验失败，err 描述具体问题
bool ConfigLoader::Validate(std::string& err) const {
    // 至少要有1个启用的通道
    if (config_.channels.empty()) {
        err = "no channels configured";
        return false;
    }
    // 校验每个通道的必填字段
    for (size_t i = 0; i < config_.channels.size(); ++i) {
        const auto& ch = config_.channels[i];
        const std::string prefix = "channel[" + std::to_string(i) + "](" + ch.name + ")";
        if (ch.name.empty()) {
            err = prefix + ": name is empty";
            return false;
        }
        if (ch.type.empty()) {
            err = prefix + ": type is empty (must be 'v4l2' or 'dvs')";
            return false;
        }
        if (ch.type != "v4l2" && ch.type != "dvs") {
            err = prefix + ": unknown type '" + ch.type + "' (expected 'v4l2' or 'dvs')";
            return false;
        }
        if (!ch.enabled) continue;  // 禁用通道跳过后续校验
        // v4l2 通道必须配置设备路径
        if (ch.type == "v4l2" && ch.v4l2.device.empty()) {
            err = prefix + ": v4l2.device path is empty (required for v4l2 type)";
            return false;
        }
        // 网络配置必填
        if (ch.network.servers.empty()) {
            err = prefix + ": network.servers is empty (set network.servers or network.server_ip)";
            return false;
        }
        if (ch.network.servers.size() > 1 && ch.network.backend != "gst") {
            std::fprintf(stderr,
                "[Config]   [%s] WARN: %zu 个推流目标但 backend=%s，仅第一个目标生效（多目标需 backend=gst）\n",
                ch.name.c_str(), ch.network.servers.size(), ch.network.backend.c_str());
        }
        if (ch.network.server_port == 0) {
            err = prefix + ": network.server_port is 0 (set server_port or add top-level network.port_base for derivation)";
            return false;
        }
        // 编码器配置必填
        if (ch.encoder.bitrate == 0) {
            err = prefix + ": encoder.bitrate is 0";
            return false;
        }
    }
    // 心跳配置校验（如启用）
    if (config_.heartbeat.port != 0) {
        if (config_.heartbeat.interval_seconds <= 0) {
            err = "heartbeat.interval_seconds must be > 0 when heartbeat is enabled";
            return false;
        }
    }
    // 远程指令配置校验（如启用）
    if (config_.remote_command.enabled && config_.remote_command.port <= 0) {
        err = "remote_command.port must be > 0 when remote_command is enabled";
        return false;
    }
    // 维保重启配置校验（如启用）
    if (config_.maintenance_reboot.enabled) {
        const auto& mr = config_.maintenance_reboot;
        if (mr.cma_threshold_mb <= 0) {
            err = "maintenance_reboot.cma_threshold_mb must be > 0";
            return false;
        }
        if (mr.cma_persist_sec < 3) {
            err = "maintenance_reboot.cma_persist_sec must be >= 3";
            return false;
        }
        if (mr.window_start_hour < 0 || mr.window_start_hour > 23 ||
            mr.window_end_hour   < 0 || mr.window_end_hour   > 24 ||
            mr.window_start_hour >= mr.window_end_hour) {
            err = "maintenance_reboot window invalid (require 0<=start<end<=24)";
            return false;
        }
    }
    return true;
}

// 启动摘要日志：打印关键配置供排错
void ConfigLoader::PrintSummary() const {
    std::fprintf(stderr, "[Config] channels=%zu, heartbeat_port=%d, heartbeat_interval=%ds\n",
                 config_.channels.size(),
                 config_.heartbeat.port,
                 config_.heartbeat.interval_seconds);
    for (size_t i = 0; i < config_.channels.size(); ++i) {
        const auto& ch = config_.channels[i];
        // 根据通道类型取采集分辨率/帧率
        int w = 0, h = 0, fps = 0;
        std::string dev_or_mode;
        if (ch.type == "dvs") {
            w = ch.dvs.width; h = ch.dvs.height; fps = ch.dvs.fps;
            dev_or_mode = "mode=" + ch.dvs.mode;
        } else {
            w = ch.v4l2.width; h = ch.v4l2.height; fps = ch.v4l2.fps;
            dev_or_mode = "dev=" + ch.v4l2.device;
        }
        std::string dest;
        for (size_t k = 0; k < ch.network.servers.size(); ++k) {
            if (k) dest += ",";
            dest += ch.network.servers[k];
        }
        std::fprintf(stderr, "[Config]   [%s] type=%s enabled=%d %dx%d@%dfps %s "
                             "servers=[%s]:%d bitrate=%d gop=%d\n",
                     ch.name.c_str(), ch.type.c_str(), (int)ch.enabled,
                     w, h, fps, dev_or_mode.c_str(),
                     dest.c_str(), ch.network.server_port,
                     ch.encoder.bitrate, ch.encoder.gop);
    }
    // 维保重启摘要（关闭时只打印一行 disabled，便于确认开关状态）
    const auto& mr = config_.maintenance_reboot;
    if (!mr.enabled) {
        std::fprintf(stderr, "[Config] maintenance_reboot=disabled\n");
    } else {
        std::fprintf(stderr, "[Config] maintenance_reboot=on (CMA<%dMB for %ds, window %02d:00-%02d:00)\n",
                     mr.cma_threshold_mb, mr.cma_persist_sec,
                     mr.window_start_hour, mr.window_end_hour);
    }
}

void ConfigLoader::ParseLog(const json& j) {
    if (!j.contains("log")) return;
    auto& v = j["log"];
    GetVal(v, "enable_console",    config_.log.enable_console);
    GetVal(v, "enable_file",       config_.log.enable_file);
    GetVal(v, "file_path",         config_.log.file_path);
    GetVal(v, "max_file_size_mb",  config_.log.max_file_size_mb);
    GetVal(v, "max_files",         config_.log.max_files);
    GetVal(v, "log_level",         config_.log.log_level);
}

void ConfigLoader::ParseChannels(const json& j) {
    if (!j.contains("channels")) return;

    for (auto& item : j["channels"]) {
        ChannelConfig ch;
        GetVal(item, "name", ch.name);
        GetVal(item, "enabled", ch.enabled);
        GetVal(item, "type", ch.type);

        if (item.contains("v4l2")) {
            auto& v = item["v4l2"];
            GetVal(v, "device", ch.v4l2.device);
            GetVal(v, "width",  ch.v4l2.width);
            GetVal(v, "height", ch.v4l2.height);
            GetVal(v, "fps",    ch.v4l2.fps);
            GetVal(v, "format", ch.v4l2.format);
        }

        if (item.contains("dvs")) {
            auto& v = item["dvs"];
            GetVal(v, "mock",                ch.dvs.mock);
            GetVal(v, "mock_events_per_sec", ch.dvs.mock_events_per_sec);
            GetVal(v, "mode",                ch.dvs.mode);
            GetVal(v, "serial",              ch.dvs.serial);
            GetVal(v, "vid",                 ch.dvs.vid);
            GetVal(v, "pid",                 ch.dvs.pid);
            GetVal(v, "event_rate_threshold", ch.dvs.event_rate_threshold);
            GetVal(v, "sync_batch_time_us",  ch.dvs.sync_batch_time_us);
            GetVal(v, "width",               ch.dvs.width);
            GetVal(v, "height",              ch.dvs.height);
            GetVal(v, "fps",                 ch.dvs.fps);
            GetVal(v, "output_format",       ch.dvs.output_format);
            GetVal(v, "pool_size",           ch.dvs.pool_size);
            ParseEventCount(v, "event_batch",         ch.dvs.event_batch);
            ParseEventCount(v, "max_buffer_events",   ch.dvs.max_buffer_events);
            GetVal(v, "render_mode",         ch.dvs.render_mode);
            GetVal(v, "render_brightness",   ch.dvs.render_brightness);
            GetVal(v, "record_enabled",      ch.dvs.record_enabled);
            GetVal(v, "record_path",         ch.dvs.record_path);
            GetVal(v, "config_params_path",  ch.dvs.config_params_path);
            GetVal(v, "export_config_path",  ch.dvs.export_config_path);
            GetVal(v, "enable_transform",   ch.dvs.enable_transform);
            GetVal(v, "calib_path",          ch.dvs.calib_path);
        }

        if (item.contains("encoder")) {
            auto& v = item["encoder"];
            GetVal(v, "bitrate",     ch.encoder.bitrate);
            GetVal(v, "gop",         ch.encoder.gop);
            GetVal(v, "rc_mode",     ch.encoder.rc_mode);
            GetVal(v, "profile",     ch.encoder.profile);
            GetVal(v, "level",       ch.encoder.level);
            GetVal(v, "qp_init",     ch.encoder.qp_init);
            GetVal(v, "low_latency", ch.encoder.low_latency);
        }

        if (item.contains("network")) {
            auto& v = item["network"];
            GetVal(v, "server_ip",   ch.network.server_ip);
            GetVal(v, "server_ip2",  ch.network.server_ip2);
            ch.network.servers = GetStringArray(v, "servers");
            GetVal(v, "server_port", ch.network.server_port);
            GetVal(v, "port_offset", ch.network.port_offset);
            GetVal(v, "transport",   ch.network.transport);
            GetVal(v, "backend",     ch.network.backend);
        }

        // 队列深度（通道级，可选；缺省 10）
        GetVal(item, "queue_cap", ch.queue_cap);
        if (ch.queue_cap < 2)  ch.queue_cap = 2;    // 太小会反压采集线程导致丢帧
        if (ch.queue_cap > 30) ch.queue_cap = 30;

        if (item.contains("reconnect")) {
            auto& v = item["reconnect"];
            GetVal(v, "strategy",           ch.reconnect.strategy);
            GetVal(v, "select_timeout_ms",  ch.reconnect.select_timeout_ms);
            GetVal(v, "timeout_threshold",  ch.reconnect.timeout_threshold);
            GetVal(v, "no_event_threshold", ch.reconnect.no_event_threshold);
            GetVal(v, "max_reconnect",      ch.reconnect.max_reconnect);
            GetVal(v, "reconnect_delay_s",  ch.reconnect.reconnect_delay_s);
        }

        config_.channels.push_back(std::move(ch));
    }
}

// ===== 辅助函数 =====

void ConfigLoader::ParseWatchdog(const json& j) {
    if (!j.contains("watchdog")) return;
    auto& v = j["watchdog"];
    GetVal(v, "enabled",             config_.watchdog.enabled);
    GetVal(v, "timeout_seconds",     config_.watchdog.timeout_seconds);
    GetVal(v, "device_path",         config_.watchdog.device_path);
    GetVal(v, "use_hw_watchdog",     config_.watchdog.use_hw_watchdog);
}

void ConfigLoader::ParseHeartbeat(const json& j) {
    if (!j.contains("heartbeat")) return;
    auto& v = j["heartbeat"];
    GetVal(v, "interval_seconds",    config_.heartbeat.interval_seconds);
    GetVal(v, "port",                config_.heartbeat.port);
    GetVal(v, "device_id",          config_.heartbeat.device_id);
}

void ConfigLoader::ParseRemoteCommand(const json& j) {
    if (!j.contains("remote_command")) return;
    auto& v = j["remote_command"];
    GetVal(v, "enabled", config_.remote_command.enabled);
    GetVal(v, "port",    config_.remote_command.port);
    GetVal(v, "token",   config_.remote_command.token);
}

void ConfigLoader::ParseMaintenanceReboot(const json& j) {
    if (!j.contains("maintenance_reboot")) return;
    auto& v = j["maintenance_reboot"];
    GetVal(v, "enabled",          config_.maintenance_reboot.enabled);
    GetVal(v, "cma_threshold_mb", config_.maintenance_reboot.cma_threshold_mb);
    GetVal(v, "cma_persist_sec",  config_.maintenance_reboot.cma_persist_sec);
    GetVal(v, "window_start_hour", config_.maintenance_reboot.window_start_hour);
    GetVal(v, "window_end_hour",   config_.maintenance_reboot.window_end_hour);
}

void ConfigLoader::ParseDetection(const json& j) {
    if (!j.contains("detection")) return;
    auto& v = j["detection"];
    GetVal(v, "enabled",               config_.detection.enabled);
    GetVal(v, "mode",                  config_.detection.mode);
    GetVal(v, "model_path",            config_.detection.model_path);
    GetVal(v, "confidence_threshold",  config_.detection.confidence_threshold);
    GetVal(v, "event_count_threshold", config_.detection.event_count_threshold);
    GetVal(v, "target_persist_sec",    config_.detection.target_persist_sec);
    GetVal(v, "no_target_persist_sec", config_.detection.no_target_persist_sec);
}

// 顶层 network 配置（用于多设备端口派生和字段继承）
void ConfigLoader::ParseNetwork(const json& j) {
    if (!j.contains("network")) return;
    auto& v = j["network"];
    GetVal(v, "server_ip",   config_.network.server_ip);
    GetVal(v, "server_ip2",  config_.network.server_ip2);
    config_.network.servers = GetStringArray(v, "servers");
    GetVal(v, "port_base",   config_.network.port_base);
    GetVal(v, "port_stride", config_.network.port_stride);
    GetVal(v, "transport",   config_.network.transport);
    GetVal(v, "backend",     config_.network.backend);
}

// 从 device_id 提取数字索引
//   "SN0001" → 1, "SN0002" → 2, "SN0010" → 10
//   无效格式 → 0（视为未编号设备）
static int ExtractDeviceIndex(const std::string& device_id) {
    if (device_id.empty()) return 0;
    // 从末尾提取连续数字
    size_t i = device_id.size();
    while (i > 0 && std::isdigit(static_cast<unsigned char>(device_id[i - 1]))) {
        --i;
    }
    if (i >= device_id.size()) return 0;  // 无数字
    try {
        return std::stoi(device_id.substr(i));
    } catch (...) {
        return 0;
    }
}

// 端口派生：channel.server_port==0 时从顶层 network + device_id 派生
//   派生公式: port = port_base + port_stride × (device_index - 1) + port_offset
//   示例(port_base=6000, stride=2):
//     SN0001: DVS(offset=0)→6000, USB(offset=1)→6001
//     SN0002: DVS→6002, USB→6003
void ConfigLoader::DerivePorts() {
    // ---- 1) 服务器目标归一化（与 port_base 无关，必须始终执行）----
    //   优先级: 通道 network.servers > 顶层 network.servers > [server_ip, server_ip2]
    {
        std::vector<std::string> top = config_.network.servers;
        if (top.empty()) {
            top.push_back(config_.network.server_ip);
            top.push_back(config_.network.server_ip2);
        }
        config_.network.servers = NormalizeServerList(top, "top-level");
        if (!config_.network.servers.empty())
            config_.network.server_ip = config_.network.servers.front();
    }

    for (auto& ch : config_.channels) {
        // server_ip 继承（未显式配置时）
        if (ch.network.server_ip.empty() || ch.network.server_ip == "192.168.1.100") {
            if (!config_.network.server_ip.empty())
                ch.network.server_ip = config_.network.server_ip;
        }
        // server_ip2 继承（空=未配置；与主服务器相同则忽略，避免重复发包）
        if (ch.network.server_ip2.empty() && !config_.network.server_ip2.empty())
            ch.network.server_ip2 = config_.network.server_ip2;
        if (!ch.network.server_ip2.empty() && ch.network.server_ip2 == ch.network.server_ip) {
            std::fprintf(stderr, "[Config]   [%s] server_ip2 与 server_ip 相同，已忽略\n",
                         ch.name.c_str());
            ch.network.server_ip2.clear();
        }

        // 目标列表归一化
        std::vector<std::string> list = ch.network.servers;
        if (list.empty()) {
            if (!config_.network.servers.empty()) {
                list = config_.network.servers;
            } else {
                list.push_back(ch.network.server_ip);
                list.push_back(ch.network.server_ip2);
            }
        }
        ch.network.servers = NormalizeServerList(list, ch.name);
        if (!ch.network.servers.empty()) {
            ch.network.server_ip  = ch.network.servers.front();
            ch.network.server_ip2 = (ch.network.servers.size() > 1) ? ch.network.servers[1] : "";
        }

        // transport 继承
        if (ch.network.transport == "tcp" && !config_.network.transport.empty()) {
            ch.network.transport = config_.network.transport;
        }
        // backend 继承
        if (ch.network.backend == "socket" && !config_.network.backend.empty()) {
            ch.network.backend = config_.network.backend;
        }
    }

    // ---- 2) 端口派生（顶层未配置 port_base 时跳过）----
    int dev_idx = ExtractDeviceIndex(config_.heartbeat.device_id);
    int base_offset = (dev_idx > 0) ? (dev_idx - 1) : 0;

    if (config_.network.port_base > 0) {
        for (auto& ch : config_.channels) {
            // server_port 派生（仅在未显式设置时）
            if (ch.network.server_port == 0) {
                ch.network.server_port = config_.network.port_base
                                       + config_.network.port_stride * base_offset
                                       + ch.network.port_offset;
            }
        }
        std::fprintf(stderr, "[Config] device_id=%s (index=%d), port_base=%d, stride=%d → "
                             "derived ports per channel:\n",
                     config_.heartbeat.device_id.c_str(), dev_idx,
                     config_.network.port_base, config_.network.port_stride);
    } else {
        std::fprintf(stderr, "[Config] port_base 未配置（端口需通道内显式指定），目标列表:\n");
    }

    for (const auto& ch : config_.channels) {
        std::string dest;
        for (size_t i = 0; i < ch.network.servers.size(); ++i) {
            if (i) dest += ", ";
            dest += ch.network.servers[i] + ":" + std::to_string(ch.network.server_port);
        }
        std::fprintf(stderr, "[Config]   [%s] %zu 目标: %s (offset=%d)\n",
                     ch.name.c_str(), ch.network.servers.size(),
                     dest.c_str(), ch.network.port_offset);
    }
}

PixelFmt ParseFormat(const std::string& fmt) {
    if (fmt == "bgr")  return PixelFmt::BGR888;
    if (fmt == "rgb")  return PixelFmt::RGB888;
    if (fmt == "nv12") return PixelFmt::NV12;
    return PixelFmt::YUYV;
}

PipelineConfig BuildPipelineConfig(const ChannelConfig& ch) {
    PipelineConfig cfg;

    // 编码参数（字符串 → MPP 数值）
    cfg.bitrate     = ch.encoder.bitrate;
    cfg.gop         = ch.encoder.gop;
    cfg.qp_init     = ch.encoder.qp_init;
    cfg.low_latency = ch.encoder.low_latency;

    // rc_mode 直接对应 MppEncRcMode（rk_venc_rc.h）：0=VBR, 1=CBR, 2=FIXQP, 3=AVBR
    // 注意 CBR 是 1 不是 0，写反会让配置里的 "cbr" 实际跑成 VBR
    if (ch.encoder.rc_mode == "cbr")        cfg.rc_mode = 1;
    else if (ch.encoder.rc_mode == "fixqp") cfg.rc_mode = 2;  // 固定 QP，码率随内容浮动
    else if (ch.encoder.rc_mode == "avbr")  cfg.rc_mode = 3;  // 按帧内运动量自适应目标码率
    else                                    cfg.rc_mode = 0;  // vbr

    // profile: "baseline"→66, "main"→77, "high"→100
    if (ch.encoder.profile == "baseline")      cfg.profile = 66;
    else if (ch.encoder.profile == "main")     cfg.profile = 77;
    else                                       cfg.profile = 100;

    // level: 浮点 → 整数 (×10)，如 4.1 → 41
    cfg.level = (int)(ch.encoder.level * 10 + 0.5);

    // 网络
    cfg.server_ip   = ch.network.server_ip;
    cfg.server_ip2  = ch.network.server_ip2;
    cfg.servers     = ch.network.servers;
    cfg.server_port = ch.network.server_port;
    cfg.transport   = (ch.network.transport == "udp") ? Transport::UDP : Transport::TCP;
    cfg.backend    = ch.network.backend;

    if (ch.type == "dvs") {
        cfg.source_type     = SourceType::DVS_CAMERA;
        cfg.cap_width       = ch.dvs.width;
        cfg.cap_height      = ch.dvs.height;
        cfg.cap_fps         = ch.dvs.fps;
        cfg.cap_format      = ParseFormat(ch.dvs.output_format);
        cfg.dvs_cfg.width       = ch.dvs.width;
        cfg.dvs_cfg.height      = ch.dvs.height;
        cfg.dvs_cfg.fps         = ch.dvs.fps;
        cfg.dvs_cfg.out_format  = ParseFormat(ch.dvs.output_format);
        cfg.dvs_cfg.pool_size   = ch.dvs.pool_size;
        cfg.dvs_cfg.event_batch = ch.dvs.event_batch;
        cfg.dvs_cfg.render_brightness = ch.dvs.render_brightness;
        // 渲染配色（仅 BGR888 生效）
        if (ch.dvs.render_mode == "blue_white")       cfg.dvs_cfg.render_mode = RenderMode::BLUE_WHITE;
        else if (ch.dvs.render_mode == "gray")        cfg.dvs_cfg.render_mode = RenderMode::GRAY;
        else if (ch.dvs.render_mode == "gray_reverse") cfg.dvs_cfg.render_mode = RenderMode::GRAY_REVERSE;
        else if (ch.dvs.render_mode == "dark")        cfg.dvs_cfg.render_mode = RenderMode::DARK;
        else                                          cfg.dvs_cfg.render_mode = RenderMode::RED_GREEN;
    } else {
        cfg.source_type = SourceType::V4L2_CAMERA;
        cfg.device      = ch.v4l2.device;
        cfg.cap_width   = ch.v4l2.width;
        cfg.cap_height  = ch.v4l2.height;
        cfg.cap_fps     = ch.v4l2.fps;
        cfg.cap_format  = ParseFormat(ch.v4l2.format);
    }

    // 队列深度（同时决定 RGA 输出池大小与三个阻塞队列容量）
    cfg.queue_cap = ch.queue_cap;

    return cfg;
}
