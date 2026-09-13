/*
 * ConfigLoader.cpp - 统一配置加载器实现
 */
#include "ConfigLoader.h"
#include "Pipeline.h"

#include <fstream>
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
        if (ch.network.server_ip.empty()) {
            err = prefix + ": network.server_ip is empty";
            return false;
        }
        if (ch.network.server_port == 0) {
            err = prefix + ": network.server_port is 0 (invalid)";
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
        std::fprintf(stderr, "[Config]   [%s] type=%s enabled=%d %dx%d@%dfps %s "
                             "server=%s:%d bitrate=%d gop=%d\n",
                     ch.name.c_str(), ch.type.c_str(), (int)ch.enabled,
                     w, h, fps, dev_or_mode.c_str(),
                     ch.network.server_ip.c_str(), ch.network.server_port,
                     ch.encoder.bitrate, ch.encoder.gop);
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
            GetVal(v, "server_port", ch.network.server_port);
            GetVal(v, "transport",   ch.network.transport);
            GetVal(v, "backend",     ch.network.backend);
        }

        if (item.contains("reconnect")) {
            auto& v = item["reconnect"];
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

    // rc_mode: "cbr" → 0, "vbr" → 1
    cfg.rc_mode = (ch.encoder.rc_mode == "vbr") ? 1 : 0;

    // profile: "baseline"→66, "main"→77, "high"→100
    if (ch.encoder.profile == "baseline")      cfg.profile = 66;
    else if (ch.encoder.profile == "main")     cfg.profile = 77;
    else                                       cfg.profile = 100;

    // level: 浮点 → 整数 (×10)，如 4.1 → 41
    cfg.level = (int)(ch.encoder.level * 10 + 0.5);

    // 网络
    cfg.server_ip   = ch.network.server_ip;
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

    return cfg;
}
