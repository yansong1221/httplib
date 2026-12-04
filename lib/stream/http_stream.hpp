#pragma once
#include "httplib/config.hpp"
#include <cstddef>
#include <variant>
#ifdef HTTPLIB_ENABLED_SSL
#include "ssl_stream.hpp"
#include <boost/asio/ssl/host_name_verification.hpp>
#endif
#include "beast_alias.hpp"
#include "boost/asio/use_awaitable.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/basic_stream.hpp>
#include <boost/system/result.hpp>

namespace httplib
{

    class http_stream
    {
      public:
        using plain_stream = beast::basic_stream<net::ip::tcp, net::any_io_executor, beast::simple_rate_policy>;
#ifdef HTTPLIB_ENABLED_SSL
        using tls_stream = ssl_stream<plain_stream>;
        using stream_t = std::variant<plain_stream, tls_stream>;
#else
        using stream_t = std::variant<plain_stream>;
#endif

      public:
        using executor_type = plain_stream::executor_type;

        executor_type
        get_executor()
        {
            return std::visit([&](auto& t) mutable { return t.get_executor(); }, stream_);
        }
        auto&
        socket()
        {
            return std::visit([&](auto& t) mutable -> auto& { return beast::get_lowest_layer(t).socket(); }, stream_);
        }
        auto const&
        socket() const
        {
            return std::visit([&](auto& t) mutable -> auto const& { return beast::get_lowest_layer(t).socket(); },
                              stream_);
        }
        template <typename MutableBufferSequence, typename ReadHandler>
        auto
        async_read_some(MutableBufferSequence const& buffers, ReadHandler&& handler)
        {
            return std::visit([&, handler = std::forward<ReadHandler>(handler)](auto& t) mutable
                              { return t.async_read_some(buffers, std::forward<ReadHandler>(handler)); },
                              stream_);
        }
        template <typename ConstBufferSequence, typename WriteHandler>
        auto
        async_write_some(ConstBufferSequence const& buffers, WriteHandler&& handler)
        {
            return std::visit([&, handler = std::forward<WriteHandler>(handler)](auto& t) mutable
                              { return t.async_write_some(buffers, std::forward<WriteHandler>(handler)); },
                              stream_);
        }

        bool
        is_open() const
        {
            return socket().is_open();
        }

        /**
         * \brief 非阻塞探测对端是否仍存活（TCP 层 FIN/RST 检测）。
         * \details 对空闲连接用 MSG_PEEK 试读 1 字节：返回 0 表示对端已关闭，
         * 返回 would_block 表示无数据但连接仍在。TLS 下同样能检测 TCP 层断开，
         * 但检测不到仅发送了 close_notify 而未关闭 TCP 的对端。
         * 探测用 non_blocking 模式完成，返回前恢复 socket 原有模式。
         */
        bool
        is_peer_alive(boost::system::error_code& ec)
        {
            auto& sock = socket();
            boost::system::error_code local_ec;
            bool was_non_blocking = false;
            try
            {
                was_non_blocking = sock.non_blocking();
            }
            catch (boost::system::system_error const& e)
            {
                ec = e.code();
                return false;
            }

            sock.non_blocking(true, local_ec);
            if (local_ec)
            {
                ec = local_ec;
                return false;
            }

            char c;
            auto n = sock.receive(net::buffer(&c, 1), net::socket_base::message_peek, local_ec);
            auto const peek_ec = local_ec;

            boost::system::error_code restore_ec;
            sock.non_blocking(was_non_blocking, restore_ec);

            if (peek_ec)
            {
                ec = peek_ec;
                return peek_ec == net::error::would_block || peek_ec == net::error::try_again;
            }
            ec = restore_ec;
            return n > 0;
        }

        void
        expires_after(net::steady_timer::duration const& expiry_time)
        {
            return std::visit([&](auto& t) { beast::get_lowest_layer(t).expires_after(expiry_time); }, stream_);
        }
        void
        expires_at(net::steady_timer::time_point const& expiry_time)
        {
            return std::visit([&](auto& t) { beast::get_lowest_layer(t).expires_at(expiry_time); }, stream_);
        }
        void
        expires_never()
        {
            return std::visit([&](auto& t) { beast::get_lowest_layer(t).expires_never(); }, stream_);
        }

        auto&
        rate_policy() & noexcept
        {
            return std::visit([&](auto& t) mutable -> auto& { return beast::get_lowest_layer(t).rate_policy(); },
                              stream_);
        }
        auto&
        rate_policy() const& noexcept
        {
            return std::visit([&](auto& t) -> auto& { return beast::get_lowest_layer(t).rate_policy(); }, stream_);
        }

