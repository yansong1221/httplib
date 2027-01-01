// 客户端协议配置（公共 API）：默认 HTTP/1、协议集合校验与特性门控。
#include "common.hpp"
#include "httplib/client/client.hpp"
#include "httplib/client/client_pool.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdexcept>
#include <type_traits>

namespace
{
    namespace net = httplib::net;

    bool
    is_protocol_not_supported(boost::system::error_code const& ec)
    {
        return ec == boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
    }
} // namespace

TEST_CASE("client protocol: aliases and bit operations", "[client][protocol]")
{
    static_assert(std::is_same_v<httplib::client::http_protocol, httplib::http_protocol>);

    auto const mixed = httplib::http_protocol::http1 | httplib::http_protocol::http2;
    REQUIRE(httplib::has_protocol(mixed, httplib::http_protocol::http1));
    REQUIRE(httplib::has_protocol(mixed, httplib::http_protocol::http2));
    REQUIRE_FALSE(httplib::has_protocol(mixed, httplib::http_protocol::h2c));
    REQUIRE_FALSE(httplib::has_protocol(httplib::http_protocol::none, httplib::http_protocol::http1));
}

TEST_CASE("client protocol: validation rejects transport mismatches and unknown bits", "[client][protocol]")
{
    net::thread_pool pool { 1 };
    {
        httplib::client::http_client plain(pool.get_executor(), "127.0.0.1", 80);
        REQUIRE_NOTHROW(plain.set_http_protocol(httplib::http_protocol::none));
        REQUIRE_NOTHROW(plain.set_http_protocol(httplib::http_protocol::http1));
        REQUIRE_THROWS_AS(plain.set_http_protocol(httplib::http_protocol::http2), std::invalid_argument);
        REQUIRE_THROWS_AS(plain.set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::h2c),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(plain.set_http_protocol(static_cast<httplib::http_protocol>(0x80)), std::invalid_argument);
    }
    {
        httplib::client::http_client tls(pool.get_executor(), "localhost", 443, httplib::url::scheme::tls);
        REQUIRE_NOTHROW(tls.set_http_protocol(httplib::http_protocol::none));
        REQUIRE_NOTHROW(tls.set_http_protocol(httplib::http_protocol::http1));
        REQUIRE_THROWS_AS(tls.set_http_protocol(httplib::http_protocol::h2c), std::invalid_argument);
        REQUIRE_THROWS_AS(tls.set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::h2c),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(tls.set_http_protocol(static_cast<httplib::http_protocol>(0x80)), std::invalid_argument);
    }
    pool.join();
}

TEST_CASE("client protocol: feature availability gates h2c and http2", "[client][protocol]")
{
    net::thread_pool pool { 1 };
    {
        httplib::client::http_client plain(pool.get_executor(), "127.0.0.1", 80);
        if (HTTPLIB_TEST_HTTP2)
        {
            REQUIRE_NOTHROW(plain.set_http_protocol(httplib::http_protocol::h2c));
        }
        else
        {
            REQUIRE_THROWS_AS(plain.set_http_protocol(httplib::http_protocol::h2c), boost::system::system_error);
            try
            {
                plain.set_http_protocol(httplib::http_protocol::h2c);
            }
            catch (boost::system::system_error const& e)
            {
                REQUIRE(is_protocol_not_supported(e.code()));
            }
        }
    }
    {
        httplib::client::http_client tls(pool.get_executor(), "localhost", 443, httplib::url::scheme::tls);
        bool const available = HTTPLIB_TEST_HTTP2 && HTTPLIB_TEST_SSL;
        auto const protocols
            = { httplib::http_protocol::http2, httplib::http_protocol::http1 | httplib::http_protocol::http2 };
        for (auto p : protocols)
        {
            if (available)
            {
                REQUIRE_NOTHROW(tls.set_http_protocol(p));
            }
            else
            {
                try
                {
                    tls.set_http_protocol(p);
                    FAIL("expected protocol_not_supported");
                }
                catch (boost::system::system_error const& e)
                {
                    REQUIRE(is_protocol_not_supported(e.code()));
                }
            }
        }
    }
    pool.join();
}

TEST_CASE("client protocol: pool acquire rejects invalid protocol for endpoint", "[client][protocol]")
{
    net::thread_pool pool { 1 };
    auto future = net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<bool>
        {
            httplib::client::http_client_pool p(pool.get_executor());
            auto plain
                = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain, httplib::http_protocol::http2);
            auto tls
                = co_await p.async_acquire("localhost", 443, httplib::url::scheme::tls, httplib::http_protocol::h2c);
            p.stop();
            co_return plain.has_error() && tls.has_error()
                && plain.error() == boost::system::errc::make_error_code(boost::system::errc::invalid_argument)
                && tls.error() == boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
        },
        net::use_future);
    REQUIRE(future.get());
    pool.join();
}
