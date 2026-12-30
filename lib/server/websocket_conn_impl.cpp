#include "websocket_conn_impl.hpp"
#include "http/message.h"
#include "httplib/client/ws_client.hpp"
#include "request_impl.hpp"
#include "util/logging.hpp"
#include "ws_forward_impl.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>
#include <spdlog/spdlog.h>
#include <vector>

namespace httplib::server
{

    websocket_conn_impl::websocket_conn_impl(std::shared_ptr<http_server::impl> server_impl,
                                             httplib::websocket::stream&& stream,
                                             request&& req,
                                             router_impl::ws_handler_entry entry,
                                             std::size_t core_index)

        : server_impl_(std::move(server_impl))
        , req_(std::move(req))
        , entry_(std::move(entry))
        , ws_(std::move(stream))
        , idle_entry_(server_impl_->scheduler_for(core_index))
        , write_mutex_(ws_.get_executor())
        , idle_timeout_(server_impl_->websocket_idle_timeout())
    {
        ws_.set_control_callback(
            [this](httplib::websocket::stream::control_kind)
            {
                note_activity();
            });
    }
    websocket_conn_impl::~websocket_conn_impl() { ws_.set_control_callback(); }

    std::future<boost::system::error_code>
    websocket_conn_impl::send(websocket_message msg)
    {
        return net::co_spawn(
            ws_.get_executor(),
            [this, self = shared_from_this(), msg = std::move(msg)]() -> net::awaitable<boost::system::error_code>
            {
                boost::system::error_code ec;
                co_await async_send(msg, ec);
                co_return ec;
            },
            net::use_future);
    };

    net::awaitable<void>
    websocket_conn_impl::async_send(websocket_message const& msg, boost::system::error_code& ec)
    {
        ec.clear();
        // 已在连接执行器上时不额外 co_spawn：stream 内部已有写锁保证串行。
        if (co_await net::this_coro::executor != ws_.get_executor())
        {
            co_return co_await net::co_spawn(
                ws_.get_executor(),
                [&]() -> net::awaitable<void> { co_await async_send(msg, ec); },
                net::use_awaitable);
        }
        if (!ws_.is_open())
        {
            ec = net::error::make_error_code(net::error::not_connected);
            co_return;
        }
        // 外层锁必须与 async_ping / async_close 共用，保证 send/ping/close
        // 按调用顺序串行：否则 await 挂起期间 close 帧可越过已排队的数据帧。
        auto guard = co_await write_mutex_.lock();
        if (!guard)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        co_await ws_.async_write(msg.view(), msg.is_binary(), ec);
        if (ec)
        {
            co_await async_abort();
        }
    }

