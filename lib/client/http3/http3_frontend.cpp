#include "http3_frontend.hpp"
#include "client/http3/http3_exchange.hpp"
#include "httplib/client/error.hpp"
#include "httplib/url/scheme.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <algorithm>
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/ip/udp.hpp>
#include <chrono>
#include <cstdint>
#include <spdlog/spdlog.h>
#include <vector>
#ifdef HTTPLIB_ENABLED_SSL
#include <boost/asio/ssl.hpp>
#include <openssl/ssl.h>
#endif

namespace httplib::client
{
    namespace
    {
        using httplib::http::http3_bridge;
        using httplib::http::http3_now_ns;

        boost::system::error_code
        protocol_error() noexcept
        {
            return make_error_code(boost::system::errc::protocol_error);
        }

#ifdef HTTPLIB_ENABLED_SSL
        /// 客户端 QUIC 用的 SSL_CTX：验证策略与 CA 与 TCP/TLS 路径一致，另强制 TLS 1.3。
        std::shared_ptr<ssl::context>
        make_client_ssl_context(client_config const& config)
        {
            unsigned long const options
                = ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::single_dh_use;
            auto ctx = std::make_shared<ssl::context>(ssl::context::sslv23);
            ctx->set_options(options);
            SSL_CTX_set_min_proto_version(ctx->native_handle(), TLS1_3_VERSION);
            bool const verify = config.verify_ssl.load();
            ctx->set_verify_mode(verify ? ssl::verify_peer : ssl::verify_none);
            if (verify)
            {
                auto const ca = config.ca_cert.load();
                if (ca && !ca->empty())
                {
                    ctx->add_certificate_authority(net::const_buffer(ca->data(), ca->size()));
                }
                else
                {
                    ctx->set_default_verify_paths();
                }
            }
            return ctx;
        }
#endif
    } // namespace

    http3_frontend::http3_frontend(std::shared_ptr<quic_connection> connection)
        : client_frontend_base(std::move(connection))
        , handshake_event_(connection_->executor())
        , loop_done_event_(connection_->executor())
        , wake_timer_(connection_->executor())
    {
    }

    http3_frontend::~http3_frontend() = default;

    bool
    http3_frontend::is_open() const
    {
        return session_active_ && connection_->is_open();
    }

    bool
    http3_frontend::has_active_session() const
    {
        return live_writers_.load() != 0 || active_exchanges_.load() != 0;
    }

