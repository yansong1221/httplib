#include "client/core/protocol_selector.hpp"
#include "client/http1/http1_frontend.hpp"
#include "httplib/client/error.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "stream/http_stream.hpp"
#ifdef HTTPLIB_ENABLED_HTTP2
#include "client/http2/http2_frontend.hpp"
#endif
#ifdef HTTPLIB_ENABLED_HTTP3
#include "client/http3/http3_frontend.hpp"
#endif
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/system_error.hpp>
#include <span>

namespace httplib::client
{
    namespace
    {
        constexpr std::uint8_t known_protocol_bits
            = static_cast<std::uint8_t>(http_protocol::http1) | static_cast<std::uint8_t>(http_protocol::http2)
              | static_cast<std::uint8_t>(http_protocol::h2c) | static_cast<std::uint8_t>(http_protocol::http3);

        bool
        has_unknown_bits(httplib::http_protocol protocols) noexcept
        {
            return (static_cast<std::uint8_t>(protocols) & ~known_protocol_bits) != 0;
        }
    } // namespace

    boost::system::error_code
    validate_client_protocols(httplib::http_protocol protocols,
                              httplib::url::scheme scheme,
                              httplib::http_protocol& normalized) noexcept
    {
        normalized = protocols == http_protocol::none ? http_protocol::http1 : protocols;
        if (has_unknown_bits(protocols))
        {
            return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
        }

        bool const tls = scheme == url::scheme::tls;
        bool const has_http1 = has_protocol(protocols, http_protocol::http1);
        bool const has_http2 = has_protocol(protocols, http_protocol::http2);
        bool const has_h2c = has_protocol(protocols, http_protocol::h2c);
        bool const has_http3 = has_protocol(protocols, http_protocol::http3);

        // 先校验传输方式匹配（与特性开关无关），再校验特性可用性。
        if (!tls)
        {
            if (has_http2)
            {
                return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            }
            if (has_h2c)
            {
                // 明文客户端只做 prior knowledge，不做 Upgrade/嗅探，不能与 http1 同时选择。
                if (protocols != http_protocol::h2c)
                {
                    return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
                }
#ifndef HTTPLIB_ENABLED_HTTP2
                return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#else
                return {};
#endif
            }
            if (protocols != http_protocol::none && protocols != http_protocol::http1)
            {
                return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            }
            return {};
        }

        if (has_h2c)
        {
            return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
        }
        if (has_http3)
        {
            // QUIC 走 prior knowledge，没有应用层协商回退，不能与 http1/http2 混选。
            if (protocols != http_protocol::http3)
            {
                return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            }
#if !defined(HTTPLIB_ENABLED_HTTP3) || !defined(HTTPLIB_ENABLED_SSL)
            return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#else
            return {};
#endif
        }
        if (has_http2)
        {
#ifndef HTTPLIB_ENABLED_HTTP2
            return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#elif !defined(HTTPLIB_ENABLED_SSL)
            return boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
#else
            return {};
#endif
        }
        if (protocols != http_protocol::none && protocols != http_protocol::http1)
        {
            return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
        }
        (void)has_http1;
        return {};
    }

    std::shared_ptr<client_frontend>
    make_client_frontend(std::shared_ptr<client_connection> connection,
                         httplib::http_protocol protocols,
                         httplib::url::scheme scheme)
    {
        if (protocols == http_protocol::none)
        {
            protocols = http_protocol::http1;
        }
#ifdef HTTPLIB_ENABLED_HTTP2
        if (scheme == url::scheme::plain && protocols == http_protocol::h2c)
        {
            return std::make_shared<http2_frontend>(std::move(connection));
        }
        if (scheme == url::scheme::tls && protocols == http_protocol::http2)
        {
            return std::make_shared<http2_frontend>(std::move(connection));
        }
        if (scheme == url::scheme::tls && protocols == (http_protocol::http1 | http_protocol::http2))
        {
            return std::make_shared<protocol_selector>(std::move(connection), protocols);
        }
#endif
        if (protocols == http_protocol::http1)
        {
            return std::make_shared<http1_frontend>(std::move(connection));
        }
        throw boost::system::system_error(
            boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported),
            "requested http protocol is not available");
    }

    std::shared_ptr<client_frontend>
    make_client_frontend(std::shared_ptr<quic_connection> connection,
                         httplib::http_protocol protocols,
                         httplib::url::scheme /*scheme*/)
    {
        if (protocols == http_protocol::none)
        {
            protocols = http_protocol::http1;
        }
#ifdef HTTPLIB_ENABLED_HTTP3
        if (protocols == http_protocol::http3)
        {
            return std::make_shared<http3_frontend>(std::move(connection));
        }
#endif
        throw boost::system::system_error(
            boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported),
            "requested http protocol is not available");
    }

    protocol_selector::protocol_selector(std::shared_ptr<client_connection> connection,
                                         httplib::http_protocol protocols)
        : client_frontend_base(std::move(connection))
        , protocols_(protocols)
    {
    }

    protocol_selector::~protocol_selector() = default;

    std::shared_ptr<client_frontend>
    protocol_selector::current_frontend() const
    {
        std::lock_guard<std::mutex> lock(active_mutex_);
        return active_;
    }

    bool
    protocol_selector::has_active_session() const
    {
        if (live_writers_.load() != 0)
        {
            return true;
        }
        if (auto active = current_frontend())
        {
            return active->has_active_session();
        }
        return false;
    }

    net::awaitable<void>
    protocol_selector::async_close()
    {
        auto active = current_frontend();
        if (active)
        {
            co_await active->async_close();
        }
        else
        {
            co_await connection_->async_close();
        }
        std::lock_guard<std::mutex> lock(active_mutex_);
        if (active_ == active)
        {
            active_.reset();
        }
    }

    net::awaitable<void>
    protocol_selector::ensure_active(boost::system::error_code& ec)
    {
        ec.clear();
        auto existing = current_frontend();
        if (existing && connection_->is_open())
        {
            co_return;
        }

        {
            std::lock_guard<std::mutex> lock(active_mutex_);
            active_.reset();
        }

        std::array<std::string_view, 2> alpn_buf { "h2", "http/1.1" };
        co_await connection_->co_connect(ec, alpn_buf);
        if (ec)
        {
            co_return;
        }
        connection_->finish_io();

        auto s = connection_->stream();
        auto const selected = s ? s->alpn_selected() : std::string_view {};
        bool const use_http2 = selected == "h2";
        if (use_http2)
        {
#ifdef HTTPLIB_ENABLED_HTTP2
            auto created = std::make_shared<http2_frontend>(connection_);
            std::lock_guard<std::mutex> lock(active_mutex_);
            active_ = std::move(created);
#else
            ec = boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
            connection_->close_on_strand();
            co_return;
#endif
            co_return;
        }
        if (!has_protocol(protocols_, http_protocol::http1))
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
            connection_->close_on_strand();
            co_return;
        }
        auto created = std::make_shared<http1_frontend>(connection_);
        {
            std::lock_guard<std::mutex> lock(active_mutex_);
            active_ = std::move(created);
        }
    }

    net::awaitable<std::shared_ptr<client_exchange>>
    protocol_selector::begin_exchange(std::shared_ptr<void> writer_token, boost::system::error_code& ec)
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        ec.clear();
        co_await ensure_active(ec);
        if (ec)
        {
            co_return nullptr;
        }
        auto active = current_frontend();
        if (!active)
        {
            ec = net::error::make_error_code(net::error::not_connected);
            co_return nullptr;
        }
        auto exchange = co_await active->begin_exchange(std::move(writer_token), ec);
        co_return exchange;
    }
} // namespace httplib::client
