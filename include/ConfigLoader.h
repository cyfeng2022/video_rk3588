/*
 * ConfigLoader.h - 统一配置加载器
 *
 * 从 config.json 加载日志配置和多路通道配置。
 * 支持同时配置多个数据源通道（如 USB 摄像头 + DVS 事件相机），
 * 每路通道独立配置采集参数、编码参数和网络目标。
 *
 * config.json 结构：
 * {
 *     "log":      { ... },
 *     "channels": [
 *         { "name": "usb", "type": "v4l2",  "v4l2": {...}, "encoder": {...}, "network": {...} },
 *         { "name": "dvs", "type": "dvs",   "dvs": {...},   "encoder": {...}, "network": {...} }
 *     ]
 * }
 */
#ifndef VIDEO_PIPELINE_CONFIG_LOADER_H
#define VIDEO_PIPELINE_CONFIG_LOADER_H

#include "Logger.h"
#include "common.h"
#include "WatchdogManager.h"
#include <string>
#include <nlohmann/json.hpp>
#include <vector>
#include <cstdint>

// ===== 单路通道配置 =====
struct ChannelConfig {
    std::string name;           // 通道名称（用于日志标识）
    bool        enabled = true; // 通道是否启用（config.json 运行时控制）
    std::string type;           // "v4l2" 或 "dvs"

    // V4L2 参数（type="v4l2" 时生效）
    struct V4l2 {
        std::string device  = "/dev/video0";
        int         width   = 1920;
        int         height  = 1080;
        int         fps     = 30;
        std::string format  = "yuyv";       // yuyv / bgr / rgb
    } v4l2;

    // DVS 参数（type="dvs" 时生效）
    struct Dvs {
        bool        mock               = false;     // 模拟模式（不使用真实 SDK）
        int         mock_events_per_sec= 9000000;   // 模拟事件率（events/s）
        std::string mode               = "async";  // async / sync
        std::string serial;                        // 相机序列号（空=第一个，SDK 内部匹配用）
        std::string vid;                           // USB Vendor ID（16进制字符串如 "046d"，用于 USB 断流重置定位）
        std::string pid;                           // USB Product ID（16进制字符串如 "0825"，用于 USB 断流重置定位）
        uint32_t    sync_batch_time_us  = 1000;     // 同步模式事件间隔(μs)
        int         width              = 1280;
        int         height             = 720;
        int         fps                = 30;
        std::string output_format      = "bgr";    // bgr / nv12
        int         pool_size          = 4;
        size_t      event_batch        = 65536;     // 单次轮询最大事件数 (支持 "512K"/"4M" 后缀)
        size_t      max_buffer_events  = 500000;    // 异步模式缓冲区上限 (支持 "4M" 后缀, 超限丢弃旧事件)
        std::string render_mode        = "red_green";  // 事件渲染配色: red_green / blue_white / gray
        int         render_brightness  = 8;           // 渲染亮度增益 (1~16, 默认8)
        bool        record_enabled     = false;       // 是否录制 raw 原始数据
        std::string record_path        = "dvs_recording";  // 录制文件路径前缀（自动追加时间戳和.raw）
        std::string config_params_path = "./dvs_config_params.json";   // 相机配置参数文件路径
        std::string export_config_path = "./read_camera_config.json";  // 相机配置导出路径
    } dvs;

    // 编码参数
    struct Encoder {
        int         bitrate     = 4000000;      // 目标码率 (bps)
        int         gop         = 60;           // GOP 长度（I 帧间隔）
        std::string rc_mode     = "cbr";        // 码率控制: cbr / vbr
        std::string profile     = "high";       // H.264 Profile: baseline / main / high
        double      level       = 4.1;          // H.264 Level (3.1, 4.0, 4.1, 5.1...)
        int         qp_init     = 26;           // 初始 QP (10-51)
        bool        low_latency = true;         // 低延迟模式（无 B 帧）
    } encoder;

    // 网络参数
    struct Network {
        std::string server_ip   = "192.168.1.100";
        int         server_port  = 8080;
        std::string transport   = "tcp";     // 传输协议: tcp / udp
        std::string backend     = "socket";  // 发送后端: socket / gst
    } network;

    // 重连/超时参数（USB 断流恢复策略，可选；缺省用各 source 内置默认值）
    //   select_timeout_ms : v4l2 select 超时(ms)，缩短可加速线程退出
    //   timeout_threshold  : v4l2 连续超时几次触发重连
    //   no_event_threshold : dvs 连续无事件帧数阈值，超过触发 SDK 重连
    //   max_reconnect      : 最大重连次数（超过则退出线程，交由 watchdog）
    //   reconnect_delay_s  : 重连基础延迟(s)，实际 = base + 已重试次数
    struct Reconnect {
        int select_timeout_ms  = 200;
        int timeout_threshold  = 15;
        int no_event_threshold = 150;
        int max_reconnect      = 5;
        int reconnect_delay_s  = 2;
    } reconnect;
};

// ===== 应用全局配置 =====
struct AppConfig {
    LogConfig                       log;
    std::vector<ChannelConfig>      channels;
    WatchdogConfig                  watchdog;

    // 设备心跳：定时向各通道 server_ip 的独立端口发 UDP 包，告知服务器设备在线
    struct Heartbeat {
        int           interval_seconds = 5;     // 心跳发送间隔(秒)
        int           port             = 9090;  // 心跳独立端口(0=禁用心跳)
        std::string   device_id        = "SN0001"; // 设备序列号，服务器据此识别设备
    } heartbeat;
};

// ===== 配置加载器 =====
class ConfigLoader {
public:
    bool Load(const std::string& path);

    const AppConfig& Get() const { return config_; }
    AppConfig&       Get()       { return config_; }

private:
    AppConfig config_;

    void ParseLog(const nlohmann::json& j);
    void ParseChannels(const nlohmann::json& j);
    void ParseWatchdog(const nlohmann::json& j);
    void ParseHeartbeat(const nlohmann::json& j);

    // 必填字段校验：返回 false 表示校验失败，err 描述具体问题
    bool Validate(std::string& err) const;
    // 启动摘要日志：打印关键配置供排错
    void PrintSummary() const;
};

// ===== 辅助函数 =====

// 格式字符串转 PixelFmt 枚举
PixelFmt ParseFormat(const std::string& fmt);

// 从 ChannelConfig 构建 PipelineConfig
struct PipelineConfig;
PipelineConfig BuildPipelineConfig(const ChannelConfig& ch);

#endif // VIDEO_PIPELINE_CONFIG_LOADER_H