    std::future<boost::system::error_code>
    websocket_conn_impl::ping(std::string&& msg)
    {
        return net::co_spawn(
            ws_.get_executor(),
            [this, self = shared_from_this(), msg = std::move(msg)]() -> net::awaitable<boost::system::error_code>
            {
                boost::system::error_code ec;
                co_await async_ping(msg, ec);
                co_return ec;
            },
            net::use_future);
    }
    net::awaitable<void>
    websocket_conn_impl::async_ping(std::string_view msg, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            ws_.get_executor(),
            [&]() -> net::awaitable<void>
            {
                if (!ws_.is_open())
                {
                    ec = net::error::make_error_code(net::error::not_connected);
                    co_return;
                }
                auto guard = co_await write_mutex_.lock();
                if (!guard)
                {
                    ec = net::error::make_error_code(net::error::operation_aborted);
                    co_return;
                }

                co_await ws_.async_ping(msg, ec);
                if (ec)
                {
                    co_await async_abort();
                }
            },
            net::use_awaitable);
    }
    std::future<void>
    websocket_conn_impl::close(std::string_view reason)
    {
        return net::co_spawn(
            ws_.get_executor(),
            [this, self = shared_from_this(), reason = std::string(reason)]() -> net::awaitable<void>
            {
                co_await async_close(reason);
                co_return;
            },
            net::use_future);
    }
    net::awaitable<void>
    websocket_conn_impl::async_close(std::string_view reason)
    {
        co_return co_await net::co_spawn(
            ws_.get_executor(),
            [this, self = shared_from_this(), reason = std::string(reason)]() -> net::awaitable<void>
            {
                boost::system::error_code ec;
                if (!ws_.is_open())
                {
                    ec = net::error::make_error_code(net::error::not_connected);
                    co_return;
                }
                auto guard = co_await write_mutex_.lock();
                if (!guard)
                {
                    ec = net::error::make_error_code(net::error::operation_aborted);
                    co_return;
                }

                using namespace net::experimental::awaitable_operators;
                using namespace std::chrono_literals;

                net::steady_timer timer(co_await net::this_coro::executor);
                timer.expires_after(5s);

                boost::system::error_code timer_ec;
                co_await (ws_.async_close(reason, ec)
                          || timer.async_wait(util::net_awaitable[timer_ec]));

                if (ec && ec != net::error::operation_aborted)
                {
                    LOG_DEBUG(get_logger(), "websocket async_close failed: {}", ec.message());
                }

                co_await async_abort();
            },
            net::use_awaitable);
    }

    std::future<void>
    websocket_conn_impl::abort()
    {
        return net::co_spawn(
            ws_.get_executor(),
            [this, self = shared_from_this()]() -> net::awaitable<void>
            {
                co_await async_abort();
                co_return;
            },
            net::use_future);
    }
    net::awaitable<void>
    websocket_conn_impl::async_abort()
    {
        co_return co_await net::co_spawn(
            ws_.get_executor(),
            [&]() -> net::awaitable<void>
            {
                idle_stopped_ = true;
                ++idle_timeout_token_;
                idle_entry_.cancel();
                if (!ws_.is_open())
                {
                    // 握手尚未完成时 is_open() 仍为 false；此时也必须硬关闭底层
                    // socket，才能打断挂起的 async_accept（例如服务器停机或超时）。
                    boost::system::error_code close_ec;
                    ws_.close(close_ec);
                    co_return;
                }
                // fetch 单次加锁完成查找+取值：先 has() 判断、再另行取值是两次加锁，
                // 中间若有并发 erase() 就会漏判。
                auto state_result = req_.data().fetch<detail::ws_forward_state_ptr>();
                if (state_result)
                {
                    auto state = state_result.value();
                    if (state && state->upstream)
                    {
                        co_await state->upstream->async_abort();
                    }
                    detail::release_upstream_accounting(state);
                }

                boost::system::error_code ec;
                ws_.close(ec);
            },
            net::use_awaitable);
    }

    void
    websocket_conn_impl::note_activity()
    {
        if (idle_stopped_ || idle_timeout_ <= std::chrono::steady_clock::duration::zero())
        {
            return;
        }
        idle_entry_.schedule_after(idle_timeout_, ++idle_timeout_token_);
    }

    // 到期回调在时间轮分片 strand 上执行：切回连接所属核执行器后再访问 idle_* 状态。
    void
    websocket_conn_impl::on_idle_timeout(void* owner, std::uint64_t token)
    {
        auto* self = static_cast<websocket_conn_impl*>(owner);
        auto keep_alive = std::static_pointer_cast<websocket_conn_impl>(self->shared_from_this());
        net::post(self->ws_.get_executor(),
                  [self = std::move(keep_alive), token]() { self->handle_idle_timeout(token); });
    }

    void
    websocket_conn_impl::handle_idle_timeout(std::uint64_t token)
    {
        // token 已过期或连接已停止时，忽略旧的到期通知。
        if (idle_stopped_ || token != idle_timeout_token_)
        {
            return;
        }
        idle_stopped_ = true;
        ++idle_timeout_token_;
        LOG_DEBUG(get_logger(), "websocket idle timeout, closing connection");
        net::co_spawn(
            ws_.get_executor(),
            [self = std::static_pointer_cast<websocket_conn_impl>(shared_from_this())]() -> net::awaitable<void>
            {
                co_await self->async_abort();
                co_return;
            },
            net::detached);
    }

    httplib::net::awaitable<void>
    websocket_conn_impl::run()
    {
        idle_entry_.bind(std::static_pointer_cast<websocket_conn_impl>(shared_from_this()),
                         &websocket_conn_impl::on_idle_timeout);

        // 路由命中判定发生在 session 分叉点，entry 随本对象构造移交；
        // 能被构造出来就必然已有 open/message/close 三个 handler。
        auto& entry = entry_;

        boost::system::error_code ec;
        boost::system::error_code close_ec;
        auto remote_endp = ws_.socket().remote_endpoint(ec);

        // 握手响应写入遵循服务端的写超时；成功或失败后都立即清除过期定时，
        // 避免它继续约束后续 WebSocket 读写（此后由 idle timeout 监管）。
        ws_.expires_after(server_impl_->write_timeout());
        co_await ws_.async_accept(get_impl(req_).get(), ec);
        ws_.expires_never();
        if (ec)
        {
            LOG_ERROR(get_logger(), "websocket handshake failed: {}", ec.message());
            co_return;
        }

        LOG_DEBUG(get_logger(), "websocket new connection: [{}:{}]", remote_endp.address().to_string(), remote_endp.port());

        bool open_failed = false;
        try
        {
            co_await entry.open_handler(weak_from_this());
        }
        catch (std::exception const& e)
        {
            LOG_ERROR(get_logger(), "websocket open handler failed: {}", e.what());
            close_ec = net::error::make_error_code(net::error::operation_aborted);
            open_failed = true;
        }

        if (!open_failed)
        {
            note_activity();
            for (;;)
            {
                // 一次底层读解出当前缓冲中所有完整帧，逐条立即交给 handler。
                // 回调执行期开合批：handler 里的 send 先攒进 buffer，整批处理完
                // （或单批超过 64KB）再落地；下一轮阻塞读之前必定已经 flush，
                // 不引入等待窗口。
                std::vector<httplib::websocket::batch_message> batch;
                co_await ws_.async_read_batch(batch, ec);
                if (!batch.empty())
                {
                    ws_.begin_batch();
                    for (auto& item : batch)
                    {
                        note_activity();
                        websocket_message msg(std::move(item.data), item.binary);
                        try
                        {
                            co_await entry.message_handler(weak_from_this(), std::move(msg));
                        }
                        catch (std::exception const& e)
                        {
                            LOG_ERROR(get_logger(), "websocket message handler failed: {}", e.what());
                        }
                    }
                    ws_.end_batch();
                    boost::system::error_code flush_ec;
                    auto guard = co_await write_mutex_.lock();
                    if (!guard)
                    {
                        flush_ec = net::error::make_error_code(net::error::operation_aborted);
                    }
                    else
                    {
                        co_await ws_.flush_batch(flush_ec);
                    }
                    if (flush_ec && !ec)
                    {
                        ec = flush_ec;
                    }
                }
                if (ec)
                {
                    close_ec = ec;
                    LOG_DEBUG(get_logger(),
                              "websocket disconnect: [{}:{}] what: {}",
                              remote_endp.address().to_string(),
                              remote_endp.port(),
                              ec.message());
                    break;
                }
            }
        }

        co_await async_abort();
        try
        {
            co_await entry.close_handler(weak_from_this(), close_ec);
        }
        catch (std::exception const& e)
        {
            LOG_ERROR(get_logger(), "websocket close handler failed: {}", e.what());
        }
    }

    spdlog::logger*
    websocket_conn_impl::get_logger() const
    {
        return server_impl_->get_logger();
    }

} // namespace httplib::server
