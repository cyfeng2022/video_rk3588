/*
 * IStreamSender.h - 码流发送抽象接口
 *
 * 统一不同发送后端（自研 socket / GStreamer 等）的公开接口，
 * 使 Pipeline 可按配置无差别地替换发送实现。
 *
 * 接口方法语义与 StreamSender 一致：
 *   SetLogTag : 设置日志标识
 *   Init      : 初始化（不立即连接）
 *   Start     : 启动发送线程，从 in_queue 取包发送
 *   Stop      : 停止发送线程（处理 EOS 后退出）
 *   WaitFinished : 等待线程处理完 EOS 自然退出（优雅停机，不强制翻转 running）
 */
#ifndef VIDEO_PIPELINE_ISTREAM_SENDER_H
#define VIDEO_PIPELINE_ISTREAM_SENDER_H

#include "common.h"
#include <string>
#include <vector>

// 网络传输协议（定义在此处，被 StreamSender / GstSender / Pipeline 共用）
enum class Transport {
    TCP,    // TCP（可靠传输，默认）
    UDP,    // UDP（低延迟，允许丢包）
};

class IStreamSender {
public:
    virtual ~IStreamSender() = default;

    virtual void SetLogTag(const std::string& tag) = 0;
    virtual void Init(const std::string& server_ip, int server_port,
                      Transport transport = Transport::TCP) = 0;
    // 可选：多目的地推流（1..N）。默认实现忽略；
    // 支持的后端（GstSender）会把同一份码流镜像到列表中的每个地址。
    virtual void SetServers(const std::vector<std::string>& /*ips*/, int /*port*/) {}
    virtual bool Start(BlockingQueue<EncPacket>* in_queue) = 0;
    virtual void Stop() = 0;

    // 等待发送线程处理完 EOS 后自然退出（用于优雅停机）。
    // 返回 false 表示超时或后端不支持，调用方应继续 Stop() 强制中断。
    virtual bool WaitFinished(int /*timeout_ms*/) { return false; }
};

#endif // VIDEO_PIPELINE_ISTREAM_SENDER_H
