#include "Logger.h"
#include <algorithm>
#include <atomic>
#include "spdlog/spdlog.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/rotating_file_sink.h"
#include "spdlog/async.h"

std::atomic<bool> Logger::initialized_{false};
spdlog::sink_ptr Logger::file_sink_;

bool Logger::init(const LogConfig& config) {
    if (initialized_.exchange(true)) {
        return true;
    }

    std::vector<spdlog::sink_ptr> sinks;

    if (config.enable_console) {
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        console_sink->set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        sinks.push_back(console_sink);
    }

    if (config.enable_file) {
        size_t max_size = config.max_file_size_mb * 1024 * 1024;
        auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            config.file_path, max_size, config.max_files);
        file_sink->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
        file_sink_ = file_sink;
        sinks.push_back(file_sink);
    }

    if (sinks.empty()) {
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        console_sink->set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        sinks.push_back(console_sink);
    }

    size_t q_size = 8192;
    spdlog::init_thread_pool(q_size, 1);

    auto logger = std::make_shared<spdlog::async_logger>(
        "video_streamer", sinks.begin(), sinks.end(),
        spdlog::thread_pool(), spdlog::async_overflow_policy::block);

    logger->flush_on(spdlog::level::err);
    
    spdlog::set_default_logger(logger);
    
    setLevel(config.log_level);

    // 覆盖初始化前已注册的 logger（同一 registry 内的第三方库日志）
    attachToRegisteredLoggers();

    if (config.enable_file) {
        LOG_INFO("Logger initialized with file output: {}", config.file_path);
    }
    if (config.enable_console) {
        LOG_INFO("Logger initialized with console output");
    }

    return true;
}

void Logger::shutdown() {
    spdlog::shutdown();
    file_sink_.reset();
    initialized_.store(false);
}

void Logger::attachToRegisteredLoggers() {
    if (!file_sink_) return;

    // apply_all 遍历的是共享 registry（spdlog 动态库中的实例），
    // 因此 DVS SDK 用 spdlog::stdout_color_mt 创建的具名 logger 也会被覆盖。
    spdlog::apply_all([](std::shared_ptr<spdlog::logger> l) {
        if (!l || l->name() == "video_streamer") return;  // 默认 logger 已有该 sink
        auto &sinks = l->sinks();
        if (std::find(sinks.begin(), sinks.end(), file_sink_) == sinks.end()) {
            sinks.push_back(file_sink_);
        }
    });
}

void Logger::setLevel(const std::string& level) {
    if (!spdlog::default_logger()) return;

    if (level == "debug") {
        spdlog::set_level(spdlog::level::debug);
    } else if (level == "info") {
        spdlog::set_level(spdlog::level::info);
    } else if (level == "warn") {
        spdlog::set_level(spdlog::level::warn);
    } else if (level == "error") {
        spdlog::set_level(spdlog::level::err);
    } else if (level == "critical") {
        spdlog::set_level(spdlog::level::critical);
    } else {
        spdlog::set_level(spdlog::level::info);
    }
}

bool Logger::isDebugEnabled() {
    return spdlog::default_logger() && 
           spdlog::default_logger()->level() <= spdlog::level::debug;
}