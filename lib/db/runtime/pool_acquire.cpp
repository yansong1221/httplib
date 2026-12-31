#include "db/runtime/pool_impl.hpp"
#include "httplib/db/error.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <chrono>
#include <memory>
#include <utility>

namespace httplib::db
{
    namespace
    {
        /// 池已停止。用模块错误码，便于调用方与 acquire_timeout / connection_failed 统一分流。
        db_exception
        acquire_pool_closed_error()
        {
            return db_exception(make_error_code(error::pool_closed), "connection_pool: pool is shut down");
        }

        /// 借出等待超时（含 fail-fast 未等到连接）。用模块错误码，与 client 侧
        /// 的 acquire_timeout 对齐。
        db_exception
        acquire_pool_timeout_error()
        {
            return db_exception(make_error_code(error::acquire_timeout), "connection_pool: acquire timeout");
        }
    } // namespace

    net::awaitable<connection_pool::session_handle>
    connection_pool::impl::async_acquire(std::chrono::steady_clock::duration wait_timeout)
    {

        auto self = std::static_pointer_cast<impl>(shared_from_this());

        // 池状态只在自身 strand 上访问：把调用协程切到 strand 后再操作，
        // 后续 await（校验/等待唤醒）都会在 strand 上恢复，因此无需再加锁。
        co_return co_await net::co_spawn(
            get_executor(),
            [&]() -> net::awaitable<connection_pool::session_handle>
            {
                if (!is_running())
                {
                    throw acquire_pool_closed_error();
                }

                auto deadline = std::chrono::steady_clock::now() + wait_timeout;

                std::shared_ptr<waiter_node> node;
                bool in_queue = false;
                /// 上一轮等待是否被池唤醒（而非超时）；被唤醒者即队首，可绕过公平性检查。
                bool serving = false;

                do
                {
                    if (!is_running())
                    {
                        if (in_queue)
                        {
                            remove_waiter(node);
                        }
                        throw acquire_pool_closed_error();
                    }

                    if (in_queue && deadline <= std::chrono::steady_clock::now())
                    {
                        remove_waiter(node);
                        get_logger()->warn(
                            "db pool acquire timed out after {}ms: active={} idle={} validating={} total={} max={}",
                            std::chrono::duration_cast<std::chrono::milliseconds>(wait_timeout).count(),
                            active_metric_.load(std::memory_order_relaxed),
                            idle_.size(),
                            validating_metric_.load(std::memory_order_relaxed),
                            total_size(),
                            cfg_.max_connections);
                        throw acquire_pool_timeout_error();
                    }

                    std::unique_ptr<session> sess;
                    try
                    {
                        sess = co_await acquire_or_create(serving);
                    }
                    catch (...)
                    {
                        // 建连/校验路径抛异常时，必须先把当前 waiter 的回合交还队列，
                        // 否则后续 waiter 可能因队首失效而迟迟不被唤醒。
                        if (in_queue)
                        {
                            remove_waiter(node);
                        }
                        throw;
                    }

                    if (sess)
                    {
                        if (in_queue)
                        {
                            remove_waiter(node);
                        }
                        co_return session_handle(self, std::move(sess));
                    }

                    serving = false;

                    if (wait_timeout <= std::chrono::steady_clock::duration::zero())
                    {
                        if (in_queue)
                        {
                            remove_waiter(node);
                        }
                        throw acquire_pool_timeout_error();
                    }

                    std::erase_if(waiters_, [](auto const& w) { return w.expired(); });

                    if (!in_queue)
                    {
                        node = std::make_shared<waiter_node>(get_executor());
                        waiters_.push_back(node);
                        in_queue = true;
                    }

                    auto remaining = deadline - std::chrono::steady_clock::now();
                    if (remaining <= std::chrono::steady_clock::duration::zero())
                    {
                        // 截止时间已到，交给下一轮循环顶部的超时判断处理。
                        continue;
                    }

                    auto result = co_await node->event.wait_for(remaining);
                    serving = (result == util::async_event::wait_result::notified);

                } while (true);
            },
            net::use_awaitable);
    }

    void
    connection_pool::impl::release_session(std::unique_ptr<session> sess)
    {
        // 归还可能来自任意线程（session_handle 析构），投递到 strand 串行处理。
        auto self = std::static_pointer_cast<impl>(shared_from_this());
        net::co_spawn(
            get_executor(),
            [self, sess = std::move(sess)]() mutable -> net::awaitable<void>
            {
                co_await self->async_release(std::move(sess));
                co_return;
            },
            net::detached);
    }

