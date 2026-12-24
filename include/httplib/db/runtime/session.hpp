#pragma once

#include "httplib/db/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/runtime/statement.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db
{

    /// 一条查询的日志记录。
    struct query_log_entry
    {
        std::string sql;
        std::chrono::steady_clock::duration duration { 0 };
        size_t row_count = 0;
        uint64_t affected_rows = 0;
        bool is_parameterized = false;
    };

    /**
     * \brief 一条数据库会话（backend 无关）。
     * \details
     * 会话内的操作都是协程，必须在同一执行上下文中串行使用。
     */
    class HTTPLIB_API session
    {
      public:
        using query_logger = std::function<void(query_log_entry const&)>;

        session(session&&) noexcept;
        session& operator=(session&&) noexcept;
        ~session();

        /// 按后端名 + 连接串建立连接（backend 无关）。
        /// 例：`connect(ex, "mysql", "host=127.0.0.1 user=root password=123456 db=main")`。
        /// 各后端支持的连接串键见 \ref mysql_config 与 \ref sqlite_config 与 \ref odbc_config。
        static net::awaitable<session> connect(net::any_io_executor ex,
                                               std::string_view backend_name,
                                               std::string_view conn_string);

        net::any_io_executor get_executor() const;

        /// 执行一条 SQL 语句（不缓存）。
        /// \details 与带参数的重载走同一条渲染/校验路径：残留 `:name` 会在访问数据库前抛错。
        ///          无绑定时直接走后端 `execute`，不会做无意义的 prepare；需要复用语句请改用
        ///          \ref stmt 后重复 \ref prepared_statement::execute。
        net::awaitable<result> query(std::string_view sql);

        /// 执行一条 SQL 语句，可带参数绑定与结果提取（不缓存）。
        /// \details 每次调用都 prepare → 执行 → close，不进入 session 的 LRU 缓存。
        ///          同名命名参数按后者覆盖合并；要复用 prepared statement 请用 \ref stmt。
        ///          变参里可同时传 `db::bind(...)`（值）与 `db::bind_ident(...)`（标识符，按方言引用后内联）。
        ///          需要重试时再传一个 `db::retry_deadlock()`（默认不重试）。
        template <typename... Ex>
        net::awaitable<result>
        query(std::string_view sql, Ex&&... ex)
        {
            std::vector<param_arg> param_args;
            std::vector<identifier_arg> idents;
            retry_policy retry_options;
            (detail::collect(param_args, std::forward<Ex>(ex)), ...);
            (detail::collect(idents, std::forward<Ex>(ex)), ...);
            (detail::collect_retry(retry_options, std::forward<Ex>(ex)), ...);
            auto res = co_await execute_query(
                sql, std::move(param_args), false, idents, std::move(retry_options));
            detail::apply_extractors(res, std::forward<Ex>(ex)...);
            co_return res;
        }

        /// 执行 \ref fragment 构建的文本与参数（可再附加 `db::bind(...)` / `db::into(...)`，不缓存）。
        /// \details 按值接收：协程参数在调用时即拷贝进帧，`query(q)` 之后修改或销毁 `q` 不影响执行。
        ///          与别的 `query` 重载一样，每次 prepare/close；要复用缓存请用 \ref stmt。
        ///          变参里的标识符绑定追加在片段自带的后面（命名同名后者覆盖）。
        template <typename... Ex>
        net::awaitable<result>
        query(fragment s, Ex&&... ex)
        {
            std::vector<param_arg> param_args;
            detail::collect(param_args, s.binds());
            (detail::collect(param_args, std::forward<Ex>(ex)), ...);
            // 片段自带的标识符在前，本次变参在后；命名同名后者覆盖。
            std::vector<identifier_arg> idents;
            detail::collect(idents, s.identifiers());
            (detail::collect(idents, std::forward<Ex>(ex)), ...);
            retry_policy retry_options;
            (detail::collect_retry(retry_options, std::forward<Ex>(ex)), ...);
            auto res = co_await execute_query(
                s.text(), std::move(param_args), false, idents, std::move(retry_options));
            detail::apply_extractors(res, std::forward<Ex>(ex)...);
            co_return res;
        }

        /// 执行 \ref statement（由 builder 的 `build()` 产生；builder 也可隐式转换为 statement，
        /// 直接传入）。
        /// \details 执行前用会话后端的 `dialect::compile` 把 statement 的结构化子句渲染成该后端的
        ///          SQL，再走与 `query(fragment)` 相同的路径。其余变参语义同 `query(fragment)`。
        template <typename... Ex>
        net::awaitable<result>
        query(statement st, Ex&&... ex)
        {
            co_return co_await query(compile_statement(st), std::forward<Ex>(ex)...);
        }

        /// 创建一个 prepared statement。其 execute() 会复用 session 的 LRU 语句缓存。
        prepared_statement stmt(std::string_view sql);

        /// 用 \ref fragment 的文本与参数创建 prepared statement。
        prepared_statement stmt(fragment const& s);

        /// 同上，接管片段的文本与参数（避免拷贝）。
        prepared_statement stmt(fragment&& s);

        /// 用 \ref statement 的结构化子句创建 prepared statement（执行时按后端方言渲染）。
        prepared_statement stmt(statement st);

        /// 按本会话后端方言把 \ref statement 渲染成最终 SQL 文本（标识符已按方言引用，
        /// 值占位符已重写成该后端的 `?` 形式）。**只渲染、不执行**：绑定值不会内联，
        /// 适用于日志、`EXPLAIN` 或断言测试。真正的执行请走 \ref query / \ref stmt。
        std::string render(statement const& st) const;

        net::awaitable<void> begin_transaction();
        net::awaitable<void> commit();
        net::awaitable<void> rollback();

        /// 在事务中执行回调：成功提交，抛异常则回滚并原样抛出。
        /// \details
        /// 默认不重试；传入策略（如 `db::retry_deadlock()`）后，失败会先回滚再整段重跑回调。
        /// 事务内死锁会让服务端回滚整个事务，重跑单条语句没有意义，所以重试放在事务边界：
        /// 每次尝试都重新 `begin` → 重跑回调 → `commit`；只有 \ref retry_policy 允许的
        /// 错误（默认死锁类）会触发下一次尝试，其余错误原样抛出。
        /// \n
        /// 回滚失败不会盖掉原始错误（服务端可能已因死锁回滚，再 ROLLBACK 会报「没有事务」）。
        /// \n
        /// \warning 回调必须可重复执行：重跑会再次产生它的所有副作用（发消息、扣外部库存等）。
        template <typename F>
            requires std::invocable<F, session&>
                     && std::same_as<std::invoke_result_t<F, session&>, net::awaitable<void>>
        net::awaitable<void>
        with_transaction(F&& f, retry_policy policy = retry_policy {})
        {
            int const max_attempts = policy.max_attempts < 1 ? 1 : policy.max_attempts;
            auto const started = std::chrono::steady_clock::now();
            int attempts = 0;

            for (;;)
            {
                std::exception_ptr err;
                bool began = false;
                try
                {
                    co_await begin_transaction();
                    began = true;
                    // 不 forward：重试时必须能再次调用同一个回调（回调一次都不移出）。
                    co_await std::invoke(f, *this);
                    co_await commit();
                }
                catch (...)
                {
                    err = std::current_exception();
                }

                if (!err)
                {
                    co_return;
                }

                if (began)
                {
                    try
                    {
                        co_await rollback();
                    }
                    catch (...)
                    {
                        // 原始错误优先；rollback() 已把 in_transaction 复位。
                    }
                }

                ++attempts;

                boost::system::error_code cause;
                try
                {
                    std::rethrow_exception(err);
                }
                catch (db_exception const& ex)
                {
                    cause = ex.code();
                }
                catch (...)
                {
                }

                if (attempts >= max_attempts || !detail::retryable(cause, policy))
                {
                    std::rethrow_exception(err);
                }
                if (!co_await retry_backoff(policy, attempts, cause, {}, true, started))
                {
                    std::rethrow_exception(err);
                }
                // 断连后原连接已不可用：先重连再跑下一次，否则重试必然失败。
                if (cause == make_error_code(error::connection_lost))
                {
                    co_await reconnect();
                }
            }
        }

        /// 探测连接是否存活。
        net::awaitable<bool> ping();

        /// 断开并重新建立连接（保留原连接配置）。
        net::awaitable<void> reconnect();

        void set_query_logger(query_logger cb);
        /// 更新最后活动时间（供连接池调用）。
        void touch();
        /// 连接是否存活（供连接池调用）。
        bool is_live() const;
        std::chrono::steady_clock::time_point last_active_time() const;
        std::chrono::steady_clock::time_point last_ping_time() const;
        bool in_transaction() const;

      private:
        friend class prepared_statement;

        struct impl;
        explicit session(std::shared_ptr<impl> p);

        /// 统一连接入口：注册表查后端工厂并建立连接。
        static net::awaitable<session> connect_internal(net::any_io_executor ex,
                                                        std::string_view backend_name,
                                                        options opts);

        /// 内部：执行已渲染的参数化语句（`?` SQL + 平铺参数），统一错误处理 / touch / 日志。
        /// 参数化语句经统一层 prepared statement 缓存（LRU）执行，cacheable=false 时每次 prepare→close。
        /// `policy` 只来自调用点显式传入的 \ref retry_policy；默认不重试。
        net::awaitable<result> execute_rendered(std::string_view sql,
                                                std::vector<param> params,
                                                std::string_view original_sql,
                                                std::vector<std::string> const& names,
                                                bool cacheable,
                                                retry_policy policy);
        /// 内部：收集/渲染参数化 SQL（param_args → `?` + 平铺参数；identifiers 内联为引用文本）并执行。
        /// query 与 prepared_statement 共用；identifiers 指向调用方保持存活的列表。
        /// `policy` 只来自调用点显式传入的 \ref retry_policy；默认不重试。
        net::awaitable<result> execute_query(std::string_view sql,
                                             std::vector<param_arg> param_args,
                                             bool cacheable,
                                             std::span<identifier_arg const> identifiers,
                                             retry_policy policy);

        /// 内部：用会话后端方言把 \ref statement 的结构化子句编译成可直接执行的 \ref fragment。
        fragment compile_statement(statement const& st) const;

        /// 内部：按策略退避并通知 observer；返回 false 表示总预算已耗尽，应放弃重试。
        net::awaitable<bool> retry_backoff(retry_policy const& policy,
                                           int retries_done,
                                           boost::system::error_code const& cause,
                                           std::string_view sql,
                                           bool in_transaction,
                                           std::chrono::steady_clock::time_point started);

        /// 析构/移动赋值时把 impl 交给后台协程：异步 close 所有缓存语句后自毁。
        void detach() noexcept;

        std::shared_ptr<impl> impl_;
    };

} // namespace httplib::db
