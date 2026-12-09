#ifndef LOGGER_H
#define LOGGER_H

#include <string>
#include <memory>
#include <atomic>
#include "spdlog/spdlog.h"

struct LogConfig {
    bool enable_console;
    bool enable_file;
    std::string file_path;
    size_t max_file_size_mb;
    int max_files;
    std::string log_level;
};

class Logger {
public:
    static bool init(const LogConfig& config);
    static void shutdown();
    static void setLevel(const std::string& level);

    static bool isDebugEnabled();

    // 把文件 sink 挂到 registry 中其它 logger（如 DVS SDK 内部创建的具名 logger），
    // 使其日志也写入同一个日志文件。可重复调用（已挂过的不会重复添加）。
    static void attachToRegisteredLoggers();

private:
    static std::atomic<bool> initialized_;
    static spdlog::sink_ptr file_sink_;
};

#define LOG_DEBUG(...) SPDLOG_LOGGER_DEBUG(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_INFO(...) SPDLOG_LOGGER_INFO(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_WARN(...) SPDLOG_LOGGER_WARN(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_ERROR(...) SPDLOG_LOGGER_ERROR(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_CRITICAL(...) SPDLOG_LOGGER_CRITICAL(spdlog::default_logger_raw(), __VA_ARGS__)

#endif