    net::awaitable<void>
    connection_pool::impl::async_release(std::unique_ptr<session> sess)
    {
        if (!sess)
        {
            co_return;
        }
        sess->set_query_logger({});

        co_return co_await net::co_spawn(
            get_executor(),
            [&]() -> net::awaitable<void>
            {
                if (!is_running())
                {
                    co_return;
                }

                if (!sess->is_live())
                {
                    dec_active();
                    wake_one_waiter();
                    co_return;
                }

                if (sess->in_transaction())
                {
                    try
                    {
                        co_await sess->rollback();
                    }
                    catch (...)
                    {
                        dec_active();
                        wake_one_waiter();
                        co_return;
                    }
                }

                push_idle(std::move(sess));
            },
            net::use_awaitable);
    }

    std::unique_ptr<session>
    connection_pool::impl::try_pop_idle()
    {
        while (!idle_.empty())
        {
            auto sess = std::move(idle_.back());
            idle_.pop_back();
            --idle_metric_;

            if (!sess)
            {
                continue;
            }
            if (!sess->is_live())
            {
                // 死连接移出 idle_ 后直接丢弃（strand 上析构，后端 close 不再持锁）。
                continue;
            }

            inc_active();
            return std::move(sess);
        }
        return nullptr;
    }

    net::awaitable<std::unique_ptr<session>>
    connection_pool::impl::acquire_or_create(bool serving)
    {
        // 未被唤醒的新请求不得越过已有等待者取连接/建连。
        if (!serving && has_live_waiter())
        {
            co_return nullptr;
        }

        while (true)
        {
            auto sess = try_pop_idle();
            if (!sess)
            {
                break;
            }

            if (cfg_.validate_on_borrow)
            {
                // 校验期间连接已移出 idle_，但仍占容量（active），避免超建。
                bool alive = false;
                try
                {
                    alive = co_await sess->ping();
                }
                catch (...)
                {
                    // 后端 ping 未承诺不抛：异常视同连接失效。
                    alive = false;
                }

                // stop() 后不能再把旧连接塞回池，也不能改计数（teardown 已清零）。
                if (!is_running())
                {
                    co_return nullptr;
                }

                if (!alive)
                {
                    dec_active();
                    get_logger()->warn("db pool: discarding dead idle connection");
                    wake_one_waiter(); // 校验剔除死连接释放了槽位，唤醒等待者接手
                    continue;
                }
            }

            co_return sess;
        }

        if (has_capacity())
        {
            inc_active();
            try
            {
                auto sess = co_await create_session();
                if (!sess)
                {
                    // 工厂返回空会话视为建连失败，释放槽位并唤醒下一个等待者。
                    throw db_exception(make_error_code(error::connection_failed),
                                       "connection_pool: session factory returned an empty session");
                }
                co_return sess;
            }
            catch (...)
            {
                dec_active();
                // 本协程建连失败后槽位已释放，唤醒下一个等待者接手，避免其睡到超时。
                wake_one_waiter();
                throw;
            }
        }

        co_return nullptr;
    }

    void
    connection_pool::impl::wake_one_waiter()
    {
        while (!waiters_.empty())
        {
            auto w = waiters_.front();
            if (auto waiter = w.lock())
            {
                // 不弹出等待者：被唤醒的协程保留在队首，直到它借出、超时或被取消，
                // 新到的 acquire 会看到 live waiter 并排队，而不是插队。
                waiter->event.notify_one();
                return;
            }
            waiters_.pop_front();
        }
    }

    void
    connection_pool::impl::push_idle(std::unique_ptr<session> sess)
    {
        // stop() 后旧 handle 归还：直接丢弃会话，不改动计数（teardown 已清零）。
        if (!is_running())
        {
            return;
        }
        dec_active();
        if (sess)
        {
            sess->touch();
        }
        idle_.push_back(std::move(sess));
        ++idle_metric_;
        wake_one_waiter();
    }

    bool
    connection_pool::impl::has_live_waiter() noexcept
    {
        std::erase_if(waiters_, [](auto const& w) { return w.expired(); });
        return !waiters_.empty();
    }

    bool
    connection_pool::impl::can_serve() const noexcept
    {
        return !idle_.empty() || has_capacity();
    }

    void
    connection_pool::impl::remove_waiter(std::shared_ptr<waiter_node> const& node)
    {
        for (auto it = waiters_.begin(); it != waiters_.end();)
        {
            auto waiter = it->lock();
            if (!waiter)
            {
                it = waiters_.erase(it);
                continue;
            }
            if (waiter.get() == node.get())
            {
                it = waiters_.erase(it);
                break;
            }
            ++it;
        }

        // 队首 waiter 退出后，如果仍有空位/空闲连接，继续按 FIFO 唤醒下一个。
        if (has_live_waiter() && can_serve())
        {
            wake_one_waiter();
        }
    }

} // namespace httplib::db
