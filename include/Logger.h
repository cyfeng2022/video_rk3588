#ifndef LOGGER_H
#define LOGGER_H

#include <string>
#include <memory>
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
    
private:
    static std::atomic<bool> initialized_;
};

#define LOG_DEBUG(...) SPDLOG_LOGGER_DEBUG(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_INFO(...) SPDLOG_LOGGER_INFO(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_WARN(...) SPDLOG_LOGGER_WARN(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_ERROR(...) SPDLOG_LOGGER_ERROR(spdlog::default_logger_raw(), __VA_ARGS__)
#define LOG_CRITICAL(...) SPDLOG_LOGGER_CRITICAL(spdlog::default_logger_raw(), __VA_ARGS__)

#endif