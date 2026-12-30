#include "ws_forward_impl.h"
#include "httplib/client/ws_client.hpp"
#include "httplib/util/misc.hpp"
#include "proxy_util.hpp"
#include "server_impl.h"
#include "util/logging.hpp"

namespace httplib::server::detail
{

    ws_forward_context::ws_forward_context(std::string prefix,
                                           std::shared_ptr<upstream_provider> provider,
                                           http_server::ws_interceptor_factory factory,
                                           std::shared_ptr<http_server::impl> ser)
        : prefix_(std::move(prefix))
        , provider_(std::move(provider))
        , factory_(std::move(factory))
        , ser_(std::move(ser))
    {
    }

    net::awaitable<void>
    ws_forward_context::run(websocket_conn::weak_ptr wp)
    {
        auto conn = wp.lock();
        if (!conn)
        {
            co_return;
        }

        if (!co_await prepare_upstream(*conn))
        {
            co_return;
        }

        request& req = conn->http_request();
        if (interceptor_)
        {
            co_await interceptor_->on_upstream_request(req, upstream_headers_, upstream_.url);
        }

        auto upstream = std::make_shared<client::ws_client>(conn->get_executor(),
                                                            upstream_.host,
                                                            upstream_.port,
                                                            upstream_.ssl ? url::scheme::tls : url::scheme::plain);
        upstream->set_logger(ser_->shared_logger());

        boost::system::error_code ec;
        co_await upstream->async_run(
            upstream_.target_path,
            upstream_headers_,
            [conn = websocket_conn::weak_ptr(conn),
             interceptor = interceptor_](websocket_message msg) -> net::awaitable<void>
            {
                if (interceptor)
                {
                    co_await interceptor->on_upstream_recv(msg.view(), msg.is_binary());
                }
                if (auto c = conn.lock())
                {
                    c->send(std::move(msg));
                }
                co_return;
            },
            [conn = websocket_conn::weak_ptr(conn)](boost::system::error_code) -> net::awaitable<void>
            {
                if (auto c = conn.lock())
                {
                    c->close();
                }
                co_return;
            },
            ec);

        if (ec)
        {
            LOG_TRACE(get_logger(), "[ws-forward] upstream connect failed: {}", ec.message());
            if (lease_)
            {
                lease_->failure(ec);
            }
            conn->close(ec.message());
            co_return;
        }

        // Ticket providers already hold a ticket from prepare_upstream(); legacy
        // providers are accounted at the old point, after a successful handshake.
        if (lease_)
        {
            lease_->start_legacy();
            lease_->success();
        }

        auto state = std::make_shared<ws_forward_state>();
        state->upstream = std::move(upstream);
        state->interceptor = std::move(interceptor_);
        state->lease = std::move(lease_);
        req.data().store<ws_forward_state_ptr>(std::move(state));
    }

    net::awaitable<bool>
    ws_forward_context::prepare_upstream(websocket_conn& conn)
    {
        request& req = conn.http_request();

        interceptor_ = factory_ ? factory_(req) : nullptr;

        auto result = co_await resolve_upstream(provider_, req, prefix_, true);
        if (result.rc == upstream_resolve_rc::no_target)
        {
            LOG_WARN(get_logger(), "[ws-forward] provider is null");
            conn.close("resolver failed");
            co_return false;
        }

        // Acquire the ticket before the handshake so a connect failure marks the
        // selected backend, and a bad URL still releases/re-arms it.
        if (provider_ && !result.value.raw_url.empty())
        {
            lease_ = std::make_shared<upstream_lease>(provider_, result.value.raw_url, result.ticket);
            lease_->begin();
        }

        if (result.rc == upstream_resolve_rc::bad_url)
        {
            LOG_WARN(get_logger(), "[ws-forward] invalid upstream url: {}", result.value.raw_url);
            conn.close("bad upstream");
            co_return false;
        }

        upstream_ = std::move(result.value);

        LOG_DEBUG(get_logger(), "[ws-forward] {} -> {}", req.target(), upstream_.url);

        // req.base() 只是请求头的借用视图，直接赋值会让 upstream_headers_ 也变成
        // 借用视图，后面 erase/set 就会就地改写下游请求自己的头。要的是独立副本。
        upstream_headers_.clear();
        upstream_headers_.merge(req.base());
        upstream_headers_.erase(http::field::host);
        upstream_headers_.erase(http::field::sec_websocket_key);
        upstream_headers_.erase(http::field::sec_websocket_accept);
        upstream_headers_.erase(http::field::sec_websocket_version);
        upstream_headers_.erase(http::field::upgrade);
        upstream_headers_.erase(http::field::connection);
        upstream_headers_.set(http::field::host,
                              url::make_host_value(upstream_.host,
                                                   upstream_.port,
                                                   upstream_.ssl ? url::scheme::tls : url::scheme::plain));

        co_return true;
    }

    net::awaitable<void>
    ws_forward_context::send_to_upstream(websocket_conn::weak_ptr wp, websocket_message const& msg)
    {
        auto conn = wp.lock();
        if (!conn)
        {
            co_return;
        }

        request& req = conn->http_request();
        // fetch 单次加锁完成查找+取值：先 has() 判断、再另行取值是两次加锁，
        // 中间若有并发 erase() 就会漏判。
        auto state_result = req.data().fetch<ws_forward_state_ptr>();
        if (!state_result)
        {
            conn->close();
            co_return;
        }

        auto state = state_result.value();
        if (!state || !state->upstream)
        {
            conn->close();
            co_return;
        }

        if (state->interceptor)
        {
            co_await state->interceptor->on_upstream_send(msg.view(), msg.is_binary());
        }

        boost::system::error_code ec;
        co_await state->upstream->async_send(msg, ec);
        if (ec)
        {
            if (state->lease)
            {
                state->lease->failure(ec);
            }
            conn->close();
        }
    }

    net::awaitable<void>
    ws_forward_context::close_upstream(websocket_conn::weak_ptr wp)
    {
        auto conn = wp.lock();
        if (!conn)
        {
            co_return;
        }

        request& req = conn->http_request();
        // 同上：单次加锁，避免 has() 与取值之间被并发 erase() 打断。
        auto state_result = req.data().fetch<ws_forward_state_ptr>();
        if (!state_result)
        {
            co_return;
        }

        auto state = state_result.value();
        if (state && state->upstream)
        {
            co_await state->upstream->async_close();
        }
        release_upstream_accounting(state);
    }

    spdlog::logger*
    ws_forward_context::get_logger() const
    {
        return ser_->get_logger();
    }

} // namespace httplib::server::detail
