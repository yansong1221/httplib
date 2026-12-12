#include "db/runtime/session_impl.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/forward.hpp"
#include "db/dialect/registry.hpp"
#include "db/sql/render.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace httplib::db
{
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
                           std::vector<param_arg> param_args,
                           bool cacheable,
                           std::span<identifier_arg const> identifiers,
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

    prepared_statement
    session::stmt(std::string_view sql)
    {
        return prepared_statement(*this, std::string(sql));
    }

    prepared_statement
    session::stmt(fragment const& s)
    {
        return prepared_statement(*this, s);
    }

    prepared_statement
    session::stmt(fragment&& s)
    {
        return prepared_statement(*this, std::move(s));
    }

    prepared_statement
    session::stmt(statement st)
    {
        return prepared_statement(*this, compile_statement(st));
    }

    fragment
    session::compile_statement(statement const& st) const
    {
        return impl_->backend->sql_dialect().compile(st);
    }

    std::string
    session::render(statement const& st) const
    {
        auto compiled = compile_statement(st);
        std::vector<param_arg> param_args;
        detail::collect(param_args, compiled.binds());
        auto rendered = detail::render_query(compiled.text(), param_args, *impl_->backend, compiled.identifiers());
        return std::move(rendered.sql);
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
