/*
 * GstSender.h - 基于 GStreamer 的 H.264 码流发送类
 *
 * 复用现有 MPP 编码器输出的 H.264 (byte-stream, AU 对齐) 码流，
 * 通过 GStreamer pipeline 推送为标准 RTP/UDP 流：
 *
 *   单目标:   appsrc ! h264parse ! rtph264pay ! udpsink host=IP port=PORT
 *   多目标:   appsrc ! h264parse ! rtph264pay ! tee name=t
 *               t. ! queue ! udpsink host=IP1 port=PORT
 *               t. ! queue ! udpsink host=IP2 port=PORT
 *               t. ! queue ! udpsink host=IP3 port=PORT
 *
 *   多目标只复用已打包的 RTP 包，不做二次编码/打包；servers 为空时行为与单目标一致。
 *
 * 接收端可用标准播放器直接拉流，无需自研接收端：
 *   ffplay -fflags nobuffer -flags low_latency -i udp://0.0.0.0:PORT
 *   gst-launch-1.0 udpsrc port=PORT ! application/x-rtp,... ! rtph264depay ! decodebin ! ...
 *   VLC: udp://@:PORT
 *
 * 编译开关：
 *   -DHAVE_GSTREAMER 时启用真实实现（CMake 自动检测）
 *   未启用时为 stub，Init/Start 返回失败，便于在无 GStreamer 环境仍可编译
 *
 * 说明：本后端只支持 UDP（RTP/UDP）。transport 配置为 TCP 时退化为 UDP，
 *       因为 GStreamer 标准 RTP 推流默认走 UDP；TCP 模式请使用 socket 后端。
 */
#ifndef VIDEO_PIPELINE_GST_SENDER_H
#define VIDEO_PIPELINE_GST_SENDER_H

#include "IStreamSender.h"
#include <thread>
#include <atomic>
#include <string>
#include <vector>

class GstSender : public IStreamSender {
public:
    GstSender();
    ~GstSender() override;

    void SetLogTag(const std::string& tag) override { log_tag_ = tag; }
    void Init(const std::string& server_ip, int server_port,
              Transport transport = Transport::UDP) override;
    void SetServers(const std::vector<std::string>& ips, int port) override;
    bool Start(BlockingQueue<EncPacket>* in_queue) override;
    void Stop() override;

    bool WaitFinished(int timeout_ms) override;

private:
    void PushLoop();   // 推送线程：从队列取包 → appsrc push

    std::string         server_ip_;               // 主地址（servers 为空时的兜底）
    std::vector<std::string> servers_;            // 全部推流目标（1..N）
    int                 server_port_   = 0;
    Transport           transport_   = Transport::UDP;

    std::thread         thread_;
    std::atomic<bool>   running_{false};
    std::atomic<bool>   finished_{true};   // 线程是否已退出（未启动时为 true）
    BlockingQueue<EncPacket>* in_queue_ = nullptr;

    // GStreamer 句柄（实现内部使用，void* 屏蔽头文件依赖）
    void*               pipeline_  = nullptr;
    void*               appsrc_    = nullptr;

    std::string         log_tag_ = "GST";
};

#endif // VIDEO_PIPELINE_GST_SENDER_H
