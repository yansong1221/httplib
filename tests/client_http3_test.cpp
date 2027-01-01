// HTTP/3 客户端集成测试（只走公共 API）：显式 http3 prior-knowledge 的 GET/POST、
// 同连接并发多路复用、协议位组合约束（明文禁用、TLS 下必须单独使用）与特性门控。
#include "common.hpp"
#include "httplib/client/request.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/stream_writer.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "httplib/util/when_all.hpp"
#include <algorithm>
#include <atomic>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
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

TEST_CASE("HTTP/3 client: GET and POST over QUIC prior-knowledge", "[http3][client]")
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
                       REQUIRE(get_resp["content-type"] == "text/plain");
                       REQUIRE(get_resp.as_string() == "hello abc");

                       httplib::headers post_headers;
                       post_headers.set("x-trace", "t1");
                       auto post_resp = UNWRAP(
                           co_await sc.client->async_post("/echo?x=1", "payload-body", "text/plain", {}, post_headers));
                       REQUIRE(post_resp.result() == httplib::http::status::ok);
                       REQUIRE(post_resp.as_string() == "POST /echo?x=1 t1 payload-body");

                       // 顺序多请求复用同一条 QUIC 连接。
                       auto again = UNWRAP(co_await sc.client->async_get("/hello"));
                       REQUIRE(again.result() == httplib::http::status::ok);
                       REQUIRE(again.as_string() == "hello ");
                   });
}

