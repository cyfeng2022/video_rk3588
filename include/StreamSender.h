/*
 * StreamSender.h - H.264 码流网络传输类
 * 将编码后的 H.264 码流通过 TCP/UDP 发送到服务器端。
 * 采用简单帧封装协议，TCP 模式支持断线自动重连。
 *
 * 传输模式：
 *   TCP：可靠传输，保证有序到达，有重连机制（默认）
 *   UDP：低延迟传输，允许丢包，无连接状态（适合实时流）
 *
 * 帧封装协议（TCP/UDP 统一）：
 *   | magic(4B) | size(4B) | pts(8B) | keyframe(1B) | data(size B) |
 *   magic = "RKH2"
 *
 * UDP 模式说明：
 *   - 使用 connected UDP（connect 绑定目标地址，之后用 send 发送）
 *   - 应用层分片：大帧拆分为多个 < MTU 的 datagram，避免 IP 层分片
 *   - 分片协议：| magic(4B) | frame_id(4B) | frag_idx(2B) | frag_total(2B) | frag_data |
 *   - 接收端收齐所有分片后重组为完整帧
 *   - 无重连逻辑，send 失败仅记录日志
 */
#ifndef VIDEO_PIPELINE_STREAM_SENDER_H
#define VIDEO_PIPELINE_STREAM_SENDER_H

#include "IStreamSender.h"
#include "common.h"
#include <thread>
#include <atomic>
#include <string>

// Transport 枚举定义在 IStreamSender.h 中（共用）

class StreamSender : public IStreamSender {
public:
    StreamSender();
    ~StreamSender() override;

    void SetLogTag(const std::string& tag) override { log_tag_ = tag; }

    // 初始化（不立即连接）
    void Init(const std::string& server_ip, int server_port,
              Transport transport = Transport::TCP) override;

    // 启动发送线程
    bool Start(BlockingQueue<EncPacket>* in_queue) override;

    void Stop() override;

    bool WaitFinished(int timeout_ms) override;

private:
    void SendLoop();
    bool Connect();
    bool SendAll(const void* data, size_t len);
    bool SendPacket(const EncPacket& pkt);

    // 帧封装协议：
    // TCP: | magic(4B) | size(4B) | pts(8B) | keyframe(1B) | data(size B) |
    // UDP 分片: | magic(4B) | frame_id(4B) | frag_idx(2B) | frag_total(2B) | frag_data |
    //   frag_data 是原始帧数据(size+pts+keyframe+data)的一部分
    // magic = "RKH2"
    static constexpr uint32_t kMagic = 0x32484B52;  // "RKH2"

    // UDP 分片参数
    static constexpr size_t kUdpFragDataSize = 1200;    // 每片数据大小 (< MTU 1500, 含 IP/UDP headers)
    static constexpr size_t kUdpFragHeaderSize = 12;     // magic(4)+frame_id(4)+frag_idx(2)+frag_total(2)

    std::string         server_ip_;
    int                 server_port_ = 0;
    Transport           transport_   = Transport::TCP;
    int                 sock_fd_     = -1;

    std::thread         thread_;
    std::atomic<bool>   running_{false};
    std::atomic<bool>   finished_{true};   // 线程是否已退出（未启动时为 true）
    BlockingQueue<EncPacket>* in_queue_ = nullptr;

    // 性能统计
    uint64_t            stat_send_us_ = 0;
    uint64_t            stat_packets_ = 0;
    uint64_t            stat_bytes_ = 0;
    uint64_t            stat_send_fail_ = 0;  // UDP 发送失败计数
    uint32_t            frame_id_ = 0;        // UDP 分片帧序号
    std::chrono::steady_clock::time_point stat_last_;
    std::string         log_tag_ = "NET";
};

#endif // VIDEO_PIPELINE_STREAM_SENDER_H
