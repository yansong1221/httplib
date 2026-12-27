#include "websocket_conn_impl.hpp"
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "http/message.h"
#include "httplib/client/ws_client.hpp"
#include "request_impl.hpp"
#include "response_impl.hpp"
#include "ws_forward_impl.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>
#include <spdlog/spdlog.h>

namespace httplib::server
{

    websocket_conn_impl::websocket_conn_impl(std::shared_ptr<http_server::impl> server_impl,
                                             httplib::detail::websocket_stream&& stream,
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
        ws_.control_callback(
            [this](websocket::frame_type type, beast::string_view)
            {
                if (type == websocket::frame_type::ping || type == websocket::frame_type::pong)
                {
                    note_activity();
                }
            });
    }
    websocket_conn_impl::~websocket_conn_impl() { ws_.control_callback(); }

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
                if (msg.is_binary())
                {
                    ws_.binary(true);
                }
                else
                {
                    ws_.text(true);
                }
                co_await ws_.async_write(net::buffer(msg.view()), util::net_awaitable[ec]);
                if (ec)
                {
                    co_await async_abort();
                }
            },
            net::use_awaitable);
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

                co_await ws_.async_ping(beast::websocket::ping_data(msg), util::net_awaitable[ec]);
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
                websocket::close_reason cr(std::move(reason));
                co_await (ws_.async_close(cr, util::net_awaitable[ec])
                          || timer.async_wait(util::net_awaitable[timer_ec]));

                if (ec && ec != net::error::operation_aborted)
                {
                    get_logger()->debug("websocket async_close failed: {}", ec.message());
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
        get_logger()->debug("websocket idle timeout, closing connection");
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

        ws_.set_option(websocket::permessage_deflate {});

        // 握手响应写入遵循服务端的写超时；成功或失败后都立即清除过期定时，
        // 避免它继续约束后续 WebSocket 读写（此后由 idle timeout 监管）。
        ws_.expires_after(server_impl_->write_timeout());
        {
            // 握手响应仍由 Beast WebSocket 生成，过渡期把私有消息转为 Beast 请求。
            auto const& msg = get_impl(req_).get();
            boost::beast::http::request<boost::beast::http::empty_body> handshake;
            handshake.method_string(beast::string_view(msg.method_string().data(), msg.method_string().size()));
            handshake.target(beast::string_view(msg.target().data(), msg.target().size()));
            handshake.version(msg.version());
            for (auto it = msg.begin(), last = msg.end(); it != last; ++it)
            {
                auto const name = it->name_string();
                auto const value = it->value();
                handshake.insert(beast::string_view(name.data(), name.size()),
                                 beast::string_view(value.data(), value.size()));
            }
            co_await ws_.async_accept(handshake, util::net_awaitable[ec]);
        }
        ws_.expires_never();
        if (ec)
        {
            get_logger()->error("websocket handshake failed: {}", ec.message());
            co_return;
        }

        get_logger()->debug("websocket new connection: [{}:{}]", remote_endp.address().to_string(), remote_endp.port());

        bool open_failed = false;
        try
        {
            co_await entry.open_handler(weak_from_this());
        }
        catch (std::exception const& e)
        {
            get_logger()->error("websocket open handler failed: {}", e.what());
            close_ec = net::error::make_error_code(net::error::operation_aborted);
            open_failed = true;
        }

        if (!open_failed)
        {
            note_activity();
            for (;;)
            {
                websocket_message msg;
                auto dyn = net::dynamic_buffer(msg.data());
                co_await ws_.async_read(dyn, util::net_awaitable[ec]);
                if (ec)
                {
                    close_ec = ec;
                    get_logger()->debug("websocket disconnect: [{}:{}] what: {}",
                                        remote_endp.address().to_string(),
                                        remote_endp.port(),
                                        ec.message());
                    break;
                }
                note_activity();
                msg.set_binary(ws_.got_binary());
                try
                {
                    co_await entry.message_handler(weak_from_this(), std::move(msg));
                }
                catch (std::exception const& e)
                {
                    get_logger()->error("websocket message handler failed: {}", e.what());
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
            get_logger()->error("websocket close handler failed: {}", e.what());
        }
    }

    std::shared_ptr<spdlog::logger>
    websocket_conn_impl::get_logger() const
    {
        return server_impl_->shared_logger();
    }

} // namespace httplib::server
