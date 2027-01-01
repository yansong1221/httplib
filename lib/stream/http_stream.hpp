#pragma once
#include "httplib/forward.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <array>
#include <cstddef>
#include <exception>
#include <span>
#include <variant>
#ifdef HTTPLIB_ENABLED_SSL
#include "ssl_stream.hpp"
#include <atomic>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#endif
#include "boost/asio/use_awaitable.hpp"
#include "plain_stream.hpp"
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/result.hpp>
#include <type_traits>

namespace httplib::detail
{

    class http_stream
    {
      public:
        using plain_stream = httplib::detail::plain_stream;
#ifdef HTTPLIB_ENABLED_SSL
        using tls_stream = ssl_stream<plain_stream>;
        // TLS 连接状态（~400 B）远大于 plain，按需堆分配以缩小每条连接的常驻占用。
        using stream_t = std::variant<plain_stream, std::unique_ptr<tls_stream>>;
#else
        using stream_t = std::variant<plain_stream>;
#endif

      private:
        /// 去掉 TLS 层，取到底层 plain_stream（plain 原样返回，TLS 返回 next_layer()）。
        template <typename T>
        static auto&
        lowest_stream(T& t) noexcept
        {
            if constexpr (std::is_same_v<std::decay_t<T>, plain_stream>)
            {
                return t;
            }
            else
            {
                return t.next_layer();
            }
        }

        // 定义放在调用点之前：GCC 不允许在推导返回类型（decltype(auto)）的
        // 成员函数定义之前就先使用它。
        template <typename Visitor>
        decltype(auto)
        visit_stream(Visitor&& visitor) &
        {
            if (auto* plain = std::get_if<plain_stream>(&stream_))
            {
                return std::forward<Visitor>(visitor)(*plain);
            }
#ifdef HTTPLIB_ENABLED_SSL
            if (auto* tls = std::get_if<std::unique_ptr<tls_stream>>(&stream_))
            {
                return std::forward<Visitor>(visitor)(**tls);
            }
#endif
            // std::variant 至少包含一个已构造分支，上面必命中。
            std::terminate();
        }

        template <typename Visitor>
        decltype(auto)
        visit_stream(Visitor&& visitor) const&
        {
            if (auto const* plain = std::get_if<plain_stream>(&stream_))
            {
                return std::forward<Visitor>(visitor)(*plain);
            }
#ifdef HTTPLIB_ENABLED_SSL
            if (auto const* tls = std::get_if<std::unique_ptr<tls_stream>>(&stream_))
            {
                return std::forward<Visitor>(visitor)(std::as_const(**tls));
            }
#endif
            std::terminate();
        }

      public:
        using executor_type = plain_stream::executor_type;

        executor_type
        get_executor()
        {
            return visit_stream([](auto& t) mutable { return t.get_executor(); });
        }
        auto&
        socket() &
        {
            return visit_stream([](auto& t) mutable -> auto& { return lowest_stream(t).socket(); });
        }
        auto const&
        socket() const&
        {
            return visit_stream([](auto& t) mutable -> auto const& { return lowest_stream(t).socket(); });
        }
        template <typename MutableBufferSequence, typename ReadHandler>
        auto
        async_read_some(MutableBufferSequence const& buffers, ReadHandler&& handler)
        {
            return visit_stream([&, handler = std::forward<ReadHandler>(handler)](auto& t) mutable
                                { return t.async_read_some(buffers, std::forward<ReadHandler>(handler)); });
        }
        template <typename ConstBufferSequence, typename WriteHandler>
        auto
        async_write_some(ConstBufferSequence const& buffers, WriteHandler&& handler)
        {
            return visit_stream([&, handler = std::forward<WriteHandler>(handler)](auto& t) mutable
                                { return t.async_write_some(buffers, std::forward<WriteHandler>(handler)); });
        }

        /// 写出 batch 的前缀并返回消费字节数；TLS 下由连接级聚合缓冲避免 Asio
        /// 对多 buffer 的 8KiB 线性化复制，明文路径仍直接使用 socket 的 scatter-gather。
        template <typename ConstBufferSequence>
        net::awaitable<std::size_t>
        async_write_some_batch(ConstBufferSequence const& buffers, boost::system::error_code& ec)
        {
            ec.clear();
            if (auto* plain = std::get_if<plain_stream>(&stream_))
            {
                co_return co_await plain->async_write_some(buffers, util::net_awaitable[ec]);
            }
#ifdef HTTPLIB_ENABLED_SSL
            if (auto* tls = std::get_if<std::unique_ptr<tls_stream>>(&stream_))
            {
                co_return co_await (*tls)->async_write_some_gather(buffers, ec);
            }
#endif
            std::terminate();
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
            visit_stream([&](auto& t) { lowest_stream(t).expires_after(expiry_time); });
        }
        void
        expires_at(net::steady_timer::time_point const& expiry_time)
        {
            visit_stream([&](auto& t) { lowest_stream(t).expires_at(expiry_time); });
        }
        void
        expires_never()
        {
            visit_stream([](auto& t) { lowest_stream(t).expires_never(); });
        }

