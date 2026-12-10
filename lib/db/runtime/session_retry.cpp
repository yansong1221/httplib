#include "db/runtime/session_impl.hpp"
#include "httplib/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/runtime/session.hpp"
#include "db/sql/render.hpp"
#include "db/sql/split.hpp"
#include <algorithm>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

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

} // namespace httplib::db
