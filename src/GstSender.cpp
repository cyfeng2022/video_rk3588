/*
 * GstSender.cpp - 基于 GStreamer 的 H.264 RTP/UDP 推流实现
 *
 * Pipeline: appsrc(block, byte-stream) ! h264parse(config-interval=-1) !
 *           rtph264pay(pt=96) ! udpsink(host, port, sync=false)
 *
 * 设计要点：
 *   - appsrc block=true：编码队列积压时阻塞 push，自然背压，不丢帧
 *     停止时依赖 EOS 从编码器经队列流到此线程，break 后发 end_of_stream
 *   - caps: video/x-h264, stream-format=byte-stream, alignment=au
 *     MPP 编码器输出即 byte-stream AU，直接喂入无需转换
 *   - h264parse config-interval=-1：关键帧前插入 SPS/PPS，便于任意时刻接入解码
 *   - rtph264pay pt=96：RTP 打包，接收端可直接 ffplay/VLC 拉流
 *   - pts 单位换算：EncPacket.pts 为微秒，GstBuffer pts 为纳秒
 */
#include "GstSender.h"
#include "Logger.h"

#include <chrono>
#include <cstring>
#include <cstdio>

#ifdef HAVE_GSTREAMER
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsrc.h>

// GStreamer 总线消息回调：转发错误/警告到日志
static void GstBusToLog(GstBus* bus, GstMessage* msg, gpointer data) {
    (void)bus; (void)data;
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
        GError* err = nullptr; gchar* dbg = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        LOG_ERROR("[GST] bus error: {} ({})",
                  err ? err->message : "?", dbg ? dbg : "?");
        if (err) g_error_free(err);
        if (dbg) g_free(dbg);
        break;
    }
    case GST_MESSAGE_WARNING: {
        GError* err = nullptr; gchar* dbg = nullptr;
        gst_message_parse_warning(msg, &err, &dbg);
        LOG_WARN("[GST] bus warn: {} ({})",
                 err ? err->message : "?", dbg ? dbg : "?");
        if (err) g_error_free(err);
        if (dbg) g_free(dbg);
        break;
    }
    default:
        break;
    }
}
#endif // HAVE_GSTREAMER

GstSender::GstSender() {
#ifdef HAVE_GSTREAMER
    static std::once_flag once;
    std::call_once(once, [] { gst_init(nullptr, nullptr); });
#endif
}

GstSender::~GstSender() { Stop(); }

void GstSender::Init(const std::string& server_ip, int server_port,
                     Transport transport) {
    server_ip_   = server_ip;
    server_port_ = server_port;
    transport_   = transport;
}

bool GstSender::Start(BlockingQueue<EncPacket>* in_queue) {
    in_queue_ = in_queue;
    running_ = true;
    thread_  = std::thread(&GstSender::PushLoop, this);
    return true;
}

void GstSender::Stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();

#ifdef HAVE_GSTREAMER
    if (appsrc_ && pipeline_) {
        auto* src = GST_APP_SRC(appsrc_);
        // 通知 appsrc 结束，触发 EOS 向下游传播
        gst_app_src_end_of_stream(src);
    }
    if (pipeline_) {
        gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_NULL);
        gst_object_unref(GST_OBJECT(pipeline_));
        pipeline_ = nullptr;
        appsrc_   = nullptr;
    }
#endif
}