        auto&
        rate_policy() & noexcept
        {
            return visit_stream([](auto& t) mutable -> auto& { return lowest_stream(t).rate_policy(); });
        }
        auto&
        rate_policy() const& noexcept
        {
            return visit_stream([](auto& t) -> auto& { return lowest_stream(t).rate_policy(); });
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

        /// 发送 TLS close_notify 并等待对端回包（仅 TLS 连接的流有动作；plain 清空 ec）。
        /// 供 WebSocket teardown 复刻 Beast 对 ssl::stream 的 async_teardown（先 shutdown 再 TCP teardown）。
        net::awaitable<void>
        async_shutdown(boost::system::error_code& ec)
        {
#ifdef HTTPLIB_ENABLED_SSL
            co_await visit_stream(
                [&](auto& t) -> net::awaitable<void>
                {
                    using stream_type = std::decay_t<decltype(t)>;
                    if constexpr (std::is_same_v<stream_type, tls_stream>)
                    {
                        co_await t.async_shutdown(util::net_awaitable[ec]);
                    }
                    else
                    {
                        ec.clear();
                    }
                    co_return;
                });
#else
            (void)ec;
            ec.clear();
            co_return;
#endif
        }

        /**
         * \brief 优雅收尾：TLS 下先发送 close_notify 并限时等待对端回包，
         * 再半关闭写侧、排空读侧未读数据并释放底层 socket。
         * \details 仅用于“主动结束连接且希望对端看到干净 EOF”的正常路径
         * （如服务端写完整响应后按 Connection: close 收场）。
         * 超时或对端不回包时自动降级为硬关闭，不会无限等待。
         * \param timeout close_notify 握手的最长等待时间。
         */
        net::awaitable<void>
        async_close(net::steady_timer::duration timeout = std::chrono::milliseconds(500))
        {
            boost::system::error_code ec;
            co_await visit_stream(
                [&](auto& t) -> net::awaitable<void>
                {
                    using stream_type = std::decay_t<decltype(t)>;
#ifdef HTTPLIB_ENABLED_SSL
                    if constexpr (std::is_same_v<stream_type, tls_stream>)
                    {
                        lowest_stream(t).expires_after(timeout);
                        co_await t.async_shutdown(util::net_awaitable[ec]);
                    }
#endif
                    co_return;
                });

            auto& sock = socket();
            sock.shutdown(net::socket_base::shutdown_send, ec);
            // Windows 下在仍有在途数据时 closesocket() 会发 RST，可能把刚写出的响应
            // 一起冲掉（例如未消费请求体的 405 / lazy 请求）。半关闭写侧后等待对端
            // 读完并关闭，期间顺带丢弃尚未消费的请求数据；超时兜底避免挂住协程。
            if (!ec)
            {
                using namespace net::experimental::awaitable_operators;
                net::steady_timer timer(sock.get_executor());
                timer.expires_after(timeout);
                boost::system::error_code timer_ec;
                boost::system::error_code drain_ec;
                std::array<char, 1024> drain {};
                for (;;)
                {
                    auto const winner
                        = co_await (sock.async_read_some(net::buffer(drain), util::net_awaitable[drain_ec])
                                    || timer.async_wait(util::net_awaitable[timer_ec]));
                    if (winner.index() != 0 || drain_ec)
                    {
                        break;
                    }
                }
                timer.cancel();
                ec.clear();
            }
            close(ec);
        }

        template <typename EndPoints>
        net::awaitable<void>
        async_connect(EndPoints&& endpoints, boost::system::error_code& ec)
        {
            co_await visit_stream(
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
                });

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
            return std::holds_alternative<std::unique_ptr<tls_stream>>(stream_);
#else
            return false;
#endif
        }

        /**
         * @brief 设置客户端 TLS ALPN 协议列表。
         *
         * 仅作用于当前 SSL 对象，不修改共享的 SSL_CTX；必须在握手前调用。
         * 明文流返回 @c protocol_not_supported。
         */
        boost::system::error_code
        set_alpn_protocols(std::span<std::string_view const> protocols)
        {
#ifdef HTTPLIB_ENABLED_SSL
            return visit_stream(
                [&](auto& t) -> boost::system::error_code
                {
                    using stream_type = std::decay_t<decltype(t)>;
                    if constexpr (std::is_same_v<stream_type, tls_stream>)
                    {
                        std::vector<unsigned char> wire;
                        for (auto const protocol : protocols)
                        {
                            if (protocol.empty() || protocol.size() > 255)
                            {
                                return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
                            }
                            wire.push_back(static_cast<unsigned char>(protocol.size()));
                            wire.insert(wire.end(), protocol.begin(), protocol.end());
                        }
                        if (SSL_set_alpn_protos(t.native_handle(), wire.data(), static_cast<unsigned>(wire.size()))
                            != 0)
                        {
                            return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
                        }
                        return {};
                    }
                    else
                    {
                        (void)protocols;
                        return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
                    }
                });
#else
            (void)protocols;
            return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#endif
        }

