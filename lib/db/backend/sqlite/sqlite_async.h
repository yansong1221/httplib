#pragma once
/// \file
/// \brief SQLite 异步执行原语：进程级共享 thread_pool、连接 strand 调度与语句延迟 finalize。
/// \details
/// sqlite3 是同步 C API。这里把调用投递到进程级共享的 \c net::thread_pool 上，每条连接持有
/// 独立 strand 串行执行自己的 sqlite3 调用和语句 finalize；协程在调用方 executor 上恢复。
/// 共享池在进程退出时析构（\c net::thread_pool 会 stop + join 工作线程）。

#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <type_traits>
#include <utility>

struct sqlite3_stmt;

namespace httplib::db::detail
{
    /// 在共享 thread_pool 上创建一条连接专属的串行执行器（strand）。
    net::any_io_executor sqlite_make_serial();

    /// 语句句柄实际持有物：sqlite3_stmt 的 finalize 必须回到所属连接的 strand。
    struct sqlite_statement
    {
        sqlite3_stmt* stmt = nullptr;
        net::any_io_executor serial;

        sqlite_statement(sqlite3_stmt* s, net::any_io_executor ex);
        ~sqlite_statement();

        sqlite_statement(sqlite_statement const&) = delete;
        sqlite_statement& operator=(sqlite_statement const&) = delete;

        /// 交出语句所有权，之后析构不再投递 finalize。
        sqlite3_stmt* release() noexcept;
    };

    /// 把同步函数投递到指定连接 strand 执行，完成后回到调用方 executor 恢复协程。
    /// 异常经 co_spawn 的 exception_ptr 原样传播。
    template <typename F>
    net::awaitable<std::invoke_result_t<F>>
    run_on_worker(net::any_io_executor const& ex, F&& f)
    {
        using result_type = std::invoke_result_t<F>;
        if constexpr (std::is_void_v<result_type>)
        {
            co_await net::co_spawn(
                ex,
                [fn = std::forward<F>(f)]() mutable -> net::awaitable<void>
                {
                    fn();
                    co_return;
                }(),
                net::use_awaitable);
        }
        else
        {
            co_return co_await net::co_spawn(
                ex,
                [fn = std::forward<F>(f)]() mutable -> net::awaitable<result_type>
                {
                    co_return fn();
                }(),
                net::use_awaitable);
        }
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
