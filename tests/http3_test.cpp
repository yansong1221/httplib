// HTTP/3 服务端集成测试：listen() 拒绝 http3 位、listen_tls(http3) 的特性门控、
// QUIC/TLS 端点上的 GET/POST（公共 API，经自带 HTTP/3 客户端回环访问），以及
// 同端口 TCP+UDP 并存时 HTTP/1 响应的 Alt-Svc 注入与关闭。
#include "common.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

using namespace std::string_view_literals;
namespace net = httplib::net;

namespace
{
    bool
    is_protocol_not_supported(boost::system::error_code const& ec)
    {
        return ec == boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
    }

    template <typename F>
    void
    run_on_workers(test_common::test_scaffold& sc, F&& f)
    {
        auto fut = net::co_spawn(
            sc.executor(),
            [f = std::forward<F>(f)]() mutable -> net::awaitable<void> { co_await f(); },
            net::use_future);
        fut.get();
    }
} // namespace

TEST_CASE("HTTP/3 server: listen() rejects the http3 bit", "[http3][server]")
{
    // http3 只能随 listen_tls 开启（QUIC 需要 TLS 1.3 握手），明文监听必须直接拒绝。
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen("127.0.0.1", 0, httplib::http_protocol::http3);
        }(),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen("127.0.0.1", 0, httplib::http_protocol::http1 | httplib::http_protocol::http3);
        }(),
        std::invalid_argument);
}

TEST_CASE("HTTP/3 server: listen_tls(http3) requires the HTTP/3 feature", "[http3][server]")
{
    if constexpr (HTTPLIB_TEST_HTTP3)
    {
        REQUIRE_NOTHROW(
            []()
            {
                test_common::test_scaffold sc;
                sc.start_tls(httplib::http_protocol::http3);
                REQUIRE(sc.endpoint.port() != 0);
            }());
    }
    else
    {
        try
        {
            httplib::server::http_server server;
            server.listen_tls("127.0.0.1", 0, httplib::http_protocol::http3);
            FAIL("expected protocol_not_supported");
        }
        catch (boost::system::system_error const& e)
        {
            REQUIRE(is_protocol_not_supported(e.code()));
        }
    }
}

TEST_CASE("HTTP/3 server: GET and POST over QUIC", "[http3][server]")
{
    SKIP_WITHOUT_HTTP3();
    test_common::test_scaffold sc;
    sc.router().set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request& req, httplib::server::response& resp)
        {
            resp.set("x-custom", "value");
            resp.set_string_content("hello " + std::string(req["x-trace"]), "text/plain");
        });
    sc.router().set_http_handler<httplib::http::method::post>(
        "/echo",
        [](httplib::server::request& req, httplib::server::response& resp)
        {
            std::string out;
            out += req.method_string();
            out += " ";
            out += req.target();
            out += " ";
            out += req["x-trace"];
            out += " ";
            out += req.as_string();
            resp.set_string_content(std::move(out), "text/plain");
        });
    sc.start_tls(httplib::http_protocol::http3);
    sc.client->set_verify_ssl(false);
    sc.client->set_http_protocol(httplib::http_protocol::http3);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       httplib::headers get_headers;
                       get_headers.set("x-trace", "abc");
                       auto get_resp = UNWRAP(co_await sc.client->async_get("/hello", {}, get_headers));
                       REQUIRE(get_resp.result() == httplib::http::status::ok);
                       REQUIRE(get_resp["x-custom"] == "value");
                       REQUIRE(get_resp.as_string() == "hello abc");

                       httplib::headers post_headers;
                       post_headers.set("x-trace", "t1");
                       auto post_resp = UNWRAP(
                           co_await sc.client->async_post("/echo?x=1", "payload-body", "text/plain", {}, post_headers));
                       REQUIRE(post_resp.result() == httplib::http::status::ok);
                       REQUIRE(post_resp.as_string() == "POST /echo?x=1 t1 payload-body");

                       // 同一连接上的顺序多请求。
                       auto again = UNWRAP(co_await sc.client->async_get("/hello"));
                       REQUIRE(again.result() == httplib::http::status::ok);
                       REQUIRE(again.as_string() == "hello ");
                   });
}

TEST_CASE("HTTP/3 server: injects Alt-Svc on HTTP/1 responses", "[http3][server]")
{
    SKIP_WITHOUT_HTTP3();

    // 同端口 TCP(http1)+UDP(http3)：HTTP/1 响应自动携带指向本端口的 Alt-Svc。
    {
        test_common::test_scaffold sc;
        sc.router().set_http_handler<httplib::http::method::get>(
            "/hello",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("hello h1"sv, "text/plain"); });
        sc.start_tls(httplib::http_protocol::http1 | httplib::http_protocol::http3);
        sc.client->set_verify_ssl(false);
        sc.client->set_http_protocol(httplib::http_protocol::http1);

        auto const expected = "h3=\":" + std::to_string(sc.endpoint.port()) + "\"; ma=86400";
        run_on_workers(sc,
                       [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp["alt-svc"] == expected);
                       });
    }

    // set_alt_svc(false) 关闭自动注入。
    {
        test_common::test_scaffold sc;
        sc.server.set_alt_svc(false);
        sc.router().set_http_handler<httplib::http::method::get>(
            "/hello",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("hello h1"sv, "text/plain"); });
        sc.start_tls(httplib::http_protocol::http1 | httplib::http_protocol::http3);
        sc.client->set_verify_ssl(false);
        sc.client->set_http_protocol(httplib::http_protocol::http1);

        run_on_workers(sc,
                       [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp["alt-svc"].empty());
                       });
    }

    // 用户已设置的 Alt-Svc 头不被覆盖。
    {
        test_common::test_scaffold sc;
        sc.router().set_http_handler<httplib::http::method::get>(
            "/hello",
            [](httplib::server::request&, httplib::server::response& resp)
            {
                resp.set("alt-svc", "h3=\":443\"; ma=3600");
                resp.set_string_content("hello h1"sv, "text/plain");
            });
        sc.start_tls(httplib::http_protocol::http1 | httplib::http_protocol::http3);
        sc.client->set_verify_ssl(false);
        sc.client->set_http_protocol(httplib::http_protocol::http1);

        run_on_workers(sc,
                       [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp["alt-svc"] == "h3=\":443\"; ma=3600");
                       });
    }
}