        /// 返回 TLS 握手后 ALPN 选中的协议；未选中或明文流返回空视图。
        std::string_view
        alpn_selected()
        {
#ifdef HTTPLIB_ENABLED_SSL
            return visit_stream(
                [](auto& t) -> std::string_view
                {
                    using stream_type = std::decay_t<decltype(t)>;
                    if constexpr (std::is_same_v<stream_type, tls_stream>)
                    {
                        unsigned char const* data = nullptr;
                        unsigned int len = 0;
                        SSL_get0_alpn_selected(t.native_handle(), &data, &len);
                        if (!data || len == 0)
                        {
                            return {};
                        }
                        return std::string_view(reinterpret_cast<char const*>(data), len);
                    }
                    else
                    {
                        return {};
                    }
                });
#else
            return {};
#endif
        }

        /// \brief lib 内部测试钩子：返回进程内客户端 TLS context 的实际创建次数。
        static std::size_t
        ssl_context_creation_count() noexcept
        {
#ifdef HTTPLIB_ENABLED_SSL
            return ssl_context_cache().creations.load(std::memory_order_relaxed);
#else
            return 0;
#endif
        }

        http_stream(stream_t&& stream) : stream_(std::move(stream)) {}

#ifdef HTTPLIB_ENABLED_SSL
        explicit http_stream(std::unique_ptr<tls_stream> stream) : stream_(std::move(stream)) {}
#endif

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
                auto ssl_ctx = client_ssl_context(verify_ssl, ca_cert);

                auto stream = std::make_unique<tls_stream>(executor, ssl_ctx);
                if (!SSL_set_tlsext_host_name(stream->native_handle(), host.c_str()))
                {
                    boost::system::error_code ec { static_cast<int>(::ERR_get_error()),
                                                   net::error::get_ssl_category() };
                    return ec;
                }
                if (verify_ssl)
                {
                    boost::system::error_code host_ec;
                    stream->set_verify_callback(ssl::host_name_verification(host), host_ec);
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
#ifdef HTTPLIB_ENABLED_SSL
        struct ssl_context_key_view
        {
            bool verify;
            std::string_view ca;
        };

        struct ssl_context_key
        {
            bool verify;
            std::string ca;

            ssl_context_key(bool v, std::string_view c) : verify(v), ca(c) {}
        };

        struct ssl_context_key_hash
        {
            using is_transparent = void;

            std::size_t
            operator()(ssl_context_key_view k) const noexcept
            {
                auto h = std::hash<std::string_view> {}(k.ca);
                auto const v = std::hash<bool> {}(k.verify);
                auto const magic = static_cast<std::size_t>(0x9e3779b9U);
                return h ^ (v + magic + (h << 6) + (h >> 2));
            }

            std::size_t
            operator()(ssl_context_key const& k) const noexcept
            {
                return (*this)(ssl_context_key_view { k.verify, k.ca });
            }
        };

        struct ssl_context_key_equal
        {
            using is_transparent = void;

            bool
            operator()(ssl_context_key const& a, ssl_context_key const& b) const noexcept
            {
                return a.verify == b.verify && a.ca == b.ca;
            }

            bool
            operator()(ssl_context_key const& a, ssl_context_key_view b) const noexcept
            {
                return a.verify == b.verify && a.ca == b.ca;
            }

            bool
            operator()(ssl_context_key_view a, ssl_context_key const& b) const noexcept
            {
                return a.verify == b.verify && a.ca == b.ca;
            }
        };

        struct ssl_context_cache_state
        {
            std::mutex mutex;
            std::unordered_map<ssl_context_key,
                               std::shared_ptr<ssl::context>,
                               ssl_context_key_hash,
                               ssl_context_key_equal>
                cache;
            std::atomic<std::size_t> creations { 0 };
        };

        static ssl_context_cache_state&
        ssl_context_cache()
        {
            static ssl_context_cache_state state;
            return state;
        }

        /// \brief 按 (verify_ssl, CA PEM) 缓存共享 context；SNI 与 hostname 校验仍在每连接 stream 上设置。
        static std::shared_ptr<ssl::context>
        client_ssl_context(bool verify_ssl, std::string_view ca_cert)
        {
            auto& state = ssl_context_cache();
            std::lock_guard lock(state.mutex);
            ssl_context_key_view wanted { verify_ssl, ca_cert };
            if (auto it = state.cache.find(wanted); it != state.cache.end())
            {
                return it->second;
            }

            unsigned long ssl_options
                = ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::single_dh_use;
            auto ctx = std::make_shared<ssl::context>(ssl::context::sslv23);
            ctx->set_options(ssl_options);
            ctx->set_verify_mode(verify_ssl ? ssl::verify_peer : ssl::verify_none);
            if (verify_ssl)
            {
                if (!ca_cert.empty())
                {
                    ctx->add_certificate_authority(boost::asio::const_buffer(ca_cert.data(), ca_cert.size()));
                }
                else
                {
                    ctx->set_default_verify_paths();
                }
            }

            auto const [it, inserted] = state.cache.emplace(ssl_context_key(verify_ssl, ca_cert), std::move(ctx));
            (void)inserted;
            state.creations.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
#endif

        stream_t stream_;
    };

} // namespace httplib::detail
