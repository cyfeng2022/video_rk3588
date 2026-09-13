/*
 * SourceFactory.h - 数据源工厂（注册机制）
 *
 * 解耦数据源创建逻辑：新增数据源类型只需注册一个 Creator，
 * 无需修改 Application / Pipeline 的 if-else 分支。
 *
 * 注册：在源文件作用域声明一个静态 SourceRegistrar 即可完成注册
 *   static SourceRegistrar g_reg("v4l2", &CreateV4l2Source);
 * 创建：
 *   auto src = SourceFactory::Instance().Create(ch.type, ch);
 *
 * type 字符串与 config.json channels[].type 对应（如 "v4l2"/"dvs"）。
 */
#ifndef VIDEO_PIPELINE_SOURCE_FACTORY_H
#define VIDEO_PIPELINE_SOURCE_FACTORY_H

#include "ConfigLoader.h"   // ChannelConfig
#include "IVideoSource.h"
#include <functional>
#include <string>
#include <unordered_map>

class SourceFactory {
public:
    using Creator = std::function<std::unique_ptr<IVideoSource>(const ChannelConfig&)>;

    // 单例（首次调用时构造，C++11 局部静态线程安全）
    static SourceFactory& Instance();

    // 注册数据源创建器（type 如 "v4l2"/"dvs"）
    // 在静态初始化阶段调用（通过 SourceRegistrar），运行期不应再注册
    void Register(const std::string& type, Creator creator);

    // 创建数据源；未知类型返回 nullptr
    std::unique_ptr<IVideoSource> Create(const std::string& type,
                                         const ChannelConfig& ch) const;

    // 是否已注册该类型
    bool HasType(const std::string& type) const;

private:
    SourceFactory() = default;
    std::unordered_map<std::string, Creator> registry_;
};

// RAII 注册器：在文件作用域声明静态实例即触发注册
// 利用静态初始化在 main() 前完成注册，运行期只读
class SourceRegistrar {
public:
    SourceRegistrar(const std::string& type, SourceFactory::Creator creator);
};

#endif // VIDEO_PIPELINE_SOURCE_FACTORY_H
