#pragma once
#include <chrono>
#include <spdlog/spdlog.h>

namespace httplib::server::detail
{
    /// 仅 debug 日志启用时才计时的 RAII 计时器；stop() 可提前定格，析构兜底。
    /// 日志级别关闭时构造、stop 与析构都不读时钟。
    class debug_timer
    {
      public:
        explicit debug_timer(spdlog::logger const* logger) noexcept
            : active_(logger && logger->should_log(spdlog::level::debug))
        {
            if (active_)
            {
                start_ = std::chrono::steady_clock::now();
            }
        }

        debug_timer(debug_timer const&) = delete;
        debug_timer& operator=(debug_timer const&) = delete;

        ~debug_timer() noexcept { (void)stop(); }

        std::chrono::milliseconds
        stop() noexcept
        {
            if (!active_)
            {
                return {};
            }
            active_ = false;
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_);
        }

      private:
        std::chrono::steady_clock::time_point start_ {};
        bool active_ = false;
    };
} // namespace httplib::server::detail