#ifdef HAVE_GSTREAMER
void GstSender::PushLoop() {
    // 1. 构建 pipeline
    //    appsrc block=true 满了阻塞背压；sync=false 降低 udpsink 延迟
    char launch[512];
    std::snprintf(launch, sizeof(launch),
        "appsrc name=src block=true is-live=true do-timestamp=true "
        "format=time "
        "! h264parse config-interval=-1 "
        "! rtph264pay pt=96 name=pay "
        "! udpsink host=%s port=%d sync=false async=false",
        server_ip_.c_str(), server_port_);

    GError* err = nullptr;
    GstElement* pipe = gst_parse_launch(launch, &err);
    if (!pipe) {
        LOG_ERROR("[{}] gst_parse_launch failed: {} ({})", log_tag_,
                  err ? err->message : "?", server_ip_);
        if (err) g_error_free(err);
        running_ = false;
        return;
    }

    GstElement* src = gst_bin_get_by_name(GST_BIN(pipe), "src");
    if (!src) {
        LOG_ERROR("[{}] appsrc not found in pipeline", log_tag_);
        gst_object_unref(pipe);
        running_ = false;
        return;
    }

    // 2. 设置 appsrc caps：byte-stream / AU 对齐
    GstCaps* caps = gst_caps_new_empty_simple("video/x-h264");
    GstStructure* st = gst_caps_get_structure(caps, 0);
    gst_structure_set(st,
        "stream-format", G_TYPE_STRING, "byte-stream",
        "alignment",     G_TYPE_STRING, "au",
        nullptr);
    g_object_set(G_OBJECT(src), "caps", caps, nullptr);
    gst_caps_unref(caps);

    // 3. 总线监控
    GstBus* bus = gst_element_get_bus(pipe);
    gst_bus_add_signal_watch(bus);
    g_signal_connect(bus, "message", G_CALLBACK(GstBusToLog), this);
    gst_object_unref(bus);

    pipeline_ = pipe;
    appsrc_   = src;

    GstStateChangeReturn ret = gst_element_set_state(pipe, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        LOG_ERROR("[{}] pipeline failed to go PLAYING", log_tag_);
        running_ = false;
        gst_object_unref(src);
        gst_object_unref(pipe);
        pipeline_ = nullptr; appsrc_ = nullptr;
        return;
    }

    // 4. 推送循环：从编码队列取包喂 appsrc
    uint64_t stat_pkts = 0, stat_bytes = 0;
    auto stat_last = std::chrono::steady_clock::now();

    while (running_) {
        EncPacket pkt;
        if (!in_queue_->Pop(pkt, 500)) {
            continue;   // 超时，重新检查 running_
        }
        if (pkt.eos) break;

        if (!pkt.data || pkt.size == 0) continue;

        // 构造 GstBuffer（拷贝；码流较小，拷贝开销可接受）
        GstBuffer* buf = gst_buffer_new_allocate(nullptr, pkt.size, nullptr);
        if (!buf) {
            LOG_WARN("[{}] gst_buffer_new_allocate failed, drop", log_tag_);
            continue;
        }
        gst_buffer_fill(buf, 0, pkt.data.get(), pkt.size);
        // pts: 微秒 → 纳秒
        GST_BUFFER_PTS(buf)     = pkt.pts * 1000;
        GST_BUFFER_DTS(buf)     = pkt.pts * 1000;
        GST_BUFFER_DURATION(buf)= 0;

        GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(src), buf);
        if (fr != GST_FLOW_OK) {
            // buf 已被 push 接管或失败释放，无需再 unref
            LOG_WARN("[{}] appsrc push ret={}", log_tag_, (int)fr);
            continue;
        }
        stat_pkts++;
        stat_bytes += pkt.size;

        // 每3秒输出吞吐统计
        auto now = std::chrono::steady_clock::now();
        if (now - stat_last >= std::chrono::seconds(3)) {
            LOG_INFO("[{}] GST stats: {} pkts, {} KB/s -> {}:{}",
                     log_tag_, stat_pkts, stat_bytes / 1024.0,
                     server_ip_, server_port_);
            stat_pkts = 0; stat_bytes = 0; stat_last = now;
        }
    }

    // 5. 发送 EOS 并释放
    gst_app_src_end_of_stream(GST_APP_SRC(src));
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(pipe);
    pipeline_ = nullptr;
    appsrc_   = nullptr;
}
#else
// ===== 未启用 GStreamer 时的 stub：保证可编译，运行时降级提示 =====
void GstSender::PushLoop() {
    LOG_ERROR("[{}] GStreamer backend not compiled (HAVE_GSTREAMER off), "
              "fallback to socket backend in config", log_tag_);
    running_ = false;
}
#endif // HAVE_GSTREAMER