TEST_CASE("HTTP/3 client: multiplexes concurrent requests on one connection", "[http3][client]")
{
    SKIP_WITHOUT_HTTP3();
    test_common::test_scaffold sc;
    constexpr int kStreams = 4;
    auto arrived = std::make_shared<std::atomic<int>>(0);
    sc.router().set_http_handler<httplib::http::method::get>(
        "/parallel",
        [arrived, kStreams](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
        {
            auto id = std::string(req["x-id"]);
            arrived->fetch_add(1);
            auto ex = co_await net::this_coro::executor;
            net::steady_timer timer(ex);
            for (int i = 0; i < 5000 && arrived->load() < kStreams; ++i)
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
    sc.start_tls(httplib::http_protocol::http3);
    sc.client->set_verify_ssl(false);
    sc.client->set_http_protocol(httplib::http_protocol::http3);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       httplib::headers h[kStreams];
                       for (int i = 0; i < kStreams; ++i)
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

TEST_CASE("HTTP/3 client: large bodies and streaming responses", "[http3][client]")
{
    SKIP_WITHOUT_HTTP3();
    test_common::test_scaffold sc;

    // 大于 QUIC 流窗口（256KiB）的响应体会触发 STREAM_DATA_BLOCKED/MAX_STREAM_DATA
    // 与零拷贝直接负载的多段排队；并发多个流同时超过连接窗口（1MiB）。
    constexpr std::size_t kLarge = 400 * 1024;
    std::string large(kLarge, 'a');
    for (std::size_t i = 0; i < large.size(); ++i)
    {
        large[i] = static_cast<char>('a' + (i % 26));
    }
    auto const large_owner = std::make_shared<std::string>(large);

    sc.router().set_http_handler<httplib::http::method::get>(
        "/large",
        [large_owner](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(*large_owner, "application/octet-stream"); });
    sc.router().set_http_handler<httplib::http::method::post>(
        "/upload",
        [large_owner](httplib::server::request& req, httplib::server::response& resp)
        {
            auto const received = req.as_string();
            resp.set_string_content(std::string(received == *large_owner ? "match" : "mismatch"), "text/plain");
        });
    std::string const form_payload(8192, 'f');
    sc.router().set_http_handler<httplib::http::method::post>(
        "/form",
        [form_payload](httplib::server::request& req, httplib::server::response& resp)
        {
            auto const& fd = req.as_form_data();
            auto name = fd.field_by_name("name");
            auto payload = fd.field_by_name("payload");
            bool const ok = name && name->content == "alice" && payload && payload->content == form_payload;
            resp.set_string_content(std::string(ok ? "form-ok" : "form-bad"), "text/plain");
        });
    sc.router().set_http_handler<httplib::http::method::get>(
        "/stream",
        [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
        {
            auto writer = resp.create_stream_writer();
            boost::system::error_code ec;
            co_await writer->write_header(httplib::http::status::ok, httplib::headers {}, ec);
            if (ec)
            {
                co_return;
            }
            std::string chunk(32 * 1024, 's');
            for (int i = 0; i < 16; ++i)
            {
                std::fill(chunk.begin(), chunk.end(), static_cast<char>('a' + (i % 26)));
                co_await writer->write_body(net::buffer(chunk), i + 1 < 16, ec);
                if (ec)
                {
                    co_return;
                }
            }
        });

    sc.start_tls(httplib::http_protocol::http3);
    sc.client->set_verify_ssl(false);
    sc.client->set_http_protocol(httplib::http_protocol::http3);

    run_on_workers(sc,
                   [&]() -> net::awaitable<void>
                   {
                       // 大响应体（多次直接负载排队与流控阻塞/恢复）。
                       auto large_resp = UNWRAP(co_await sc.client->async_get("/large"));
                       REQUIRE(large_resp.result() == httplib::http::status::ok);
                       REQUIRE(large_resp.as_string() == *large_owner);

                       // 大请求体（客户端请求方向直接负载，借用缓冲经桥接器持有到 ACK）。
                       auto upload_resp = UNWRAP(
                           co_await sc.client->async_post("/upload", *large_owner, "application/octet-stream"));
                       REQUIRE(upload_resp.result() == httplib::http::status::ok);
                       REQUIRE(upload_resp.as_string() == "match");

                       // 多段请求体（multipart 源产生多个分段，经批量写接口一次交给前端）。
                       httplib::form_data form;
                       form.boundary = "----H3FormBoundary";
                       form.fields.push_back({ "name", "", "text/plain", "alice" });
                       form.fields.push_back({ "payload", "", "application/octet-stream", form_payload });
                       auto form_req = httplib::client::request(httplib::http::method::post, "/form");
                       form_req.set_body(std::move(form));
                       auto form_resp = UNWRAP(co_await sc.client->async_send_request(form_req));
                       REQUIRE(form_resp.result() == httplib::http::status::ok);
                       REQUIRE(form_resp.as_string() == "form-ok");

                       // 流式响应：每块都是显式刷新边界，内容按块拼接。
                       auto stream_resp = UNWRAP(co_await sc.client->async_get("/stream"));
                       REQUIRE(stream_resp.result() == httplib::http::status::ok);
                       std::string expected;
                       expected.reserve(16 * 32 * 1024);
                       for (int i = 0; i < 16; ++i)
                       {
                           expected.append(32 * 1024, static_cast<char>('a' + (i % 26)));
                       }
                       REQUIRE(stream_resp.as_string() == expected);

                       // 并发多条大响应流：总字节超过连接级窗口，验证逐流排队与窗口归还。
                       auto parallel = co_await httplib::util::when_all(sc.client->async_get("/large"),
                                                                        sc.client->async_get("/large"),
                                                                        sc.client->async_get("/large"),
                                                                        sc.client->async_get("/large"));
                       for (auto& result : parallel)
                       {
                           REQUIRE(result.has_value());
                           REQUIRE(result->result() == httplib::http::status::ok);
                           REQUIRE(result->as_string() == *large_owner);
                       }
                   });
}

TEST_CASE("HTTP/3 client: protocol set constraints", "[http3][client]")
{
    // 明文端点禁止 http3（QUIC 需要 TLS 1.3）。
    {
        net::thread_pool pool { 1 };
        httplib::client::http_client plain(pool.get_executor(), "127.0.0.1", 80);
        REQUIRE_THROWS_AS(plain.set_http_protocol(httplib::http_protocol::http3), std::invalid_argument);
        REQUIRE_THROWS_AS(plain.set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::http3),
                          std::invalid_argument);
        pool.join();
    }

    // TLS 端点上 http3 只能单独使用，禁止与 http1/http2 混选。
    {
        net::thread_pool pool { 1 };
        httplib::client::http_client tls(pool.get_executor(), "localhost", 443, httplib::url::scheme::tls);
        REQUIRE_THROWS_AS(tls.set_http_protocol(httplib::http_protocol::http1 | httplib::http_protocol::http3),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(tls.set_http_protocol(httplib::http_protocol::http2 | httplib::http_protocol::http3),
                          std::invalid_argument);
        pool.join();
    }
}

TEST_CASE("HTTP/3 client: feature gate on TLS endpoints", "[http3][client]")
{
    net::thread_pool pool { 1 };
    httplib::client::http_client tls(pool.get_executor(), "localhost", 443, httplib::url::scheme::tls);
    if constexpr (HTTPLIB_TEST_HTTP3)
    {
        REQUIRE_NOTHROW(tls.set_http_protocol(httplib::http_protocol::http3));
    }
    else
    {
        try
        {
            tls.set_http_protocol(httplib::http_protocol::http3);
            FAIL("expected protocol_not_supported");
        }
        catch (boost::system::system_error const& e)
        {
            REQUIRE(is_protocol_not_supported(e.code()));
        }
    }
    pool.join();
}
