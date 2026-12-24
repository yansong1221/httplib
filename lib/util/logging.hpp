#pragma once
#include <memory>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>

namespace httplib::detail
{
    /**
     * \brief 进程内唯一的 stdout 彩色 sink。
     * \details 所有默认 logger 共享同一个 sink 实例，靠这一把互斥锁串行化
     * 对 stdout 的写入，避免多个 logger 各自建 sink 导致控制台输出交叉。
     */
    inline std::shared_ptr<spdlog::sinks::sink>
    console_sink()
    {
        static auto sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        return sink;
    }

    /**
     * \brief 用共享 sink 创建一个 info 级别的默认控制台 logger。
     */
    inline std::shared_ptr<spdlog::logger>
    make_console_logger(std::string_view name)
    {
        auto logger = std::make_shared<spdlog::logger>(std::string(name), console_sink());
        logger->set_level(spdlog::level::info);
        return logger;
    }

    // 运行期按级别守卫的日志宏：先在 should_log() 上短路，再求值并调用日志函数。
    // spdlog 自带的 SPDLOG_LOGGER_* 宏按 SPDLOG_ACTIVE_LEVEL 编译期裁剪，默认会裁掉
    // trace/debug，与 httplib 允许运行期开启日志的语义不符；直接调用 logger->trace(...)
    // 则会先求值所有参数（ec.message()、端点格式化等）再做级别判断。这里保留运行期
    // 判断，同时避免为未启用的日志级别构造参数。
#define LOG_CALL(logger_expr, method, lvl, ...)             \
    do                                                      \
    {                                                       \
        auto&& httplib_logger = (logger_expr);              \
        if (httplib_logger->should_log(spdlog::level::lvl)) \
        {                                                   \
            httplib_logger->method(__VA_ARGS__);            \
        }                                                   \
    } while (false)

#define LOG_TRACE(logger_expr, ...)    LOG_CALL(logger_expr, trace, trace, __VA_ARGS__)
#define LOG_DEBUG(logger_expr, ...)    LOG_CALL(logger_expr, debug, debug, __VA_ARGS__)
#define LOG_INFO(logger_expr, ...)     LOG_CALL(logger_expr, info, info, __VA_ARGS__)
#define LOG_WARN(logger_expr, ...)     LOG_CALL(logger_expr, warn, warn, __VA_ARGS__)
#define LOG_ERROR(logger_expr, ...)    LOG_CALL(logger_expr, error, err, __VA_ARGS__)
#define LOG_CRITICAL(logger_expr, ...) LOG_CALL(logger_expr, critical, critical, __VA_ARGS__)

    class logger
    {
      public:
        logger(std::string_view name) : default_logger_(make_console_logger(name)) {}

        std::shared_ptr<spdlog::logger>
        get_logger() const
        {
            auto l = custom_logger_.load();
            return l ? l : default_logger_;
        }

        void
        set_logger(std::shared_ptr<spdlog::logger> logger)
        {
            custom_logger_.store(std::move(logger));
        }

      private:
        std::shared_ptr<spdlog::logger> default_logger_;
        std::atomic<std::shared_ptr<spdlog::logger>> custom_logger_;
    };

} // namespace httplib::detail
