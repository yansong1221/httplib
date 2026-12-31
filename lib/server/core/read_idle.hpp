#pragma once
#include <chrono>
#include <cstdint>

namespace httplib::server::detail
{
    /**
     * @brief 连接级读空闲判定状态（HTTP/1 与 HTTP/2 前端共用）。
     *
     * 记录最后一次读到数据的时刻以及当前是否正等待读；所属核的周期性扫描器
     * 通过 @ref expired 判断空闲是否超过读超时。所有字段仅在连接所属核线程上
     * 访问。
     */
    struct read_idle_watcher
    {
        using clock = std::chrono::steady_clock;

        /// 最近一次读到数据（或进入读等待）的时刻。
        clock::time_point last_activity = clock::now();
        /// 当前是否正挂起一次异步读；仅在该状态下扫描器才判定空闲超时。
        bool awaiting_read = false;

        /// 记录一次读进展。
        void
        touch() noexcept
        {
            last_activity = clock::now();
        }

        /**
         * @brief 判定期望读连接是否已超过读空闲超时。
         *
         * @param now 扫描器当前时刻。
         * @param timeout_ns 核配置的读空闲超时（纳秒）；非正值表示未启用。
         * @return 正在等待读且空闲已达到或超过超时。
         */
        bool
        expired(clock::time_point now, std::int64_t timeout_ns) const noexcept
        {
            return awaiting_read && timeout_ns > 0 && now - last_activity >= std::chrono::nanoseconds(timeout_ns);
        }
    };

    /// 读等待标记作用域：构造时置位，析构时清除，保证异常/早退也能复位。
    struct read_wait_scope
    {
        read_idle_watcher& watcher;

        explicit read_wait_scope(read_idle_watcher& w) noexcept : watcher(w) { watcher.awaiting_read = true; }

        ~read_wait_scope() noexcept { watcher.awaiting_read = false; }

        read_wait_scope(read_wait_scope const&) = delete;
        read_wait_scope& operator=(read_wait_scope const&) = delete;
    };
} // namespace httplib::server::detail