    net::awaitable<void>
    http3_frontend::async_close()
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        close_session(net::error::make_error_code(net::error::operation_aborted));
        co_await wait_loop_idle();
    }

    net::awaitable<std::shared_ptr<client_exchange>>
    http3_frontend::begin_exchange(std::shared_ptr<void> /*writer_token*/, boost::system::error_code& ec)
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        ec.clear();
        co_await ensure_session(ec);
        if (ec)
        {
            co_return nullptr;
        }
        auto exchange = std::make_shared<http3_exchange>(shared_from_this(), config_, connection_->executor());
        exchanges_[exchange.get()] = exchange;
        ++active_exchanges_;
        co_return exchange;
    }

    net::awaitable<void>
    http3_frontend::ensure_session(boost::system::error_code& ec)
    {
        ec.clear();
        if (session_active_ && bridge_ && !bridge_->dead() && bridge_->http_ready())
        {
            co_return;
        }
        if (auto attempt = connecting_)
        {
            (void)co_await attempt->done.wait();
            ec = attempt->ec;
            co_return;
        }
        auto attempt = std::make_shared<connect_attempt>(connection_->executor());
        connecting_ = attempt;
        co_await start_session(attempt->ec);
        if (connecting_ == attempt)
        {
            connecting_.reset();
        }
        auto const err = attempt->ec;
        (void)attempt->done.notify_all();
        ec = err;
    }

    net::awaitable<void>
    http3_frontend::wait_loop_idle()
    {
        while (loop_running_)
        {
            auto const result = co_await loop_done_event_.wait();
            if (result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                break;
            }
        }
    }

    net::awaitable<void>
    http3_frontend::start_session(boost::system::error_code& ec)
    {
        ec.clear();
        co_await wait_loop_idle();

#ifndef HTTPLIB_ENABLED_SSL
        // QUIC 运行在 TLS 1.3 上；库未启用 SSL 时该协议不可用（CMake 层面 HTTP3
        // 已强制 SSL，这里仅为防御）。
        ec = make_error_code(boost::system::errc::protocol_not_supported);
        co_return;
#else
        co_await connection_->co_connect(ec);
        if (ec)
        {
            co_return;
        }

        auto ssl_ctx = make_client_ssl_context(*config_);

        auto bridge
            = std::make_unique<http3_bridge>(http3_bridge::role::client, static_cast<http3_bridge::host&>(*this));
        boost::system::error_code local_ec;
        auto const local = connection_->socket()->local_endpoint(local_ec);
        if (local_ec)
        {
            ec = local_ec;
            connection_->close_on_strand();
            co_return;
        }
        auto const& remote = connection_->remote_endpoint();
        if (!bridge->init_client(ssl_ctx->native_handle(),
                                 connection_->host(),
                                 local.data(),
                                 local.size(),
                                 remote.data(),
                                 remote.size()))
        {
            ec = protocol_error();
            connection_->close_on_strand();
            co_return;
        }
        bridge_ = std::move(bridge);

        ++generation_;
        session_active_ = true;
        loop_running_ = true;
        flush_requested_ = true;
        handshake_event_.reset();

        auto self = shared_from_this();
        auto const gen = generation_;
        net::co_spawn(
            connection_->executor(),
            [self, gen]() -> net::awaitable<void> { co_await self->run_loop(gen); },
            net::detached);
        wake_writer();

        // 等待 QUIC/TLS 握手完成且 HTTP/3 会话就绪；期间由 run_loop 驱动收发。
        auto const timeout = config_->timeout.load();
        for (;;)
        {
            if (!session_active_ || !bridge_)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (bridge_->dead())
            {
                ec = protocol_error();
                co_return;
            }
            if (bridge_->handshake_complete() && bridge_->http_ready())
            {
                co_return;
            }
            auto const result = co_await handshake_event_.wait_for(timeout);
            if (result != httplib::util::async_event::wait_result::notified)
            {
                ec = result == httplib::util::async_event::wait_result::timed_out
                         ? boost::system::errc::make_error_code(boost::system::errc::timed_out)
                         : net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
        }
#endif
    }

    net::awaitable<void>
    http3_frontend::run_loop(std::uint64_t generation)
    {
        boost::system::error_code ec;
        try
        {
            ec = co_await loop_body(generation);
        }
        catch (std::exception const& ex)
        {
            config_->get_logger()->warn("http3 loop exception: {}", ex.what());
            ec = net::error::make_error_code(net::error::operation_aborted);
        }
        catch (...)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
        }
        finish_loop(generation, ec);
    }

    net::awaitable<boost::system::error_code>
    http3_frontend::loop_body(std::uint64_t generation)
    {
        using namespace net::experimental::awaitable_operators;

        std::array<unsigned char, 65536> buffer {};
        for (;;)
        {
            if (!session_active_ || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
            if (flush_requested_)
            {
                flush_requested_ = false;
                if (bridge_ && !bridge_->dead())
                {
                    bridge_->flush(http3_now_ns());
                }
            }
            if (bridge_ && bridge_->dead())
            {
                co_return protocol_error();
            }
            auto* sock = connection_->socket();
            if (!sock || !sock->is_open())
            {
                co_return net::error::make_error_code(net::error::not_connected);
            }

            auto const now = http3_now_ns();
            auto const expiry = bridge_ ? bridge_->next_expiry() : UINT64_MAX;
            auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::hours(24));
            if (expiry != UINT64_MAX)
            {
                if (expiry <= now)
                {
                    if (bridge_ && !bridge_->handle_expiry(now))
                    {
                        co_return protocol_error();
                    }
                    if (bridge_ && !bridge_->dead())
                    {
                        bridge_->flush(now);
                    }
                    continue;
                }
                delay = (std::min)(std::chrono::nanoseconds(expiry - now),
                                   std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::hours(24)));
            }
            wake_timer_.expires_after(std::chrono::duration_cast<net::steady_timer::duration>(delay));

            boost::system::error_code recv_ec;
            boost::system::error_code timer_ec;
            auto const winner = co_await (sock->async_receive(net::buffer(buffer), util::net_awaitable[recv_ec])
                                          || wake_timer_.async_wait(util::net_awaitable[timer_ec]));
            if (!session_active_ || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
            if (winner.index() != 0)
            {
                // 唤醒（flush 请求、QUIC 定时器到期或停机）；回到循环顶部重新评估。
                continue;
            }
            if (recv_ec)
            {
                if (recv_ec == net::error::operation_aborted)
                {
                    co_return recv_ec;
                }
                // 首个 ICMP 端口不可达会以 connection_reset/refused 浮现在 UDP
                // connected socket 上：轮转到下一个解析端点（Happy Eyeballs 简化版），
                // 其余瞬时错误交给 QUIC 超时判定连接死亡。
                if ((recv_ec == net::error::connection_reset || recv_ec == net::error::connection_refused)
                    && co_await connection_->co_rotate_endpoint())
                {
                    continue;
                }
                config_->get_logger()->trace("http3 udp receive error: {}", recv_ec.message());
                continue;
            }
            auto const n = std::get<0>(winner);
            if (n == 0 || !bridge_)
            {
                continue;
            }
            auto const ts = http3_now_ns();
            if (!bridge_->receive(buffer.data(), n, ts))
            {
                co_return protocol_error();
            }
            if (!bridge_->dead())
            {
                bridge_->flush(ts);
            }
            if (bridge_->dead())
            {
                co_return protocol_error();
            }
        }
    }

    void
    http3_frontend::finish_loop(std::uint64_t generation, boost::system::error_code ec)
    {
        loop_running_ = false;
        if (generation == generation_ && session_active_)
        {
            close_session(ec ? ec : net::error::make_error_code(net::error::operation_aborted));
        }
        (void)loop_done_event_.notify_all();
    }

    void
    http3_frontend::close_session(boost::system::error_code ec)
    {
        if (!session_active_)
        {
            return;
        }
        session_active_ = false;
        flush_requested_ = false;

        std::vector<std::shared_ptr<http3_exchange>> to_fail;
        to_fail.reserve(exchanges_.size());
        for (auto& entry : exchanges_)
        {
            if (auto exchange = entry.second.lock())
            {
                to_fail.push_back(std::move(exchange));
            }
        }
        exchanges_.clear();
        streams_.clear();

        bridge_.reset();
        connection_->close_on_strand();

        auto const fail_ec = ec ? ec : net::error::make_error_code(net::error::operation_aborted);
        for (auto& exchange : to_fail)
        {
            exchange->on_connection_closed(fail_ec);
        }
        (void)handshake_event_.notify_all();
    }

    net::awaitable<void>
    http3_frontend::reset_session_for_retry()
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        close_session(net::error::make_error_code(net::error::connection_aborted));
        co_await wait_loop_idle();
    }

    std::int64_t
    http3_frontend::submit_request(http3_exchange& ex,
                                   httplib::http::request_message const& msg,
                                   bool headers_only,
                                   boost::system::error_code& ec)
    {
        ec.clear();
        if (!session_active_ || !bridge_ || !bridge_->http_ready() || bridge_->dead())
        {
            ec = net::error::make_error_code(net::error::not_connected);
            return 0;
        }
        auto const stream_id = bridge_->open_bidi_stream();
        if (stream_id < 0)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::resource_unavailable_try_again);
            return 0;
        }
        auto const scheme_text
            = connection_->scheme() == url::scheme::tls ? std::string_view("https") : std::string_view("http");
        if (!bridge_->submit_request(stream_id, msg, scheme_text, connection_->host_value(), headers_only))
        {
            ec = protocol_error();
            return 0;
        }
        auto self = ex.shared_from_this();
        streams_[stream_id] = self;
        exchanges_[self.get()] = self;
        wake_writer();
        return stream_id;
    }

    void
    http3_frontend::wake_writer() noexcept
    {
        flush_requested_ = true;
        (void)wake_timer_.cancel();
    }

    void
    http3_frontend::resume_stream_data(std::int64_t stream_id) noexcept
    {
        if (!session_active_ || !bridge_)
        {
            return;
        }
        (void)bridge_->resume_stream(stream_id);
        wake_writer();
    }

    void
    http3_frontend::consume_response_data(std::int64_t stream_id, std::size_t n, bool stream_closed) noexcept
    {
        if (!session_active_ || !bridge_ || n == 0)
        {
            return;
        }
        if (stream_closed)
        {
            (void)bridge_->consume_connection_data(n);
        }
        else
        {
            (void)bridge_->consume_stream_data(stream_id, n);
        }
        wake_writer();
    }

    void
    http3_frontend::consume_connection_data(std::size_t n) noexcept
    {
        if (!session_active_ || !bridge_ || n == 0)
        {
            return;
        }
        (void)bridge_->consume_connection_data(n);
        wake_writer();
    }

    void
    http3_frontend::reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept
    {
        if (!session_active_ || !bridge_)
        {
            return;
        }
        (void)bridge_->reset_stream(stream_id, error_code);
        wake_writer();
    }

    void
    http3_frontend::unregister_exchange(http3_exchange* ex, std::int64_t stream_id) noexcept
    {
        exchanges_.erase(ex);
        if (stream_id >= 0)
        {
            auto it = streams_.find(stream_id);
            if (it != streams_.end())
            {
                auto locked = it->second.lock();
                if (!locked || locked.get() == ex)
                {
                    streams_.erase(it);
                }
            }
        }
    }

    void
    http3_frontend::release_exchange_accounting() noexcept
    {
        std::size_t current = active_exchanges_.load();
        while (current > 0 && !active_exchanges_.compare_exchange_weak(current, current - 1)) {}
    }

    // =============================================================================
    // http3_bridge::host
    // =============================================================================

    void
    http3_frontend::on_send_packet(unsigned char const* data, std::size_t len)
    {
        auto* sock = connection_->socket();
        if (!sock || !sock->is_open() || data == nullptr || len == 0)
        {
            return;
        }
        // 异步发送的数据缓冲必须活到完成回调；QUIC 容忍数据报重排，无需串行等待。
        auto buf = std::make_shared<std::vector<unsigned char>>(data, data + len);
        sock->async_send_to(net::buffer(*buf),
                            connection_->remote_endpoint(),
                            [buf](boost::system::error_code const&, std::size_t) { (void)buf; });
    }

    void
    http3_frontend::on_handshake_complete()
    {
        (void)handshake_event_.notify_all();
    }

    void
    http3_frontend::on_headers_begin(std::int64_t stream_id, bool /*trailers*/)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_headers_begin();
        }
    }

    void
    http3_frontend::on_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool /*trailers*/)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_header(name, value);
        }
    }

    void
    http3_frontend::on_headers_complete(std::int64_t stream_id, bool /*trailers*/, bool end_stream)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_headers_complete(end_stream);
        }
    }

    void
    http3_frontend::on_data(std::int64_t stream_id, unsigned char const* data, std::size_t len)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_data(data, len);
        }
        else
        {
            consume_connection_data(len);
        }
    }

    void
    http3_frontend::on_end_stream(std::int64_t stream_id)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_end_stream();
        }
    }

    void
    http3_frontend::on_stream_close(std::int64_t stream_id, std::uint64_t error_code)
    {
        auto it = streams_.find(stream_id);
        std::shared_ptr<http3_exchange> exchange;
        if (it != streams_.end())
        {
            exchange = it->second.lock();
            streams_.erase(it);
        }
        if (exchange)
        {
            exchange->on_stream_closed(error_code);
        }
    }

    void
    http3_frontend::on_stream_reset(std::int64_t stream_id, std::uint64_t error_code)
    {
        // 对端中止了响应方向；与流关闭同等对待，让等待者立刻拿到错误。
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_stream_closed(error_code);
        }
    }

    void
    http3_frontend::on_stream_stop_sending(std::int64_t /*stream_id*/, std::uint64_t /*error_code*/)
    {
        // 本端主动停止读取（cancel 路径），exchange 已自行中止，无需处理。
    }

    std::ptrdiff_t
    http3_frontend::on_read_stream_data_direct(std::int64_t stream_id,
                                               unsigned char const** data,
                                               std::size_t length,
                                               std::uint32_t* flags,
                                               std::shared_ptr<void>& owner)
    {
        if (auto exchange = find_stream(stream_id))
        {
            return exchange->on_read_request_data_direct(length, data, flags, owner);
        }
        *flags |= http3_bridge::data_flag_eof;
        return 0;
    }

    void
    http3_frontend::on_direct_bytes_queued(std::int64_t stream_id, std::size_t len)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_direct_bytes_queued(len);
        }
    }

    void
    http3_frontend::on_direct_bytes_written(std::int64_t stream_id, std::size_t len)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_direct_bytes_written(len);
        }
    }

    void
    http3_frontend::on_stream_data_acked(std::int64_t /*stream_id*/, std::size_t /*len*/)
    {
    }

    void
    http3_frontend::on_add_connection_id(unsigned char const* /*cid*/, std::size_t /*len*/)
    {
    }

    void
    http3_frontend::on_remove_connection_id(unsigned char const* /*cid*/, std::size_t /*len*/)
    {
    }

    void
    http3_frontend::on_connection_closed()
    {
        // 桥接器已失效：唤醒等待握手的协程与主循环，由主循环收尾关闭会话。
        (void)handshake_event_.notify_all();
        wake_writer();
    }

    std::shared_ptr<http3_exchange>
    http3_frontend::find_stream(std::int64_t stream_id)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end())
        {
            return nullptr;
        }
        auto exchange = it->second.lock();
        if (!exchange)
        {
            streams_.erase(it);
        }
        return exchange;
    }
} // namespace httplib::client
