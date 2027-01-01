// 客户端 HTTP/2 集成测试（只走公共 API）：h2c prior-knowledge、TLS ALPN h2、多路复用、
// 每流超时、lazy 流式上传/响应、流控大 body、关闭重连、HEAD/204 与协议选择。
#include "common.hpp"
#include "httplib/client/client_pool.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "httplib/util/when_all.hpp"
#include <atomic>
#include <boost/asio/steady_timer.hpp>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace std::string_view_literals;
namespace net = httplib::net;

namespace
{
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

TEST_CASE("HTTP/2 client: h2c GET and POST", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request& req, httplib::server::response& resp)
        {
            resp.set("x-custom", "value");
            resp.set_string_content("hello " + std::string(req["x-trace"]), "text/plain");
        });
    sc.router().template set_http_handler<httplib::http::method::post>(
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
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       httplib::headers get_headers;
                       get_headers.set("x-trace", "abc");
                       auto get_resp = UNWRAP(co_await sc.client->async_get("/hello", {}, get_headers));
                       REQUIRE(get_resp.result() == httplib::http::status::ok);
                       REQUIRE(get_resp["x-custom"] == "value");
                       REQUIRE(get_resp["content-type"] == "text/plain");
                       REQUIRE(get_resp.as_string() == "hello abc");

                       httplib::headers post_headers;
                       post_headers.set("x-trace", "t1");
                       post_headers.set("accept-encoding", "identity");
                       auto post_resp = UNWRAP(
                           co_await sc.client->async_post("/echo?x=1", "payload-body", "text/plain", {}, post_headers));
                       REQUIRE(post_resp.result() == httplib::http::status::ok);
                       REQUIRE(post_resp.as_string() == "POST /echo?x=1 t1 payload-body");
                       // 固定 identity：COMPRESS=ON 时客户端默认带 Accept-Encoding，压缩响应
                       // 没有 Content-Length，本用例只想验证整消息响应的长度分帧。
                       REQUIRE(post_resp.content_length() == std::string_view("POST /echo?x=1 t1 payload-body").size());
                   });
}

TEST_CASE("HTTP/2 client: lazy request streams upload and response", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    std::string big;
    big.reserve(100 * 1024);
    for (std::size_t i = 0; i < 100 * 1024; ++i)
    {
        big.push_back(static_cast<char>('a' + (i % 26)));
    }
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/upload",
        [](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_string_content(std::string(req.as_string()), "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/big",
        [&big](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(big, "application/octet-stream"); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       {
                           auto writer = sc.client->create_lazy_request();
                           co_await writer->write_header(httplib::http::method::post, "/upload", {});
                           co_await writer->write_body(net::buffer("part1-"sv), true);
                           co_await writer->write_body(net::buffer("part2"sv), false);
                           auto resp = UNWRAP(co_await writer->read_response_lazy());
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           auto body = co_await resp.read_string();
                           REQUIRE(body == "part1-part2");
                       }
                       {
                           auto writer = sc.client->create_lazy_request();
                           co_await writer->write_header(httplib::http::method::get, "/big", {});
                           co_await writer->write_body(net::buffer(""), false);
                           auto resp = UNWRAP(co_await writer->read_response_lazy());
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           auto body = co_await resp.read_string();
                           REQUIRE(body == big);
                       }
                   });
}

TEST_CASE("HTTP/2 client: multiplexes concurrent requests on one connection", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    constexpr int kStreams = 4;
    auto arrived = std::make_shared<std::atomic<int>>(0);
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/parallel",
        [arrived, kStreams](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
        {
            auto id = std::string(req["x-id"]);
            arrived->fetch_add(1);
            auto ex = co_await net::this_coro::executor;
            net::steady_timer timer(ex);
            for (int i = 0; i < 3000 && arrived->load() < kStreams; ++i)
            {
                timer.expires_after(std::chrono::milliseconds(1));
                boost::system::error_code ec;
                co_await timer.async_wait(httplib::util::net_awaitable[ec]);
            }
            if (arrived->load() < kStreams)
            {
                resp.set_string_content(std::string("timeout"), "text/plain", httplib::http::status::gateway_timeout);
                co_return;
            }
            resp.set_string_content("id=" + id, "text/plain");
        });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       httplib::headers h[4];
                       for (int i = 0; i < 4; ++i)
                       {
                           h[i].set("x-id", std::to_string(i));
                       }
                       auto results = co_await httplib::util::when_all(sc.client->async_get("/parallel", {}, h[0]),
                                                                       sc.client->async_get("/parallel", {}, h[1]),
                                                                       sc.client->async_get("/parallel", {}, h[2]),
                                                                       sc.client->async_get("/parallel", {}, h[3]));
                       REQUIRE(arrived->load() == kStreams);
                       for (std::size_t i = 0; i < results.size(); ++i)
                       {
                           REQUIRE(results[i].has_value());
                           REQUIRE(results[i]->result() == httplib::http::status::ok);
                           REQUIRE(results[i]->as_string() == "id=" + std::to_string(i));
                       }
                   });
}

