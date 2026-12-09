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
        double      event_rate_threshold = 0.0;    // 事件率阈值(MEv/s)；>0 时低于此值视为无数据触发重连
        uint32_t    sync_batch_time_us  = 1000;     // 同步模式事件间隔(μs)
        int         width              = 1280;
        int         height             = 720;
        int         fps                = 30;
        std::string output_format      = "bgr";    // bgr / nv12
        int         pool_size          = 4;
        size_t      event_batch        = 65536;     // 已废弃：保留仅为兼容旧配置，限流请改用 max_buffer_events
        size_t      max_buffer_events  = 500000;    // 异步模式缓冲区上限 (支持 "4M" 后缀, 超限丢弃旧事件)
        std::string render_mode        = "red_green";  // 事件渲染配色: red_green / blue_white / gray
        int         render_brightness  = 8;           // 渲染亮度增益 (1~16, 默认8)
        bool        record_enabled     = false;       // 是否录制 raw 原始数据
        std::string record_path        = "dvs_recording";  // 录制文件路径前缀（自动追加时间戳和.raw）
        std::string config_params_path = "./dvs_config_params.json";   // 相机配置参数文件路径
        std::string export_config_path = "./read_camera_config.json";  // 相机配置导出路径
        bool        enable_transform   = false;  // 启用 DVS→IR 矩阵变换（事件坐标正向映射）
        std::string calib_path;                   // 标定 JSON 路径（格式同 dvs_transform_cpp）
    } dvs;

    // 编码参数
    struct Encoder {
        int         bitrate     = 4000000;      // 目标码率 (bps)
        int         gop         = 60;           // GOP 长度（I 帧间隔）
        std::string rc_mode     = "cbr";        // 码率控制: cbr / vbr / fixqp
        std::string profile     = "high";       // H.264 Profile: baseline / main / high
        double      level       = 4.1;          // H.264 Level (3.1, 4.0, 4.1, 5.1...)
        int         qp_init     = 26;           // 初始 QP (10-51)
        bool        low_latency = true;         // 低延迟模式（无 B 帧）
    } encoder;

    // 网络参数
    struct Network {
        std::string server_ip   = "192.168.1.100";
        std::string server_ip2;              // 兼容字段：归一化后取 servers[1]
        std::vector<std::string> servers;    // 推流目标（1..N，归一化后必填）
        int         server_port  = 0;        // 0=未设置,需从顶层 network 派生
        int         port_offset  = 0;        // 端口偏移(相对 port_base + stride×device_index)
        std::string transport   = "tcp";     // 传输协议: tcp / udp
        std::string backend     = "socket";  // 发送后端: socket / gst
    } network;

    // 管线队列深度：同时决定 cap/nv12/enc 三个队列容量，以及 RGA 输出池
    // 大小（queue_cap+1 个 NV12 dma-buf）。越小越省 CMA、越早反压上游；
    // 越大越抗抖动。默认 10，CMA 紧张的板卡推荐 3~4
    int queue_cap = 10;

    // 重连/超时参数（USB 断流恢复策略，可选；缺省用各 source 内置默认值）
    //   strategy           : "auto"(默认) 源内自愈(max_reconnect 次) → 失败后退出采集线程
    //                        交由看门狗重建通道 → 仍失败才整机 reboot；
    //                        "sdk" 与 auto 等价（兼容旧配置）；
    //                        "reboot" 紧急模式：检测到断连直接系统重启
    //   select_timeout_ms : v4l2 select 超时(ms)，缩短可加速线程退出
    //   timeout_threshold  : v4l2 连续超时几次触发重连
    //   no_event_threshold : dvs 连续无事件帧数阈值，超过触发重连
    //   max_reconnect      : 源内自愈次数上限（auto 模式下建议 1，超时后交给看门狗）；strategy="reboot" 时不生效
    //   reconnect_delay_s  : 重连基础延迟(s)，实际 = base + 已重试次数；strategy="reboot" 时不生效
    struct Reconnect {
        std::string strategy           = "auto";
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

    // 顶层默认网络配置（channel.network 未显式设置的字段会从这里继承）
    // 多设备部署：channel.server_port 未设置(=0)时,按 device_id 派生端口
    //   派生公式: port = port_base + port_stride × (device_index - 1) + port_offset
    //   device_index 从 heartbeat.device_id 提取数字 (SN0001→1, SN0002→2)
    struct NetworkConfig {
        std::string server_ip;                 // 默认服务器 IP（空=不继承）
        std::string server_ip2;                // 兼容字段：归一化后取 servers[1]
        std::vector<std::string> servers;      // 顶层默认目标列表（1..N）
        int         port_base    = 0;          // 端口基址(0=不派生)
        int         port_stride  = 2;          // 每台设备占用的端口数
        std::string transport;                 // 默认传输协议（空=不继承）
        std::string backend;                   // 默认发送后端（空=不继承）
    } network;

    // 设备心跳：定时向各通道所有推流目标（servers）的独立端口发 UDP 包，告知设备在线
    struct Heartbeat {
        int           interval_seconds = 5;     // 心跳发送间隔(秒)
        int           port             = 9090;  // 心跳独立端口(0=禁用心跳)
        std::string   device_id        = "SN0001"; // 设备序列号，服务器据此识别设备
    } heartbeat;

    // 远程指令：监听 UDP 端口接收服务器指令（如 reboot），与心跳对称（心跳=发，指令=收）
    // 指令格式: cmd:device_id[:token]，例: "reboot:SN0001" / "reboot:ALL"
    struct RemoteCommand {
        bool        enabled = false;    // 是否启用远程指令（默认关闭）
        int         port    = 9091;     // 指令监听端口（独立于心跳端口）
        std::string token;              // 可选明文口令，非空时指令必须携带匹配
    } remote_command;

    // 维保重启：整机 reboot，用于回收 CMA（进程重启无法归还内核 CMA）
    // 触发条件 = 处于每日维护窗口 且 CMA 可用连续低于阈值达 persist 秒（两者同时满足）
    struct MaintenanceReboot {
        bool enabled            = false; // 总开关（默认关闭，需 config.json 显式开启）
        int  cma_threshold_mb   = 5;     // CMA 可用低于此值判定为耗尽
        int  cma_persist_sec    = 60;    // 连续低于阈值多久后触发（采样周期 3s）
        int  window_start_hour  = 2;     // 维护窗口起始小时（含）
        int  window_end_hour    = 3;     // 维护窗口结束小时（不含）
    } maintenance_reboot;

    // 检测门控：DVS 帧先做目标检测，有目标才推两路流
    struct Detection {
        bool        enabled              = false;   // 是否启用检测门控(false=退化为持续推流)
        std::string mode                 = "rknn";  // 识别方式: "rknn"(NPU推理) / "event_count"(事件量阈值)
        // rknn 模式参数
        std::string model_path           = "";      // RKNN 模型路径(.rknn)
        float       confidence_threshold = 0.5f;   // 检测置信度阈值
        // event_count 模式参数(事件率阈值,单位: events/sec)
        uint32_t    event_count_threshold = 500000; // SDK 事件率超过此值判定有目标
        // 滞回参数(两种模式共用,基于时间持续判断,避免帧率波动影响)
        int         target_persist_sec   = 3;       // 持续有目标 N 秒→开启推流
        int         no_target_persist_sec= 30;      // 持续无目标 N 秒→关闭推流
    } detection;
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
    void ParseRemoteCommand(const nlohmann::json& j);
    void ParseMaintenanceReboot(const nlohmann::json& j);
    void ParseDetection(const nlohmann::json& j);
    void ParseNetwork(const nlohmann::json& j);
    // 端口派生：channel.server_port==0 时按 device_id 从顶层 network 派生
    void DerivePorts();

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