        void
        shutdown(net::socket_base::shutdown_type what, boost::system::error_code& ec)
        {
            socket().shutdown(what, ec);
        }
        /**
         * \brief 立即释放底层 socket。
         * \details 先 shutdown(SD_SEND) 把已入队的数据连同 FIN 发出去，再 close()。
         * 这里刻意 **不** 调用 shutdown(SD_RECEIVE)：接收方向一旦被 shutdown，
         * 对端随后再发来的数据（例如 lazy handler 没有消费的请求体）在 Windows 上
         * 会直接触发 RST，把还没被对端读走的响应一起冲掉，客户端表现为
         * WSAECONNRESET / 10054。
         */
        void
        close(boost::system::error_code& ec)
        {
            socket().shutdown(net::socket_base::shutdown_type::shutdown_send, ec);
            boost::system::error_code close_ec;
            socket().close(close_ec);
            if (!ec)
            {
                ec = close_ec;
            }
        }

        /**
         * \brief 优雅收尾：TLS 下先发送 close_notify 并限时等待对端回包，
         * 再半关闭并释放底层 socket；plain 连接等价于 close()。
         * \details 仅用于“主动结束连接且希望对端看到干净 EOF”的正常路径
         * （如服务端写完整响应后按 Connection: close 收场）。
         * 超时或对端不回包时自动降级为硬关闭，不会无限等待。
         * \param timeout close_notify 握手的最长等待时间。
         */
        net::awaitable<void>
        async_close(net::steady_timer::duration timeout = std::chrono::milliseconds(500))
        {
            boost::system::error_code ec;
            co_await std::visit(
                [&](auto& t) -> net::awaitable<void>
                {
                    using stream_type = std::decay_t<decltype(t)>;
#ifdef HTTPLIB_ENABLED_SSL
                    if constexpr (std::is_same_v<stream_type, tls_stream>)
                    {
                        beast::get_lowest_layer(t).expires_after(timeout);
                        co_await t.async_shutdown(util::net_awaitable[ec]);
                    }
#endif
                    co_return;
                },
                stream_);
            close(ec);
        }

        template <typename EndPoints>
        net::awaitable<void>
        async_connect(EndPoints&& endpoints, boost::system::error_code& ec)
        {
            co_await std::visit(
                [&](auto& t) -> net::awaitable<void>
                {
                    using stream_type = std::decay_t<decltype(t)>;
#ifdef HTTPLIB_ENABLED_SSL
                    if constexpr (std::is_same_v<stream_type, http_stream::tls_stream>)
                    {
                        co_await t.next_layer().async_connect(endpoints, util::net_awaitable[ec]);
                        if (ec)
                            co_return;
                        co_await t.async_handshake(ssl::stream_base::client, util::net_awaitable[ec]);
                        co_return;
                    }
#endif
                    if constexpr (std::is_same_v<stream_type, http_stream::plain_stream>)
                    {
                        co_await t.async_connect(endpoints, util::net_awaitable[ec]);
                    }
                },
                stream_);

            if (!ec)
            {
                socket().set_option(net::socket_base::reuse_address(true));
                socket().set_option(net::ip::tcp::no_delay(true));
                socket().set_option(net::socket_base::keep_alive(true));
            }
        }

        auto&&
        release()
        {
            return std::move(stream_);
        }

        /// Whether this stream carries a TLS layer (i.e. the connection is HTTPS).
        bool
        is_ssl() const
        {
#ifdef HTTPLIB_ENABLED_SSL
            return std::holds_alternative<tls_stream>(stream_);
#else
            return false;
#endif
        }

        http_stream(stream_t&& stream) : stream_(std::move(stream)) {}

        static boost::system::result<stream_t>
        create(net::any_io_executor const& executor,
               std::string const& host,
               bool use_ssl,
               bool verify_ssl = true,
               std::string_view ca_cert = {})
        {
            if (use_ssl)
            {
#ifdef HTTPLIB_ENABLED_SSL
                unsigned long ssl_options
                    = ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::single_dh_use;

                auto ssl_ctx = std::make_shared<ssl::context>(ssl::context::sslv23);
                ssl_ctx->set_options(ssl_options);
                ssl_ctx->set_verify_mode(verify_ssl ? ssl::verify_peer : ssl::verify_none);
                if (verify_ssl)
                {
                    if (!ca_cert.empty())
                    {
                        ssl_ctx->add_certificate_authority(boost::asio::const_buffer(ca_cert.data(), ca_cert.size()));
                    }
                    else
                    {
                        ssl_ctx->set_default_verify_paths();
                    }
                }

                tls_stream stream(executor, ssl_ctx);
                if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str()))
                {
                    beast::error_code ec { static_cast<int>(::ERR_get_error()), net::error::get_ssl_category() };
                    return ec;
                }
                if (verify_ssl)
                {
                    beast::error_code host_ec;
                    stream.set_verify_callback(ssl::host_name_verification(host), host_ec);
                    if (host_ec)
                    {
                        return host_ec;
                    }
                }
                return stream_t(std::move(stream));
#else
                return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#endif
            }
            else
            {
                return stream_t(plain_stream(executor));
            }
        }

      private:
        stream_t stream_;
    };

} // namespace httplib