TEST_CASE("HTTP/2 client: per-stream timeout only cancels that stream", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/slow",
        [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            net::steady_timer timer(ex, std::chrono::milliseconds(400));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);
            resp.set_string_content("slow"sv, "text/plain");
        });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);
    sc.client->set_timeout(std::chrono::milliseconds(150));

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto results = co_await httplib::util::when_all(sc.client->async_get("/slow"),
                                                                       sc.client->async_get("/ping"));
                       REQUIRE(results[0].has_error());
                       REQUIRE(results[0].error() == net::error::timed_out);
                       REQUIRE(results[1].has_value());
                       REQUIRE(results[1]->result() == httplib::http::status::ok);
                       REQUIRE(results[1]->as_string() == "pong");

                       // 超时只针对该流，连接仍可继续服务后续请求。
                       sc.client->set_timeout(std::chrono::seconds(2));
                       auto ping = UNWRAP(co_await sc.client->async_get("/ping"));
                       REQUIRE(ping.result() == httplib::http::status::ok);
                       REQUIRE(ping.as_string() == "pong");
                   });
}

TEST_CASE("HTTP/2 client: canceling an unread lazy response keeps connection usable", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    std::string big(256 * 1024, 'x');
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/big",
        [&big](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(big, "application/octet-stream"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       {
                           auto writer = sc.client->create_lazy_request();
                           co_await writer->write_header(httplib::http::method::get, "/big", {});
                           co_await writer->write_body(net::buffer(""), false);
                           auto resp = UNWRAP(co_await writer->read_response_lazy());
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE_FALSE(resp.is_body_done());
                           // 未读完直接让响应析构：应只重置本流，不关闭整条连接。
                       }
                       sc.client->set_timeout(std::chrono::seconds(2));
                       auto ping = UNWRAP(co_await sc.client->async_get("/ping"));
                       REQUIRE(ping.result() == httplib::http::status::ok);
                       REQUIRE(ping.as_string() == "pong");
                   });
}

TEST_CASE("HTTP/2 client: large body upload and download respect flow control", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/echo",
        [](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_string_content(std::string(req.as_string()), "application/octet-stream"); });
    sc.server.set_body_limit(2 * 1024 * 1024);
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);
    sc.client->set_timeout(std::chrono::seconds(10));

    std::string payload;
    payload.resize(300 * 1024);
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<char>('a' + (i % 26));
    }

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto resp = UNWRAP(co_await sc.client->async_post("/echo", payload, "application/octet-stream"));
                       REQUIRE(resp.result() == httplib::http::status::ok);
                       REQUIRE(resp.as_string() == payload);
                   });
}

TEST_CASE("HTTP/2 client: reconnects after close", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       REQUIRE_FALSE(sc.client->is_open());
                       auto first = UNWRAP(co_await sc.client->async_get("/ping"));
                       REQUIRE(first.as_string() == "pong");
                       REQUIRE(sc.client->is_open());

                       co_await sc.client->async_close();
                       REQUIRE_FALSE(sc.client->is_open());

                       auto second = UNWRAP(co_await sc.client->async_get("/ping"));
                       REQUIRE(second.as_string() == "pong");
                       REQUIRE(sc.client->is_open());
                   });
}

TEST_CASE("HTTP/2 client: HEAD and 204 responses have empty bodies", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/data",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("0123456789"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::head>(
        "/data",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("0123456789"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/empty",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_empty_content(httplib::http::status::no_content); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       // 固定 identity：COMPRESS=ON 时压缩的 HEAD 响应不带 Content-Length，
                       // 本用例验证 HEAD 保留整消息的长度头。
                       httplib::headers head_headers;
                       head_headers.set("accept-encoding", "identity");
                       auto head = UNWRAP(co_await sc.client->async_head("/data", {}, head_headers));
                       REQUIRE(head.result() == httplib::http::status::ok);
                       REQUIRE(head["content-length"] == "10");
                       REQUIRE(head.content_length() == 10);
                       REQUIRE(head.is_body_done());

                       auto empty = UNWRAP(co_await sc.client->async_get("/empty"));
                       REQUIRE(empty.result() == httplib::http::status::no_content);
                       REQUIRE(empty.is_body_done());
                   });
}

TEST_CASE("HTTP/2 client: default client stays HTTP/1 and rejects h2c-only server", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h2c"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::h2c);
    sc.client->set_timeout(std::chrono::seconds(2));

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto default_result = co_await sc.client->async_get("/hello");
                       REQUIRE(default_result.has_error());

                       sc.client->set_http_protocol(httplib::http_protocol::h2c);
                       auto h2_result = UNWRAP(co_await sc.client->async_get("/hello"));
                       REQUIRE(h2_result.result() == httplib::http::status::ok);
                       REQUIRE(h2_result.as_string() == "hello h2c");
                   });
}

