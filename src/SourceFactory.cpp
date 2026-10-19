/*
 * SourceFactory.cpp - 数据源工厂实现
 *
 * 内置注册 V4L2 数据源；DVS 数据源由 Application 注册
 * （依赖厂商 SDK 适配层 DummyDvsSdk / DvsenseSdkAdapter，与 Application 编译开关绑定）。
 */
#include "SourceFactory.h"
#include "VideoCapture.h"
#include "Logger.h"

SourceFactory& SourceFactory::Instance() {
    static SourceFactory inst;
    return inst;
}

void SourceFactory::Register(const std::string& type, Creator creator) {
    registry_[type] = std::move(creator);
}

std::unique_ptr<IVideoSource> SourceFactory::Create(const std::string& type,
                                                    const ChannelConfig& ch) const {
    auto it = registry_.find(type);
    if (it == registry_.end()) {
        LOG_ERROR("unknown source type '{}', not registered in SourceFactory "
                  "(add via SourceRegistrar)", type);
        return nullptr;
    }
    return it->second(ch);
}

bool SourceFactory::HasType(const std::string& type) const {
    return registry_.find(type) != registry_.end();
}

SourceRegistrar::SourceRegistrar(const std::string& type, SourceFactory::Creator creator) {
    SourceFactory::Instance().Register(type, std::move(creator));
}

// ===== V4L2 数据源创建器 =====
// 从 ChannelConfig 构建 VideoCapture 并配置采集参数
// （日志标识由 Pipeline::Prepare 统一设置，此处仅配置采集参数）
static std::unique_ptr<IVideoSource> CreateV4l2Source(const ChannelConfig& ch) {
    auto cap = std::make_unique<VideoCapture>();
    cap->SetConfig(ch.v4l2.device, ch.v4l2.width, ch.v4l2.height,
                   ParseFormat(ch.v4l2.format), ch.v4l2.fps);
    cap->SetReconnectParams(ch.reconnect.strategy,
                            ch.reconnect.select_timeout_ms,
                            ch.reconnect.timeout_threshold,
                            ch.reconnect.max_reconnect,
                            ch.reconnect.reconnect_delay_s);
    return cap;
}

// 静态注册：程序启动时（main 前）自动将 V4L2 创建器注册到工厂
static SourceRegistrar g_reg_v4l2("v4l2", &CreateV4l2Source);
