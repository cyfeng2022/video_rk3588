/*
 * StreamSender.cpp - H.264 码流网络传输实现
 */
#include "StreamSender.h"
#include "Logger.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <vector>

StreamSender::StreamSender() {}

StreamSender::~StreamSender() {
    Stop();
    if (sock_fd_ >= 0) ::close(sock_fd_);
}

void StreamSender::Init(const std::string& server_ip, int server_port,
                        Transport transport) {
    server_ip_   = server_ip;
    server_port_ = server_port;
    transport_   = transport;
}

bool StreamSender::Connect() {
    if (sock_fd_ >= 0) ::close(sock_fd_);

    // 根据传输模式创建 socket
    int sock_type = (transport_ == Transport::UDP) ? SOCK_DGRAM : SOCK_STREAM;
    sock_fd_ = ::socket(AF_INET, sock_type, 0);
    if (sock_fd_ < 0) {
        LOG_ERROR("socket failed: {}", strerror(errno));
        return false;
    }

    // TCP 模式：设置 TCP_NODELAY 降低延迟
    if (transport_ == Transport::TCP) {
        int flag = 1;
        ::setsockopt(sock_fd_, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
    }

    // 设置发送缓冲区（UDP 分片发送需要大缓冲区）
    int sndbuf = 16 * 1024 * 1024;  // 16MB
    ::setsockopt(sock_fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    // 设置接收缓冲区（用于 TCP 模式的回退路径）
    int rcvbuf = 16 * 1024 * 1024;  // 16MB
    ::setsockopt(sock_fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(server_port_);
    if (::inet_pton(AF_INET, server_ip_.c_str(), &addr.sin_addr) <= 0) {
        LOG_ERROR("invalid server ip: {}", server_ip_);
        ::close(sock_fd_);
        sock_fd_ = -1;
        return false;
    }

    // TCP 和 UDP 都调用 connect：
    //   TCP：建立连接（三次握手），失败表示服务器不可达
    //   UDP：绑定目标地址（connected UDP），不发起握手，后续可用 send() 发送
    if (::connect(sock_fd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        LOG_ERROR("connect {}:{} failed: {}",
                  server_ip_, server_port_, strerror(errno));
        ::close(sock_fd_);
        sock_fd_ = -1;
        return false;
    }

    LOG_INFO("connected to server {}:{} ({})",
             server_ip_, server_port_,
             transport_ == Transport::UDP ? "UDP" : "TCP");
    return true;
}

bool StreamSender::SendAll(const void* data, size_t len) {
    // TCP 模式：循环 send 直到全部发送（流式传输可能部分发送）
    const uint8_t* p = (const uint8_t*)data;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(sock_fd_, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += n;
    }
    return true;
}

bool StreamSender::SendPacket(const EncPacket& pkt) {
    // 帧封装：magic(4) + size(4) + pts(8) + keyframe(1) + data
    // 统一使用大端序（网络字节序），确保跨平台兼容
    uint32_t magic = htobe32(kMagic);
    uint32_t size  = htobe32((uint32_t)pkt.size);
    uint64_t pts   = htobe64(pkt.pts);
    uint8_t  key   = pkt.keyframe ? 1 : 0;

    if (transport_ == Transport::UDP) {
        // UDP 应用层分片：将大帧拆分为多个 < MTU 的 datagram
        // 避免 IP 层分片（IP 分片任一片丢失则整个 datagram 丢弃）
        // 优化：使用 sendmsg scatter-gather 避免每片的中间缓冲区分配和 memcpy
        
        // 1. 拼接原始帧数据：size(4) + pts(8) + keyframe(1) + data
        size_t frame_header = 13;
        size_t frame_total = frame_header + pkt.size;
        
        // 栈上分配帧头（13 bytes），与 pkt.data 指针共同构成完整帧
        uint8_t frame_hdr[13];
        std::memcpy(frame_hdr + 0, &size, 4);
        std::memcpy(frame_hdr + 4, &pts, 8);
        frame_hdr[12] = key;

        // 2. 计算分片数
        size_t frag_total = (frame_total + kUdpFragDataSize - 1) / kUdpFragDataSize;
        if (frag_total > 65535) {
            LOG_ERROR("frame too large for UDP: {} bytes", frame_total);
            return false;
        }
        
        // 3. 分片发送（sendmsg scatter-gather）
        // 每片：[12B 分片头] + [1200B 帧数据切片]
        // 用 iovec 将两块数据在一次 syscall 中发送，避免中间缓冲区拷贝
        uint32_t fid = htobe32(frame_id_++);
        uint8_t frag_hdr[12];  // 栈上分配分片头
        
        for (size_t i = 0; i < frag_total; ++i) {
            size_t offset = i * kUdpFragDataSize;
            size_t frag_size = std::min(kUdpFragDataSize, frame_total - offset);
            
            // 构建分片头
            std::memcpy(frag_hdr + 0, &magic, 4);
            std::memcpy(frag_hdr + 4, &fid, 4);
            uint16_t frag_idx = htobe16((uint16_t)i);
            uint16_t ftotal   = htobe16((uint16_t)frag_total);
            std::memcpy(frag_hdr + 8,  &frag_idx, 2);
            std::memcpy(frag_hdr + 10, &ftotal,   2);
            
            // 构建帧数据切片的 iovec
            // 帧数据跨两个区域：frame_hdr (0~frame_header-1) 和 pkt.data (frame_header~frame_total-1)
            struct iovec data_iov[2];
            int data_iov_count = 0;
            
            if (offset < frame_header) {
                // 分片从 frame_hdr 开始
                data_iov[data_iov_count].iov_base = frame_hdr + offset;
                data_iov[data_iov_count].iov_len = frame_header - offset;
                data_iov_count++;
                
                size_t remaining = frag_size - (frame_header - offset);
                if (remaining > 0) {
                    // 分片还覆盖 pkt.data
                    data_iov[data_iov_count].iov_base = pkt.data.get() ? 
                        (uint8_t*)pkt.data.get() : nullptr;
                    data_iov[data_iov_count].iov_len = remaining;
                    data_iov_count++;
                }
            } else {
                // 分片完全在 pkt.data 区域
                data_iov[data_iov_count].iov_base = pkt.data.get() ? 
                    (uint8_t*)pkt.data.get() + (offset - frame_header) : nullptr;
                data_iov[data_iov_count].iov_len = frag_size;
                data_iov_count++;
            }
            
            // 合并分片头 + 帧数据的 iovec
            struct iovec combined_iov[3];
            combined_iov[0].iov_base = frag_hdr;
            combined_iov[0].iov_len = 12;
            int total_iov = 1;
            for (int j = 0; j < data_iov_count; j++) {
                combined_iov[total_iov++] = data_iov[j];
            }
            
            struct msghdr msg;
            std::memset(&msg, 0, sizeof(msg));
            msg.msg_iov = combined_iov;
            msg.msg_iovlen = total_iov;
            
            ssize_t n = ::sendmsg(sock_fd_, &msg, MSG_NOSIGNAL);
            if (n != (ssize_t)(12 + frag_size)) {
                return false;
            }
            
            // 分片间小延迟，避免突发丢包
            if (i + 1 < frag_total) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
        return true;
    }

    // TCP 模式：流式传输，分多次 send 拼接（接收端按 magic 同步）
    if (!SendAll(&magic, 4))  return false;
    if (!SendAll(&size, 4))   return false;
    if (!SendAll(&pts, 8))    return false;
    if (!SendAll(&key, 1))    return false;
    if (pkt.size > 0 && pkt.data) {
        if (!SendAll(pkt.data.get(), pkt.size)) return false;
    }
    return true;
}

bool StreamSender::Start(BlockingQueue<EncPacket>* in_queue) {
    in_queue_ = in_queue;
    finished_ = false;
    running_ = true;
    try {
        thread_ = std::thread(&StreamSender::SendLoop, this);
    } catch (const std::exception& e) {
        running_ = false;
        finished_ = true;
        LOG_ERROR("[{}] failed to start sender thread: {}", log_tag_, e.what());
        return false;
    }
    return true;
}

void StreamSender::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    finished_ = true;
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
}

bool StreamSender::WaitFinished(int timeout_ms) {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (!finished_.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

void StreamSender::SendLoop() {
    stat_last_ = std::chrono::steady_clock::now();

    while (running_) {
        // 连接服务器（带重连）
        // TCP：连接失败会重试
        // UDP：connect 仅绑定目标地址，几乎不会失败；失败也会重试
        if (sock_fd_ < 0) {
            if (!Connect()) {
                for (int i = 0; i < 10 && running_; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
        }

        EncPacket pkt;
        if (!in_queue_->Pop(pkt, 500)) {
            continue;  // 超时，重新检查 running_
        }
        if (pkt.eos) break;

        // 发送
        auto send_t0 = std::chrono::steady_clock::now();
        bool ok = SendPacket(pkt);
        auto send_t1 = std::chrono::steady_clock::now();

        if (!ok) {
            if (transport_ == Transport::TCP) {
                // TCP：连接已断开，关闭 socket 触发重连
                LOG_ERROR("send failed, will reconnect");
                ::close(sock_fd_);
                sock_fd_ = -1;
                // 重新入队，下次重连后重发
                in_queue_->Push(std::move(pkt), 100);
            } else {
                // UDP：无连接状态，send 失败通常是临时错误（如缓冲区满）
                // 不重连，仅记录日志，丢弃该帧（实时流优先，旧帧无重发价值）
                stat_send_fail_++;
                if (stat_send_fail_ == 1 || stat_send_fail_ % 100 == 0) {
                    LOG_WARN("UDP send failed (count={}), errno={}",
                             stat_send_fail_, strerror(errno));
                }
            }
        } else {
            stat_send_us_ += std::chrono::duration_cast<std::chrono::microseconds>(send_t1 - send_t0).count();
            stat_packets_++;
            stat_bytes_ += pkt.size + 17;  // data + header(4+4+8+1)
        }

        // 每3秒输出耗时统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last_ >= std::chrono::seconds(3)) {
            // 统计窗口为 3s：KB/3s 才是原始量，Mbps 为折算码率
            double elapsed_s = std::chrono::duration<double>(now - stat_last_).count();
            if (elapsed_s <= 0.0) elapsed_s = 3.0;
            double throughput = stat_bytes_ / 1024.0;                 // KB/3s
            double mbps = stat_bytes_ * 8.0 / elapsed_s / 1000000.0;  // Mbps
            LOG_INFO("[{}] NET stats: {} pkts, send={}ms, {} KB/3s ({:.2f} Mbps){}",
                     log_tag_, stat_packets_,
                     stat_send_us_ / 1000.0,
                     throughput, mbps,
                     transport_ == Transport::UDP ? " [UDP]" : "");
            stat_send_us_ = 0;
            stat_packets_ = 0;
            stat_bytes_ = 0;
            stat_send_fail_ = 0;
            stat_last_ = now;
        }
    }
    finished_.store(true);
}