TEST_CASE("HTTP/2 client: h2c client fails against HTTP/1-only server", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h1"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::http1);
    sc.client->set_http_protocol(httplib::http_protocol::h2c);
    sc.client->set_timeout(std::chrono::seconds(2));

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto result = co_await sc.client->async_get("/hello");
                       REQUIRE(result.has_error());
                   });
}

TEST_CASE("HTTP/2 client: pool keys connections by protocol policy", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello pool"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::http1 | httplib::server::http_protocol::h2c);

    run_on_workers(
        sc,
        [&]() -> net::awaitable<void>
        {
            httplib::client::http_client_pool pool(sc.executor(), { .max_size = 2 });
            auto host = sc.endpoint.address().to_string();
            auto port = sc.endpoint.port();

            auto h2 = co_await pool.async_acquire(host, port, httplib::url::scheme::plain, httplib::http_protocol::h2c);
            REQUIRE(h2);
            REQUIRE_FALSE(h2.has_error());
            h2->set_timeout(std::chrono::seconds(5));
            {
                auto resp = UNWRAP(co_await h2->async_get("/hello"));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == "hello pool");
            }

            auto h1 = co_await pool.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h1);
            REQUIRE_FALSE(h1.has_error());
            h1->set_timeout(std::chrono::seconds(5));
            {
                auto resp = UNWRAP(co_await h1->async_get("/hello"));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == "hello pool");
            }

            // 同一 origin 的两种协议策略各自成组，互不复用连接。
            auto stats = co_await pool.async_stats(host, port, httplib::url::scheme::plain);
            REQUIRE(stats.active == 2);

            h2 = {};
            h1 = {};
            pool.stop();
        });
}

TEST_CASE("HTTP/2 client: switching protocol closes old frontend connection", "[http2][client]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello switch"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::http1 | httplib::server::http_protocol::h2c);
    sc.client->set_timeout(std::chrono::seconds(5));

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto const request = [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp.as_string() == "hello switch");
                       };

                       sc.client->set_http_protocol(httplib::http_protocol::h2c);
                       co_await request();

                       sc.client->set_http_protocol(httplib::http_protocol::http1);
                       co_await request();

                       sc.client->set_http_protocol(httplib::http_protocol::h2c);
                       co_await request();
                   });
}

#ifdef HTTPLIB_ENABLED_SSL

TEST_CASE("HTTP/2 client: TLS ALPN negotiates h2", "[http2][client][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    SKIP_WITHOUT_SSL();
    {
        test_common::test_scaffold sc;
        sc.router().template set_http_handler<httplib::http::method::get>(
            "/hello",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("hello h2 tls"sv, "text/plain"); });
        sc.start_tls(httplib::server::http_protocol::http2);
        sc.client->set_verify_ssl(false);
        sc.client->set_http_protocol(httplib::http_protocol::http2);
        run_on_workers(sc,
                       [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp.as_string() == "hello h2 tls");
                       });
    }
    {
        test_common::test_scaffold sc;
        sc.router().template set_http_handler<httplib::http::method::get>(
            "/hello",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("hello both"sv, "text/plain"); });
        sc.start_tls(httplib::server::http_protocol::http1 | httplib::server::http_protocol::http2);
        sc.client->set_verify_ssl(false);
        sc.client->set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::http2);
        run_on_workers(sc,
                       [&]() -> net::awaitable<void>
                       {
                           auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                           REQUIRE(resp.result() == httplib::http::status::ok);
                           REQUIRE(resp.as_string() == "hello both");
                       });
    }
}

TEST_CASE("HTTP/2 client: mixed protocol set falls back to HTTP/1 on HTTP/1-only TLS server", "[http2][client][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    SKIP_WITHOUT_SSL();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h1 tls"sv, "text/plain"); });
    sc.start_tls(httplib::server::http_protocol::http1);
    sc.client->set_verify_ssl(false);
    sc.client->set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::http2);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       auto resp = UNWRAP(co_await sc.client->async_get("/hello"));
                       REQUIRE(resp.result() == httplib::http::status::ok);
                       REQUIRE(resp.as_string() == "hello h1 tls");

                       // 同一 HTTP/1-only TLS 服务端上，仅 http2 的客户端应握手/协商失败。
                       httplib::client::http_client h2_only(sc.executor(),
                                                            "localhost",
                                                            sc.endpoint.port(),
                                                            httplib::url::scheme::tls);
                       h2_only.set_timeout(std::chrono::seconds(5));
                       h2_only.set_verify_ssl(false);
                       h2_only.set_http_protocol(httplib::http_protocol::http2);
                       auto failed = co_await h2_only.async_get("/hello");
                       REQUIRE(failed.has_error());
                       co_await h2_only.async_close();
                   });
}

#endif
