#pragma once

#include "error.hpp"
#include <boost/system/error_code.hpp>
#include <chrono>
#include <functional>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::db
{

    /// 一次重试的观测事件（由 \ref retry_policy::observer 收到）。
    struct retry_event
    {
        std::string_view sql;                  ///< 原始 SQL（事务级重试为空；仅在回调期间有效）
        int attempt = 0;                       ///< 第几次重试（1 起，不含首次执行）
        std::chrono::milliseconds delay { 0 }; ///< 本次重试前的退避时间
        boost::system::error_code cause;       ///< 触发重试的错误码
        bool in_transaction = false;           ///< 是否发生在事务内
    };

    /**
     * \brief 重试策略。
     * \details
     * 只在调用点显式传入 `db::retry(...)` 时生效，库不会隐式重试任何语句：
     * 「这条语句能不能再执行一次」只有写业务的人知道（是否幂等、有没有外部副作用）。
     * \n
     * 默认 `max_attempts == 1`，即完全不重试。允许重试的错误只有：
     * - \ref error::deadlock（死锁 / 序列化失败，服务端已回滚，可安全重跑）；
     * - \ref error::connection_lost（需显式打开 `retry_connection_lost`，语义是 at-least-once）；
     * - \ref error::lock_timeout（需显式打开 `retry_lock_timeout`）。
     * \n
     * 事务内不要给单条语句加重试（会抛 \ref error::invalid_retry_scope）：事务级重试请用
     * `session::with_transaction(f, db::retry(...))`，重跑的是整段回调。
     */
    struct retry_policy
    {
        /// 含首次执行的总尝试次数；1 = 不重试。
        int max_attempts = 1;
        /// 第一次重试前的退避时间。
        std::chrono::milliseconds initial_backoff { 20 };
        /// 指数退避的上限。
        std::chrono::milliseconds max_backoff { 500 };
        /// 总耗时预算（从首次执行算起），耗尽后不再开始新的尝试；0 = 不限。
        std::chrono::steady_clock::duration max_elapsed { std::chrono::seconds(2) };
        /// 是否重试 connection_lost（语句可能已经生效，重跑是 at-least-once）。
        bool retry_connection_lost = false;
        /// 是否重试 lock_timeout（持锁方可能长时间占用，重试往往只是拖慢）。
        bool retry_lock_timeout = false;
        /// 每次退避前的回调；库内不绑定任何指标系统，由应用接日志 / Prometheus。
        std::function<void(retry_event const&)> observer;
    };

    /// 语句参数标记：把重试策略挂在这一次执行上（见 \ref retry）。
    struct retry_arg
    {
        retry_policy policy;
    };

    /// 包装一个策略，作为 `query` / `execute` / `with_transaction` 的变参传入。
    /// \details 例：`sess.query(sql, db::retry(db::retry_deadlock()))`。
    inline retry_arg
    retry(retry_policy const& policy)
    {
        return retry_arg { policy };
    }

    /// 预设：只重试死锁 / 序列化失败。`max_attempts` 含首次执行（默认 3 次即重试 2 次）。
    inline retry_policy
    retry_deadlock(int max_attempts = 3)
    {
        retry_policy p;
        p.max_attempts = max_attempts;
        return p;
    }

    /// 预设：死锁 + 连接断开。\warning 断连重试是 at-least-once，语句可能被重复执行。
    inline retry_policy
    retry_transient(int max_attempts = 3)
    {
        retry_policy p = retry_deadlock(max_attempts);
        p.retry_connection_lost = true;
        return p;
    }

    /// 预设：显式声明不重试（等价于不写 `db::retry`）。
    inline retry_policy
    no_retry()
    {
        return {};
    }

    namespace detail
    {
        /// 从混合变参里取出 `retry_arg`（非 retry_arg 跳过，写了多个时最后一个生效）。
        /// 直接传裸 `retry_policy`（如 `db::retry_deadlock()`）会被静默忽略，这里在编译期拦下。
        template <typename E>
        void
        collect_retry(std::optional<retry_policy>& out, E&& e)
        {
            using T = std::decay_t<E>;
            static_assert(!std::is_same_v<T, retry_policy>,
                          "wrap the policy with db::retry(...), e.g. db::retry(db::retry_deadlock())");
            if constexpr (std::is_same_v<T, retry_arg>)
            {
                out = std::forward<E>(e).policy;
            }
        }

        /// 该错误在当前策略下是否允许重试。错误分类由各后端完成。
        /// 其它错误（含 `operation_aborted`、客户端错误）一律不重试。
        inline bool
        retryable(boost::system::error_code const& ec, retry_policy const& p) noexcept
        {
            if (!ec)
            {
                return false;
            }
            if (ec == make_error_code(error::deadlock))
            {
                return true;
            }
            if (ec == make_error_code(error::lock_timeout))
            {
                return p.retry_lock_timeout;
            }
            if (ec == make_error_code(error::connection_lost))
            {
                return p.retry_connection_lost;
            }
            return false;
        }
    } // namespace detail

} // namespace httplib::db
