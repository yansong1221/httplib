#include "httplib/db/session.hpp"
#include "httplib/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/util/string_hash.hpp"
#include "registry.hpp"
#include "render.hpp"
#include <algorithm>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <exception>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace httplib::db
{
    namespace
    {
        /// 第 retries_done 次重试前的退避时长：initial * 2^(n-1)，封顶 max_backoff。
        std::chrono::milliseconds
        backoff_delay(retry_policy const& policy, int retries_done)
        {
            auto const zero = std::chrono::milliseconds::zero();
            auto const cap = std::max(policy.max_backoff, zero);
            auto delay = std::clamp(policy.initial_backoff, zero, cap);
            for (int i = 1; i < retries_done && delay < cap; ++i)
            {
                delay *= 2;
            }
            return std::min(delay, cap);
        }

        /// 重试耗尽 / 不允许重试时的最终异常：保留原始 what()，附上尝试次数。
        db_exception
        final_error(db_exception const& failure,
                    std::string_view original_sql,
                    std::vector<std::string> const& names,
                    std::vector<detail::param> const& params,
                    int attempts,
                    int max_attempts)
        {
            auto e = detail::enrich_error(failure, original_sql, names, params);
            if (attempts <= 1)
            {
                return e;
            }
            return db_exception(e.code(),
                                std::string(e.what()) + " (attempts: " + std::to_string(attempts) + " of "
                                    + std::to_string(max_attempts) + ")");
        }
    } // namespace

    struct session::impl : public std::enable_shared_from_this<impl>
    {
        net::any_io_executor ex_;
        std::unique_ptr<detail::backend> backend;
        bool in_transaction = false;
        bool live = true;
        session::query_logger query_logger;

        /// prepared statement 统一缓存（LRU；capacity 0 表示不缓存）。
        struct cached_statement
        {
            detail::statement_handle handle;
            std::list<std::string>::iterator lru_it;
        };
        util::string_map<cached_statement> stmt_cache;
        std::list<std::string> stmt_lru;
        size_t stmt_cache_capacity = 64;

        std::chrono::steady_clock::time_point last_active = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point last_ping;

        void
        touch()
        {
            last_active = std::chrono::steady_clock::now();
        }

        /// 后端失效时标记会话死亡；返回后端是否已失效。
        bool
        mark_dead_if_needed()
        {
            if (backend->alive())
            {
                return false;
            }
            live = false;
            return true;
        }

        /// 释放所有缓存语句并清空缓存（连接失效 / 重连 / 析构路径复用）。
        net::awaitable<void>
        clear_stmt_cache()
        {
            for (auto& [key, cs] : stmt_cache)
            {
                co_await backend->close_statement(cs.handle);
            }
            stmt_cache.clear();
            stmt_lru.clear();
            co_return;
        }

        /// 析构/归还路径：把自身交给后台协程，异步 close 所有缓存语句后自毁。
        void
        close_statements_async()
        {
            if (stmt_cache.empty())
            {
                return;
            }
            net::co_spawn(
                ex_,
                [self = shared_from_this()]() -> net::awaitable<void> { co_await self->clear_stmt_cache(); },
                [](std::exception_ptr) {});
        }

        /// 取缓存语句；未命中则 prepare 并按 LRU 逐出后插入。
        net::awaitable<detail::statement_handle>
        acquire_cached(std::string_view sql)
        {
            if (auto it = stmt_cache.find(sql); it != stmt_cache.end())
            {
                stmt_lru.splice(stmt_lru.begin(), stmt_lru, it->second.lru_it);
                co_return it->second.handle;
            }

            auto h = co_await backend->prepare(sql);
            while (stmt_cache.size() >= stmt_cache_capacity)
            {
                auto evict_key = std::move(stmt_lru.back());
                stmt_lru.pop_back();
                auto evict_it = stmt_cache.find(evict_key);
                if (evict_it == stmt_cache.end())
                {
                    break;
                }
                co_await backend->close_statement(evict_it->second.handle);
                stmt_cache.erase(evict_it);
            }
            stmt_lru.emplace_front(sql);
            stmt_cache.emplace(sql, cached_statement { h, stmt_lru.begin() });
            co_return h;
        }

        /// 记录一次查询日志（query_logger 为空时跳过）。
        void
        log_query(std::string_view sql,
                  std::chrono::steady_clock::duration duration,
                  size_t row_count,
                  uint64_t affected_rows,
                  bool is_parameterized) const
        {
            if (!query_logger)
            {
                return;
            }
            query_log_entry entry;
            entry.sql = std::string(sql);
            entry.duration = duration;
            entry.row_count = row_count;
            entry.affected_rows = affected_rows;
            entry.is_parameterized = is_parameterized;
            query_logger(entry);
        }
    };

    session::session(std::shared_ptr<impl> p) : impl_(std::move(p)) {}
    session::session(session&&) noexcept = default;

    session&
    session::operator=(session&& other) noexcept
    {
        if (this != &other)
        {
            detach();
            impl_ = std::move(other.impl_);
        }
        return *this;
    }

    session::~session() { detach(); }

    void
    session::detach() noexcept
    {
        if (!impl_)
        {
            return;
        }

        // 会话析构无法 co_await：把 impl 交给后台协程，异步 close 所有缓存语句后自毁。
        // shared_ptr 保证 backend / stmt_cache 在协程运行期间存活。
        impl_->close_statements_async();
        impl_.reset();
    }

    net::awaitable<session>
    session::connect(net::any_io_executor ex, std::string_view backend_name, std::string_view conn_string)
    {
        co_return co_await connect_internal(ex, backend_name, options::parse(conn_string));
    }

    net::awaitable<session>
    session::connect_internal(net::any_io_executor ex, std::string_view backend_name, options opts)
    {
        detail::register_backends();
        auto const* factory = detail::find_backend(backend_name);
        if (!factory)
        {
            throw db_exception(make_error_code(error::unknown_backend),
                               "db: unknown backend '" + std::string(backend_name)
                                   + "' (registered: " + detail::registered_backend_names() + ")");
        }
        auto imp = std::make_shared<impl>();
        imp->ex_ = ex;
        imp->backend = (*factory)(ex, opts);
        int const cache_cap = opts.as_int("max_cached_statements").value_or(static_cast<int>(imp->stmt_cache_capacity));
        // 负数视为禁用语句缓存（-1 曾因 cast 成 SIZE_MAX 导致缓存无上限）。
        imp->stmt_cache_capacity = cache_cap < 0 ? 0 : static_cast<size_t>(cache_cap);
        co_await imp->backend->connect();
        imp->live = true;
        co_return session(std::move(imp));
    }

    net::awaitable<result>
    session::query(std::string_view sql)
    {
        // 与带参数的重载共用渲染/校验/日志/错误增强路径；无绑定时 execute_rendered 会
        // 直接走 backend::execute，不会做无意义的 prepare。
        co_return co_await execute_query(sql, {}, false, {}, retry_policy {});
    }

    net::awaitable<result>
    session::execute_query(std::string_view sql,
                           std::vector<detail::param_arg> param_args,
                           bool cacheable,
                           std::span<detail::identifier_arg const> identifiers,
                           retry_policy policy)
    {
        // 总是渲染：有绑定则替换占位符；无绑定（纯文本）也校验 SQL 中残留的 `:name`，
        // 与 prepared_statement 语义一致（未绑定命名参数 → 抛）。
        // 标识符占位由 identifiers 提供，渲染期内联为后端引用文本，不进入 param_args。
        auto rendered = detail::render_query(sql, param_args, *impl_->backend, identifiers);

        // 占位符名字只用于命名绑定时的异常信息；位置绑定保持紧凑渲染（params: [1]）。
        bool all_positional = true;
        for (auto const& b : param_args)
        {
            if (!b.name.empty())
            {
                all_positional = false;
                break;
            }
        }
        std::vector<std::string> names;
        if (!all_positional)
        {
            names = std::move(rendered.names);
        }

        co_return co_await execute_rendered(rendered.sql,
                                            std::move(rendered.params),
                                            sql,
                                            names,
                                            cacheable,
                                            std::move(policy));
    }

    net::awaitable<result>
    session::execute_rendered(std::string_view sql,
                              std::vector<detail::param> params,
                              std::string_view original_sql,
                              std::vector<std::string> const& names,
                              bool cacheable,
                              retry_policy policy)
    {
        auto start = std::chrono::steady_clock::now();

        // 参数化语句是单语句：多语句（语句级分号）语义不明确，且后端 prepare 只执行第一条，
        // 会静默截断。统一在入口拒绝，避免后端行为不一致（此前仅 SQLite 后端检测）。
        if (!params.empty() && detail::split_statements(sql, *impl_->backend).size() > 1)
        {
            detail::throw_parameterized_multi_statement();
        }

        // 事务内不允许语句级重试：死锁会让服务端回滚整个事务，重跑单条语句没有意义。
        // 调用方传了重试策略就必须知道它没生效，所以显式报错而不是静默忽略。
        if (impl_->in_transaction && policy.max_attempts > 1)
        {
            throw db_exception(make_error_code(error::invalid_retry_scope),
                               "db: statement-level retry is not allowed inside a transaction; "
                               "use with_transaction(f, db::retry_deadlock()) to retry the whole transaction");
        }

        int const max_attempts = policy.max_attempts < 1 ? 1 : policy.max_attempts;
        int attempts = 0;

        for (;;)
        {
            result res;
            std::optional<db_exception> failure;
            try
            {
                if (params.empty())
                {
                    res = co_await impl_->backend->execute(sql);
                }
                else if (cacheable && impl_->stmt_cache_capacity > 0)
                {
                    auto handle = co_await impl_->acquire_cached(sql);
                    res = co_await impl_->backend->execute_statement(handle, params);
                }
                else
                {
                    // 不缓存（query() 显式关闭，或 capacity 0）：每次 prepare → 执行 → close。
                    auto h = co_await impl_->backend->prepare(sql);
                    std::exception_ptr e;
                    try
                    {
                        res = co_await impl_->backend->execute_statement(h, params);
                    }
                    catch (...)
                    {
                        e = std::current_exception();
                    }
                    co_await impl_->backend->close_statement(h);
                    if (e)
                    {
                        std::rethrow_exception(e);
                    }
                }
            }
            catch (db_exception const& ex)
            {
                // MSVC 不允许在 catch 块内 co_await，先保存异常，清理与 enrich 在块外做。
                failure = ex;
            }

            if (!failure)
            {
                impl_->touch();
                impl_->log_query(original_sql,
                                 std::chrono::steady_clock::now() - start,
                                 res.row_count(),
                                 res.affected_rows(),
                                 !params.empty());
                co_return res;
            }

            if (impl_->mark_dead_if_needed())
            {
                // 连接失效后服务器端语句全部作废，清空缓存避免复用坏句柄。
                co_await impl_->clear_stmt_cache();
            }

            ++attempts;

            // 多语句文本 SQL（autocommit 下前面的语句已经提交）重跑会重复副作用，不重试。
            // 参数化路径已在入口拒绝多语句；这里只在真要重试时才拆分，正常路径不付成本。
            bool const replayable = !params.empty() || detail::split_statements(sql, *impl_->backend).size() <= 1;

            if (attempts >= max_attempts || !detail::retryable(failure->code(), policy) || !replayable)
            {
                throw final_error(*failure, original_sql, names, params, attempts, max_attempts);
            }

            if (!co_await retry_backoff(policy, attempts, failure->code(), original_sql, false, start))
            {
                // 总预算耗尽：不再开始新的尝试，抛原始错误。
                throw final_error(*failure, original_sql, names, params, attempts, max_attempts);
            }

            // 传输层已断开：先重建连接（会清空语句缓存）再重跑，否则重试必然再失败。
            if (failure->code() == make_error_code(error::connection_lost))
            {
                co_await reconnect();
            }
        }
    }

    net::awaitable<bool>
    session::retry_backoff(retry_policy const& policy,
                           int retries_done,
                           boost::system::error_code const& cause,
                           std::string_view sql,
                           bool in_transaction,
                           std::chrono::steady_clock::time_point started)
    {
        auto const delay = backoff_delay(policy, retries_done);
        if (policy.max_elapsed.count() > 0 && std::chrono::steady_clock::now() + delay > started + policy.max_elapsed)
        {
            co_return false;
        }
        if (policy.observer)
        {
            retry_event ev;
            ev.sql = sql;
            ev.attempt = retries_done;
            ev.delay = delay;
            ev.cause = cause;
            ev.in_transaction = in_transaction;
            policy.observer(ev);
        }
        if (delay.count() > 0)
        {
            net::steady_timer timer(impl_->ex_);
            timer.expires_after(delay);
            co_await timer.async_wait(net::use_awaitable);
        }
        co_return true;
    }

    prepared_statement
    session::stmt(std::string_view sql)
    {
        return prepared_statement(*this, std::string(sql));
    }

    prepared_statement
    session::stmt(sql_fragment const& s)
    {
        return prepared_statement(*this, s);
    }

    prepared_statement
    session::stmt(sql_fragment&& s)
    {
        return prepared_statement(*this, std::move(s));
    }

    net::awaitable<void>
    session::begin_transaction()
    {
        try
        {
            co_await impl_->backend->begin();
        }
        catch (db_exception const&)
        {
            impl_->mark_dead_if_needed();
            throw;
        }
        impl_->in_transaction = true;
    }

    net::awaitable<void>
    session::commit()
    {
        try
        {
            co_await impl_->backend->commit();
        }
        catch (db_exception const& ex)
        {
            impl_->mark_dead_if_needed();
            // 提交失败时事务已经结束（成功或回滚由服务端决定），标志必须复位，
            // 否则调用方下一次 begin_transaction 会以为仍处在事务里。
            impl_->in_transaction = false;
            if (ex.code() == make_error_code(error::connection_lost))
            {
                // 断线发生在 COMMIT：可能已提交也可能没有，任何自动重试都不安全。
                throw db_exception(make_error_code(error::outcome_unknown),
                                   std::string("db: commit outcome unknown: ") + ex.what());
            }
            throw;
        }
        catch (...)
        {
            // 非 db_exception：后端实现异常，事务同样已经结束，别把标志留在 true。
            impl_->in_transaction = false;
            throw;
        }
        impl_->in_transaction = false;
    }

    net::awaitable<void>
    session::rollback()
    {
        try
        {
            co_await impl_->backend->rollback();
        }
        catch (db_exception const&)
        {
            impl_->mark_dead_if_needed();
            // 服务端可能已因死锁回滚过，再 ROLLBACK 会报「没有事务」；事务已经结束，标志必须复位，
            // 否则后续 begin 的逻辑会误以为仍处在事务里。
            impl_->in_transaction = false;
            throw;
        }
        catch (...)
        {
            impl_->in_transaction = false;
            throw;
        }
        impl_->in_transaction = false;
    }

    net::awaitable<bool>
    session::ping()
    {
        bool ok = co_await impl_->backend->ping();
        impl_->live = ok;
        impl_->last_ping = std::chrono::steady_clock::now();
        co_return ok;
    }

    net::awaitable<void>
    session::reconnect()
    {
        // 断开重连后服务器端 prepared statement 全部失效，先释放所有缓存句柄。
        co_await impl_->clear_stmt_cache();
        co_await impl_->backend->reconnect();
        impl_->live = true;
        impl_->in_transaction = false;
    }

    void
    session::set_query_logger(query_logger cb)
    {
        impl_->query_logger = std::move(cb);
    }

    void
    session::touch()
    {
        impl_->touch();
    }

    bool
    session::is_live() const
    {
        return impl_->live;
    }

    std::chrono::steady_clock::time_point
    session::last_active_time() const
    {
        return impl_->last_active;
    }

    std::chrono::steady_clock::time_point
    session::last_ping_time() const
    {
        return impl_->last_ping;
    }

    bool
    session::in_transaction() const
    {
        return impl_->in_transaction;
    }

    net::any_io_executor
    session::get_executor() const
    {
        return impl_->ex_;
    }

} // namespace httplib::db
