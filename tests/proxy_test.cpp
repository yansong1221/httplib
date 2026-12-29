#include "common.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/client/proxy_client.hpp"
#include "httplib/client/ws_client.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/stream_writer.hpp"
#include <algorithm>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

namespace net = httplib::net;

using namespace httplib;

namespace
{

    std::string
    as_string(httplib::client::response& resp)
    {
        return resp.as_string();
    }

    std::string
    as_string(httplib::server::request& req)
    {
        if (req.type() == httplib::body_type::empty)
        {
            return {};
        }
        return req.as_string();
    }

    template <typename Setup, typename Test>
    void
    run_proxy(Setup&& setup, Test&& test)
    {
        net::thread_pool pool { 2 };
        std::exception_ptr err;
        net::co_spawn(
            pool.get_executor(),
            [&]() -> net::awaitable<void>
            {
                server::http_server upstream(pool.get_executor());
                server::http_server proxy(pool.get_executor());

                setup(upstream);

                upstream.listen("127.0.0.1", 0);
                proxy.listen("127.0.0.1", 0);
                auto u_ep = upstream.local_endpoint();
                proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_ep.address().to_string(), u_ep.port()));
                upstream.run();
                proxy.run();

                client::http_client upstream_client(pool.get_executor(), u_ep.address().to_string(), u_ep.port());
                upstream_client.set_timeout(std::chrono::seconds(5));

                client::http_client proxy_client(pool.get_executor(), "127.0.0.1", proxy.local_endpoint().port());
                proxy_client.set_timeout(std::chrono::seconds(10));

                co_await test(upstream_client, proxy_client);
                upstream.stop();
                proxy.stop();
            },
            [&](std::exception_ptr e) { err = e; });
        pool.join();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    /// 上游按固定节奏写 `count` 个 1 字节 chunk（模拟 SSE / 分块下载），最后正常收尾。
    net::awaitable<void>
    stream_chunks(server::response& resp, int count, std::chrono::milliseconds gap)
    {
        auto cw = resp.create_stream_writer();
        httplib::headers h;
        h.set(httplib::http::field::content_type, "text/event-stream");
        co_await cw->write_header(httplib::http::status::ok, h);

        net::steady_timer timer(co_await net::this_coro::executor);
        for (int i = 0; i < count; ++i)
        {
            timer.expires_after(gap);
            co_await timer.async_wait(net::use_awaitable);
            co_await cw->write_body(net::buffer("x", 1), true);
        }
        co_await cw->write_body(net::buffer("", 0), false);
    }

    /// 逐块读完响应体，返回收到的原始字节数；失败原因经 \p ec 带回。
    net::awaitable<std::size_t>
    read_all(client::response& resp, boost::system::error_code& ec)
    {
        std::array<char, 4096> buf {};
        std::size_t total = 0;
        for (;;)
        {
            auto n = co_await resp.read_some_body(net::buffer(buf), ec);
            if (ec || n == 0)
            {
                break;
            }
            total += n;
        }
        co_return total;
    }

    /// 裸 socket 读到对端关闭为止，返回收到的字节。超时（\p limit 内未见 EOF）时
    /// \p closed 保持 false —— 用来区分「对端已关闭连接」与「连接仍挂着等下一请求」。
    net::awaitable<std::string>
    read_until_closed(net::ip::tcp::socket& sock, bool& closed, std::chrono::milliseconds limit)
    {
        using namespace net::experimental::awaitable_operators;
        std::string received;
        std::array<char, 4096> buf {};
        net::steady_timer timer(co_await net::this_coro::executor);
        closed = false;
        for (;;)
        {
            timer.expires_after(limit);
            auto res = co_await (sock.async_read_some(net::buffer(buf), net::as_tuple(net::use_awaitable))
                                 || timer.async_wait(net::as_tuple(net::use_awaitable)));
            if (res.index() != 0)
            {
                co_return received; // 超时：对端仍保持连接
            }
            auto&& [ec, n] = std::get<0>(res);
            if (ec)
            {
                closed = true;
                co_return received;
            }
            received.append(buf.data(), n);
        }
    }

} // namespace

// ===========================================================================
// Basic proxy forwarding
// ===========================================================================

TEST_CASE("proxy: GET forwards to upstream", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/resource",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("upstream-resource"), "text/plain"); });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/resource"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "upstream-resource");
        });
}

TEST_CASE("proxy: POST with body forwards to upstream", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct
                = UNWRAP(co_await upstream_client.async_post("/echo", std::string_view("direct-post"), "text/plain"sv));
            REQUIRE(direct.result() == httplib::http::status::ok);
            REQUIRE(as_string(direct) == "direct-post");

            auto resp = UNWRAP(
                co_await proxy_client.async_post("/api/echo", std::string_view("hello-proxy"), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "hello-proxy");
        });
}

TEST_CASE("proxy: GET empty body forwards to upstream", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/echo",
                [](server::request&, server::response& resp) { resp.set_string_content(std::string(), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct = UNWRAP(co_await upstream_client.async_get("/echo"));
            REQUIRE(direct.result() == httplib::http::status::ok);

            auto resp = UNWRAP(co_await proxy_client.async_get("/api/echo"));
            REQUIRE(resp.result() == httplib::http::status::ok);
        });
}

TEST_CASE("proxy: PUT with body forwards to upstream", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::put>(
                "/echo-put",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct
                = UNWRAP(co_await upstream_client.async_put("/echo-put", std::string_view("put-data"), "text/plain"sv));
            REQUIRE(direct.result() == httplib::http::status::ok);
            REQUIRE(as_string(direct) == "put-data");

            auto resp = UNWRAP(
                co_await proxy_client.async_put("/api/echo-put", std::string_view("put-data"), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "put-data");
        });
}

// ===========================================================================
// Status code forwarding
// ===========================================================================

TEST_CASE("proxy: status code 201", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/status/201"));
            REQUIRE(resp.result() == httplib::http::status::created);
        });
}

TEST_CASE("proxy: status code 404", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/status/404"));
            REQUIRE(resp.result() == httplib::http::status::not_found);
        });
}

TEST_CASE("proxy: status code 204", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/status/204"));
            REQUIRE(resp.result() == httplib::http::status::no_content);
        });
}

TEST_CASE("proxy: status code 304", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/status/304"));
            REQUIRE(resp.result() == httplib::http::status::not_modified);
        });
}

TEST_CASE("proxy: status code 102 (1xx)", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/status/102"));
            REQUIRE(resp.result() == httplib::http::status::processing);
        });
}

// ===========================================================================
// Header forwarding
// ===========================================================================

TEST_CASE("proxy: X-Forwarded-For is appended", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/headers",
                [](server::request& req, server::response& resp)
                {
                    auto xff = req["X-Forwarded-For"];
                    resp.set_string_content(std::string(xff), "text/plain");
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/headers"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp).find("127.0.0.1") != std::string::npos);
        });
}

TEST_CASE("proxy: strips hop-by-hop headers nominated by Connection", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/hop",
                [](server::request& req, server::response& resp)
                {
                    std::string body = req.has("X-Drop") ? "drop" : "kept";
                    body += req.has("X-Also-Drop") ? ";drop" : ";kept";
                    body += req.has("X-Keep") ? ";keep" : ";missing";
                    resp.set_string_content(std::move(body), "text/plain");
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            httplib::headers hdrs;
            hdrs.set("Connection", " X-Drop , , X-Also-Drop ");
            hdrs.set("X-Drop", "1");
            hdrs.set("X-Also-Drop", "2");
            hdrs.set("X-Keep", "3");
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/hop", {}, hdrs));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "kept;kept;keep");
        });
}

TEST_CASE("proxy: Host header set to upstream host", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/check-host",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(std::string(req["Host"]), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/check-host"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == std::format("{}:{}", upstream_client.host(), upstream_client.port()));
        });
}

// ===========================================================================
// Error paths
// ===========================================================================

TEST_CASE("proxy: path not matching prefix returns 404", "[proxy]")
{
    run_proxy([](auto&) {},
              [](auto&, auto& proxy_client) -> net::awaitable<void>
              {
                  auto resp = UNWRAP(co_await proxy_client.async_get("/other/resource"));
                  REQUIRE(resp.result() == httplib::http::status::not_found);
              });
}

TEST_CASE("proxy: empty Content-Length:0 response", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/empty-ok",
                [](server::request&, server::response& resp) { resp.set_string_content(std::string(), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct = UNWRAP(co_await upstream_client.async_get("/empty-ok"));
            REQUIRE(direct.result() == httplib::http::status::ok);
            REQUIRE(as_string(direct).empty());

            auto resp = UNWRAP(co_await proxy_client.async_get("/api/empty-ok"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp).empty());
        });
}

// ===========================================================================
// Large body / repeated requests
// ===========================================================================

TEST_CASE("proxy: POST large body", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::post>(
                "/body-size",
                [](server::request& req, server::response& resp)
                {
                    auto body = as_string(req);
                    resp.set_string_content(std::to_string(body.size()), "text/plain");
                });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            std::string large_body(10000, 'x');
            auto direct = UNWRAP(co_await upstream_client.async_post("/body-size", large_body, "text/plain"sv));
            REQUIRE(direct.result() == httplib::http::status::ok);
            REQUIRE(as_string(direct) == "10000");

            auto resp = UNWRAP(co_await proxy_client.async_post("/api/body-size", large_body, "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "10000");
        });
}

TEST_CASE("proxy: POST with empty body", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct = UNWRAP(co_await upstream_client.async_post("/echo", std::string_view(""), "text/plain"sv));
            REQUIRE(direct.result() == httplib::http::status::ok);

            auto resp = UNWRAP(co_await proxy_client.async_post("/api/echo", std::string_view(""), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
        });
}

TEST_CASE("proxy: repeated requests", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get, httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/resource",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("upstream-resource"), "text/plain"); });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            for (int i = 0; i < 5; ++i)
            {
                auto resp1 = UNWRAP(co_await proxy_client.async_get("/api/resource"));
                REQUIRE(resp1.result() == httplib::http::status::ok);
                REQUIRE(as_string(resp1) == "upstream-resource");

                auto resp2 = UNWRAP(co_await proxy_client.async_post("/api/echo",
                                                                     std::string_view("p" + std::to_string(i)),
                                                                     "text/plain"sv));
                REQUIRE(resp2.result() == httplib::http::status::ok);
                REQUIRE(as_string(resp2) == "p" + std::to_string(i));
            }
        });
}

TEST_CASE("proxy: status 200/404/204 on same connection", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            for (int i = 0; i < 5; ++i)
            {
                auto r = UNWRAP(co_await proxy_client.async_get("/api/status/200"));
                REQUIRE(r.result() == httplib::http::status::ok);
                r = UNWRAP(co_await proxy_client.async_get("/api/status/404"));
                REQUIRE(r.result() == httplib::http::status::not_found);
                r = UNWRAP(co_await proxy_client.async_get("/api/status/204"));
                REQUIRE(r.result() == httplib::http::status::no_content);
            }
        });
}

TEST_CASE("proxy: mixed requests with body then status", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get, httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/status/:code",
                [](server::request& req, server::response& resp)
                {
                    auto code = std::stoi(std::string(req.path_param("code")));
                    resp.set_empty_content(static_cast<httplib::http::status>(code));
                });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            for (int i = 0; i < 5; ++i)
            {
                auto r = UNWRAP(co_await proxy_client.async_post("/api/echo",
                                                                 std::string_view("b" + std::to_string(i)),
                                                                 "text/plain"sv));
                REQUIRE(r.result() == httplib::http::status::ok);
                r = UNWRAP(co_await proxy_client.async_get("/api/status/404"));
                REQUIRE(r.result() == httplib::http::status::not_found);
                r = UNWRAP(co_await proxy_client.async_get("/api/status/200"));
                REQUIRE(r.result() == httplib::http::status::ok);
            }
        });
}

// ===========================================================================
// Redirect proxying
// ===========================================================================

TEST_CASE("proxy: redirect (301) proxying", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/redirect",
                [](server::request&, server::response& resp)
                { resp.set_redirect("/resource", httplib::http::status::moved_permanently); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto direct = UNWRAP(co_await upstream_client.async_get("/redirect"));
            REQUIRE(direct.result() == httplib::http::status::moved_permanently);

            auto resp = UNWRAP(co_await proxy_client.async_get("/api/redirect"));
            REQUIRE(resp.result() == httplib::http::status::moved_permanently);
        });
}

// ===========================================================================
// Proxy rewrites
// ===========================================================================

TEST_CASE("proxy: forwards Cookie header unchanged", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto u_host = u_ep.address().to_string();
            auto u_port = u_ep.port();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_host, u_port));

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/check-cookie",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(std::string(req["Cookie"]), "text/plain"); });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", proxy.local_endpoint().port());
            c.set_timeout(std::chrono::seconds(5));

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::cookie, "token=abc; Domain=upstream.com; Path=/api");
            httplib::client::request req(httplib::http::method::get, "/api/check-cookie", hdrs);
            auto resp = UNWRAP(co_await c.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto body = as_string(resp);
            // The Cookie request header is scoped per origin and must be forwarded
            // verbatim; Domain/Path are Set-Cookie attributes and must not be
            // injected into (or stripped from) the request's Cookie header.
            REQUIRE(body == "token=abc; Domain=upstream.com; Path=/api");
            REQUIRE(body.find("Domain=" + u_host) == std::string::npos);

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy: rewrites Referer to upstream", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto u_host = u_ep.address().to_string();
            auto u_port = u_ep.port();
            auto p_port = proxy.local_endpoint().port();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_host, u_port));

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/echo-referer",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(std::string(req[httplib::http::field::referer]), "text/plain"); });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", p_port);
            c.set_timeout(std::chrono::seconds(5));

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::referer,
                     std::format("http://127.0.0.1:{}/api/some-page?a=1&b=2#sec", p_port));
            httplib::client::request req(httplib::http::method::get, "/api/echo-referer", hdrs);
            auto resp = UNWRAP(co_await c.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto body = as_string(resp);
            REQUIRE(body.find(u_host) != std::string::npos);
            REQUIRE(body.find("/some-page?a=1&b=2#sec") != std::string::npos);
            REQUIRE(body.find("/api") == std::string::npos);

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy: forwards X-Forwarded-Proto and X-Forwarded-Host", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto u_host = u_ep.address().to_string();
            auto u_port = u_ep.port();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_host, u_port));

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/echo-headers",
                [](server::request& req, server::response& resp)
                {
                    auto proto = req["X-Forwarded-Proto"];
                    auto host = req["X-Forwarded-Host"];
                    resp.set_string_content(std::format("proto={} host={}", std::string(proto), std::string(host)),
                                            "text/plain");
                });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", proxy.local_endpoint().port());
            c.set_timeout(std::chrono::seconds(5));
            auto resp = UNWRAP(co_await c.async_get("/api/echo-headers"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto body = as_string(resp);
            REQUIRE(body.find("proto=http") != std::string::npos);
            REQUIRE(body.find("host=127.0.0.1:") != std::string::npos);

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

// ===========================================================================
// Redirect location rewriting
// ===========================================================================

TEST_CASE("proxy: rewrites redirect Location", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto u_host = u_ep.address().to_string();
            auto u_port = u_ep.port();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_host, u_port));

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/redirect-me",
                [&](server::request&, server::response& resp)
                {
                    resp.set_redirect(std::format("http://{}:{}/new-place", u_host, u_port),
                                      httplib::http::status::moved_permanently);
                });
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/redirect-root",
                [&](server::request&, server::response& resp)
                { resp.set_redirect(std::format("http://{}:{}/", u_host, u_port), httplib::http::status::found); });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", proxy.local_endpoint().port());
            c.set_timeout(std::chrono::seconds(5));
            c.set_max_redirects(0);

            auto resp = UNWRAP(co_await c.async_get("/api/redirect-me"));
            REQUIRE(resp.result() == httplib::http::status::moved_permanently);
            REQUIRE(std::string(resp["Location"]) == "/api/new-place");

            auto resp2 = UNWRAP(co_await c.async_get("/api/redirect-root"));
            REQUIRE(resp2.result() == httplib::http::status::found);
            REQUIRE(std::string(resp2["Location"]) == "/api/");

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy: rewrites redirect Location with base path", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto u_host = u_ep.address().to_string();
            auto u_port = u_ep.port();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}/qqq", u_host, u_port));

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/qqq/redirect-me",
                [&](server::request&, server::response& resp)
                {
                    resp.set_redirect(std::format("http://{}:{}/new-place", u_host, u_port),
                                      httplib::http::status::moved_permanently);
                });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", proxy.local_endpoint().port());
            c.set_timeout(std::chrono::seconds(5));
            c.set_max_redirects(0);

            auto resp = UNWRAP(co_await c.async_get("/api/redirect-me"));
            REQUIRE(resp.result() == httplib::http::status::moved_permanently);
            REQUIRE(std::string(resp["Location"]) == "/api/new-place");

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

// ===========================================================================
// Proxy interceptor
// ===========================================================================

TEST_CASE("proxy: interceptor all steps called", "[proxy]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            auto p_ep = proxy.local_endpoint();
            auto u_url = std::format("http://{}:{}", u_ep.address().to_string(), u_ep.port());

            upstream.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(std::string(req.as_string()), "text/plain"); });

            std::atomic<int> req_called { 0 }, req_body_called { 0 }, resp_called { 0 }, resp_body_called { 0 };

            struct test_interceptor : server::proxy_interceptor
            {
                std::atomic<int>* req_called;
                std::atomic<int>* req_body_called;
                std::atomic<int>* resp_called;
                std::atomic<int>* resp_body_called;

                net::awaitable<void>
                on_upstream_request(server::request&, httplib::headers&, std::string const&) override
                {
                    (*req_called)++;
                    co_return;
                }
                net::awaitable<void>
                on_upstream_request_body(net::const_buffer, bool) override
                {
                    (*req_body_called)++;
                    co_return;
                }
                net::awaitable<void>
                on_upstream_response(server::request&, httplib::http::status, httplib::headers const&) override
                {
                    (*resp_called)++;
                    co_return;
                }
                net::awaitable<void>
                on_upstream_response_body(net::const_buffer, bool) override
                {
                    (*resp_body_called)++;
                    co_return;
                }
            };

            proxy.set_reverse_proxy("/api/*",
                                    u_url,
                                    [&](server::request&) -> std::shared_ptr<server::proxy_interceptor>
                                    {
                                        auto ti = std::make_shared<test_interceptor>();
                                        ti->req_called = &req_called;
                                        ti->req_body_called = &req_body_called;
                                        ti->resp_called = &resp_called;
                                        ti->resp_body_called = &resp_body_called;
                                        return ti;
                                    });

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), p_ep.address().to_string(), p_ep.port());
            c.set_timeout(std::chrono::seconds(5));
            auto resp = UNWRAP(co_await c.async_post("/api/echo", std::string_view("hello"), "text/plain"sv));

            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_string(resp) == "hello");
            REQUIRE(req_called.load() == 1);
            REQUIRE(req_body_called.load() >= 1);
            REQUIRE(resp_called.load() == 1);
            REQUIRE(resp_body_called.load() >= 1);

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

// ===========================================================================
// WebSocket forwarding
// ===========================================================================

TEST_CASE("ws-forward echo", "[proxy][ws-forward]")
{
    net::thread_pool ioc { 2 };
    server::http_server upstream(ioc.get_executor());
    server::http_server proxy(ioc.get_executor());

    upstream.listen("127.0.0.1", 0);
    proxy.listen("127.0.0.1", 0);
    upstream.run();
    proxy.run();

    auto upstream_ep = upstream.local_endpoint();
    auto proxy_ep = proxy.local_endpoint();
    std::string upstream_url = std::format("ws://{}:{}", upstream_ep.address().to_string(), upstream_ep.port());

    upstream.router().set_ws_handler(
        "/extra-path",
        [](server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
        [](server::websocket_conn::weak_ptr wp, websocket_message msg) -> net::awaitable<void>
        {
            if (auto c = wp.lock())
            {
                c->send(std::move(msg));
            }
            co_return;
        },
        [](server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void> { co_return; });

    proxy.set_ws_forward("/ws/*", upstream_url);

    client::ws_client ws(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());
    std::vector<std::string> received;
    std::string large_data(1024 * 64, 'X');
    for (std::size_t i = 0; i < large_data.size(); ++i)
    {
        large_data[i] = static_cast<char>(i % 256);
    }

    ws.run(
        "/ws/extra-path",
        [&](boost::system::error_code ec) -> net::awaitable<void>
        {
            REQUIRE(!ec);
            ws.send(websocket_message("hello-forward", false));
            ws.send(websocket_message("message-two", false));
            ws.send(websocket_message(large_data, true));
            ws.send(websocket_message("final", false));
            co_return;
        },
        [&](websocket_message msg) -> net::awaitable<void>
        {
            received.emplace_back(msg.data());
            if (received.size() >= 4)
            {
                ws.close();
            }
            co_return;
        },
        [](boost::system::error_code) -> net::awaitable<void> { co_return; });

    std::this_thread::sleep_for(std::chrono::seconds(5));

    upstream.stop();
    proxy.stop();
    ioc.join();

    REQUIRE(received.size() == 4);
    REQUIRE(received[0] == "hello-forward");
    REQUIRE(received[1] == "message-two");
    REQUIRE(received[2] == large_data);
    REQUIRE(received[3] == "final");
}

TEST_CASE("ws-forward stress: concurrent connections + shutdown", "[proxy][ws-forward]")
{
    net::thread_pool ioc { 2 };
    server::http_server upstream(ioc.get_executor());
    server::http_server proxy(ioc.get_executor());

    upstream.listen("127.0.0.1", 0);
    proxy.listen("127.0.0.1", 0);
    upstream.run();
    proxy.run();

    auto upstream_ep = upstream.local_endpoint();
    auto proxy_ep = proxy.local_endpoint();
    std::string upstream_url = std::format("ws://{}:{}", upstream_ep.address().to_string(), upstream_ep.port());

    constexpr int kConnections = 6;
    std::atomic<int> total_sent { 0 };
    std::atomic<int> total_recv { 0 };
    std::atomic<bool> stop_flag { false };

    upstream.router().set_ws_handler(
        "/echo",
        [](server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
        [&](server::websocket_conn::weak_ptr wp, websocket_message msg) -> net::awaitable<void>
        {
            ++total_recv;
            if (auto c = wp.lock())
            {
                c->send(std::move(msg));
            }
            co_return;
        },
        [](server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void> { co_return; });

    proxy.set_ws_forward("/ws/*", upstream_url);

    std::vector<std::unique_ptr<client::ws_client>> clients;

    for (int i = 0; i < kConnections; ++i)
    {
        auto ws
            = std::make_unique<client::ws_client>(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());
        clients.push_back(std::move(ws));
    }

    for (auto& c : clients)
    {
        c->run(
            "/ws/echo",
            [&, ws = c.get()](boost::system::error_code ec) -> net::awaitable<void>
            {
                if (!ec)
                {
                    for (int j = 0; j < 2000 && !stop_flag.load(); ++j)
                    {
                        ws->send(websocket_message(std::format("{}", j), false));
                        ++total_sent;
                    }
                }
                co_return;
            },
            [](websocket_message) -> net::awaitable<void> { co_return; },
            [&](boost::system::error_code) -> net::awaitable<void> { co_return; });
    }

    std::this_thread::sleep_for(std::chrono::seconds(3));
    stop_flag.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    upstream.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    proxy.stop();
    ioc.join();

    REQUIRE(total_sent.load() > 0);
    REQUIRE(total_recv.load() > 0);
}

TEST_CASE("ws-interceptor: messages intercepted", "[proxy][ws-forward]")
{
    net::thread_pool ioc { 2 };
    server::http_server upstream(ioc.get_executor());
    server::http_server proxy(ioc.get_executor());

    upstream.listen("127.0.0.1", 0);
    proxy.listen("127.0.0.1", 0);
    upstream.run();
    proxy.run();

    auto upstream_ep = upstream.local_endpoint();
    auto proxy_ep = proxy.local_endpoint();
    std::string upstream_url = std::format("ws://{}:{}", upstream_ep.address().to_string(), upstream_ep.port());

    upstream.router().set_ws_handler(
        "/echo",
        [](server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
        [](server::websocket_conn::weak_ptr wp, websocket_message msg) -> net::awaitable<void>
        {
            if (auto c = wp.lock())
            {
                c->send(std::move(msg));
            }
            co_return;
        },
        [](server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void> { co_return; });

    std::atomic<int> req_called { 0 }, client_msg_called { 0 }, upstream_msg_called { 0 };

    struct test_ws_interceptor : server::ws_interceptor
    {
        std::atomic<int>* req_called;
        std::atomic<int>* client_msg_called;
        std::atomic<int>* upstream_msg_called;

        net::awaitable<void>
        on_upstream_request(server::request&, httplib::headers&, std::string const&) override
        {
            (*req_called)++;
            co_return;
        }
        net::awaitable<void>
        on_upstream_send(std::string_view, bool) override
        {
            (*client_msg_called)++;
            co_return;
        }
        net::awaitable<void>
        on_upstream_recv(std::string_view, bool) override
        {
            (*upstream_msg_called)++;
            co_return;
        }
    };

    proxy.set_ws_forward("/ws/*",
                         upstream_url,
                         [&](server::request&) -> std::shared_ptr<server::ws_interceptor>
                         {
                             auto ti = std::make_shared<test_ws_interceptor>();
                             ti->req_called = &req_called;
                             ti->client_msg_called = &client_msg_called;
                             ti->upstream_msg_called = &upstream_msg_called;
                             return ti;
                         });

    client::ws_client ws(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());
    std::vector<std::string> received;

    ws.run(
        "/ws/echo",
        [&](boost::system::error_code ec) -> net::awaitable<void>
        {
            REQUIRE(!ec);
            ws.send(websocket_message("hello", false));
            ws.send(websocket_message("world", false));
            ws.send(websocket_message("done", false));
            co_return;
        },
        [&](websocket_message msg) -> net::awaitable<void>
        {
            received.emplace_back(msg.data());
            if (received.size() >= 3)
            {
                ws.close();
            }
            co_return;
        },
        [](boost::system::error_code) -> net::awaitable<void> { co_return; });

    std::this_thread::sleep_for(std::chrono::seconds(5));
    upstream.stop();
    proxy.stop();
    ioc.join();

    REQUIRE(received.size() == 3);
    REQUIRE(received[0] == "hello");
    REQUIRE(received[1] == "world");
    REQUIRE(received[2] == "done");
    REQUIRE(req_called.load() == 1);
    REQUIRE(client_msg_called.load() == 3);
    REQUIRE(upstream_msg_called.load() == 3);
}

TEST_CASE("ws-forward multi-backend: round-robin across upstreams", "[proxy][ws-forward]")
{
    net::thread_pool ioc { 4 };
    server::http_server upstream1(ioc.get_executor());
    server::http_server upstream2(ioc.get_executor());

    auto install_echo = [](server::http_server& srv, std::string const& tag)
    {
        srv.router().set_ws_handler(
            "/echo",
            [](server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
            [tag](server::websocket_conn::weak_ptr wp, websocket_message msg)
            {
                if (auto c = wp.lock())
                {
                    c->send(websocket_message(std::string(tag) + std::string(msg.view()), msg.is_binary()));
                }
            },
            [](server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void> { co_return; });
    };
    install_echo(upstream1, "u1");
    install_echo(upstream2, "u2");

    auto e1 = upstream1.listen("127.0.0.1", 0).local_endpoint();
    auto e2 = upstream2.listen("127.0.0.1", 0).local_endpoint();

    std::vector<server::upstream_backend> backends {
        server::upstream_backend { std::format("ws://{}:{}", e1.address().to_string(), e1.port()) },
        server::upstream_backend { std::format("ws://{}:{}", e2.address().to_string(), e2.port()) },
    };

    server::http_server proxy(ioc.get_executor());
    proxy.set_ws_forward("/ws/*", backends, server::upstream_locator::round_robin);
    proxy.listen("127.0.0.1", 0);
    auto pep = proxy.local_endpoint();

    upstream1.run();
    upstream2.run();
    proxy.run();

    constexpr int kConnections = 6;
    std::mutex mu;
    std::vector<std::string> tags;
    std::vector<std::unique_ptr<client::ws_client>> clients;
    clients.reserve(kConnections);

    for (int i = 0; i < kConnections; ++i)
    {
        auto ws = std::make_unique<client::ws_client>(ioc.get_executor(), pep.address().to_string(), pep.port());
        ws->run(
            "/ws/echo",
            [ws = ws.get()](boost::system::error_code ec) -> net::awaitable<void>
            {
                if (!ec)
                {
                    ws->send(websocket_message("hello", false));
                }
                co_return;
            },
            [&mu, &tags](websocket_message msg) -> net::awaitable<void>
            {
                {
                    std::scoped_lock lk(mu);
                    tags.emplace_back(msg.view().substr(0, 2));
                }
                co_return;
            },
            [](boost::system::error_code) -> net::awaitable<void> { co_return; });
        clients.push_back(std::move(ws));
    }

    std::this_thread::sleep_for(std::chrono::seconds(5));

    upstream1.stop();
    upstream2.stop();
    proxy.stop();
    ioc.join();

    REQUIRE(tags.size() == kConnections);
    CHECK(std::count(tags.begin(), tags.end(), "u1") == kConnections / 2);
    CHECK(std::count(tags.begin(), tags.end(), "u2") == kConnections / 2);
}

TEST_CASE("CONNECT: rejected by default", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/",
                [](server::request&, server::response& resp) { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            // 未注册任何 CONNECT 目标 => 路由未命中 => 404（默认拒绝，不会建立隧道）。
            httplib::client::request req(httplib::http::method::connect, "example.com:80");
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::not_found);
            co_return;
        });
}

TEST_CASE("CONNECT: proxy rejection maps to client error", "[proxy]")
{
    net::io_context ioc;

    server::http_server proxy(ioc.get_executor());
    proxy.router().set_connect_handler("*",
                                       [](server::request&, server::response& resp)
                                       { resp.set_empty_content(http::status::proxy_authentication_required); });
    proxy.listen("127.0.0.1", 0);
    auto const proxy_ep = proxy.local_endpoint();
    proxy.run();

    boost::system::error_code ec;
    auto seen = http::status::unknown;
    bool open_after_rejection = true;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            client::proxy_client pc(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());

            co_await pc.async_connect("example.com:80", {}, ec);
            seen = pc.http_status();
            open_after_rejection = pc.is_open();

            co_await pc.async_close();
            proxy.stop();
        },
        net::detached);

    ioc.run();

    REQUIRE(ec == client::make_error_code(client::error::http_status));
    REQUIRE(seen == http::status::proxy_authentication_required);
    REQUIRE_FALSE(open_after_rejection);
}

TEST_CASE("CONNECT: route handler can approve", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    bool handler_called = false;

    run(
        [&](auto& server)
        {
            server.router().set_connect_handler(
                "example.com:80",
                [&](server::request& req, server::response& resp) -> net::awaitable<void>
                {
                    REQUIRE(req.target() == "example.com:80");
                    handler_called = true;
                    // CONNECT 与普通方法一致：必须显式给出 2xx 才会放行进入隧道。
                    resp.set_empty_content(httplib::http::status::ok);
                    co_return;
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::connect, "example.com:80");
            co_await client.async_send_request(req);
            REQUIRE(handler_called);
            co_return;
        });
}

TEST_CASE("CONNECT: route handler can reject", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    run(
        [](auto& server)
        {
            server.router().set_connect_handler("example.com:80",
                                                [](server::request& req, server::response& resp) -> net::awaitable<void>
                                                {
                                                    resp.set_error_content(httplib::http::status::forbidden);
                                                    co_return;
                                                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::connect, "example.com:80");
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::forbidden);
            co_return;
        });
}

TEST_CASE("CONNECT: wildcard handler matches any target", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    bool handler_called = false;

    run(
        [&](auto& server)
        {
            server.router().set_connect_handler(
                "*",
                [&](server::request& req, server::response& resp) -> net::awaitable<void>
                {
                    handler_called = true;
                    resp.set_empty_content(httplib::http::status::ok);
                    co_return;
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::connect, "any.host:443");
            co_await client.async_send_request(req);
            REQUIRE(handler_called);
            co_return;
        });
}

TEST_CASE("CONNECT: path-specific handlers don't interfere", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    run(
        [](auto& server)
        {
            server.router().set_connect_handler("allowed.host:80",
                                                [](server::request&, server::response& resp) -> net::awaitable<void>
                                                {
                                                    resp.set_empty_content(httplib::http::status::ok);
                                                    co_return;
                                                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            // 只注册了 allowed.host:80；其它目标没有路由 => 404，不会被误放行。
            httplib::client::request req(httplib::http::method::connect, "other.host:80");
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::not_found);
            co_return;
        });
}

TEST_CASE("CONNECT: empty handler does not tunnel (explicit 2xx required)", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    bool handler_called = false;

    run(
        [&](auto& server)
        {
            server.router().set_connect_handler("*",
                                                [&](server::request&, server::response&) -> net::awaitable<void>
                                                {
                                                    handler_called = true;
                                                    co_return;
                                                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            // handler 未设置状态 => 响应保持默认 404 => 不满足 <300，拒绝建隧。
            httplib::client::request req(httplib::http::method::connect, "any.host:443");
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(handler_called);
            REQUIRE(resp.result() == httplib::http::status::not_found);
            co_return;
        });
}

TEST_CASE("CONNECT: global middleware, route Aspects and post-routing all run", "[proxy]")
{
    using test_common::run;
    using test_common::setup_logger;

    struct order_mw
    {
        std::string name;
        std::shared_ptr<std::vector<std::string>> order;
        bool
        before(httplib::server::request&, httplib::server::response&)
        {
            order->push_back(name + "_before");
            return true;
        }
        bool
        after(httplib::server::request&, httplib::server::response&)
        {
            order->push_back(name + "_after");
            return true;
        }
    };

    auto order = std::make_shared<std::vector<std::string>>();
    order_mw global { "global", order };

    run(
        [&](auto& server)
        {
            server.router().use(global);
            server.router().set_post_routing_handler(
                [order](httplib::server::request&, httplib::server::response&) -> net::awaitable<void>
                {
                    order->push_back("post_routing");
                    co_return;
                });
            server.router().set_connect_handler(
                "example.com:80",
                [order](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    order->push_back("handler");
                    resp.set_error_content(httplib::http::status::forbidden);
                    co_return;
                },
                order_mw { "route", order });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::connect, "example.com:80");
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::forbidden);
            REQUIRE(*order
                    == std::vector<std::string> { "global_before",
                                                  "route_before",
                                                  "handler",
                                                  "route_after",
                                                  "global_after",
                                                  "post_routing" });
            co_return;
        });
}

TEST_CASE("CONNECT: tunnel forwards data bidirectionally", "[proxy]")
{
    net::io_context ioc;

    tcp::acceptor echo_acceptor(ioc);
    echo_acceptor.open(tcp::v4());
    echo_acceptor.bind(tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));
    echo_acceptor.listen();
    auto echo_port = echo_acceptor.local_endpoint().port();

    std::atomic<int> echo_recv_bytes { -1 };
    std::string echo_data;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sock = co_await echo_acceptor.async_accept(net::use_awaitable);
            std::vector<char> buf(64);
            boost::system::error_code ec;
            auto n = co_await sock.async_read_some(net::buffer(buf), net::use_awaitable);
            echo_recv_bytes = static_cast<int>(n);
            echo_data = std::string(buf.data(), n);
            if (n > 0)
            {
                co_await net::async_write(sock, net::buffer(buf, n), net::use_awaitable);
            }
            sock.shutdown(tcp::socket::shutdown_send, ec);
            sock.close(ec);
        },
        net::detached);

    httplib::server::http_server proxy(ioc.get_executor());
    proxy.router().set_connect_handler(
        "*",
        [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
        {
            // 显式放行：2xx 才会建立隧道。
            resp.set_empty_content(httplib::http::status::ok);
            co_return;
        });
    proxy.listen("127.0.0.1", 0);
    auto proxy_ep = proxy.local_endpoint();
    proxy.run();

    bool tunnel_ok = false;
    bool status_ok = false;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            httplib::client::proxy_client pc(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());

            boost::system::error_code ec;
            co_await pc.async_connect(std::format("127.0.0.1:{}", echo_port), {}, ec);
            if (ec)
            {
                proxy.stop();
                co_return;
            }
            status_ok = pc.http_status() == http::status::ok;

            co_await pc.async_write(net::buffer(std::string("ping")), ec);

            std::vector<char> recv(64);
            auto n = co_await pc.async_read_some(net::buffer(recv), ec);
            if (!ec && n == 4 && std::string_view(recv.data(), 4) == "ping")
            {
                tunnel_ok = true;
            }

            pc.close();
            proxy.stop();
        },
        net::detached);

    ioc.run();

    REQUIRE(tunnel_ok);
    REQUIRE(status_ok);
    REQUIRE(echo_recv_bytes.load() == 4);
    REQUIRE(echo_data == "ping");
}

// 回归：隧道读失败后必须关闭底层流。修复前 async_read_some 里的 close 位于 co_return
// 之后（死代码），socket 会一直开着占住 fd/SSL 对象，而 is_open() 仍返回 true。
TEST_CASE("CONNECT: read failure closes the tunnel", "[proxy]")
{
    net::io_context ioc;

    tcp::acceptor upstream_acceptor(ioc);
    upstream_acceptor.open(tcp::v4());
    upstream_acceptor.bind(tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));
    upstream_acceptor.listen();
    auto upstream_port = upstream_acceptor.local_endpoint().port();

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            // 隧道建好后立刻关闭，客户端下一次读只会拿到 eof。
            auto sock = co_await upstream_acceptor.async_accept(net::use_awaitable);
            boost::system::error_code ignored;
            sock.shutdown(tcp::socket::shutdown_both, ignored);
            sock.close(ignored);
        },
        net::detached);

    httplib::server::http_server proxy(ioc.get_executor());
    proxy.router().set_connect_handler(
        "*",
        [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
        {
            // 显式放行：2xx 才会建立隧道。
            resp.set_empty_content(httplib::http::status::ok);
            co_return;
        });
    proxy.listen("127.0.0.1", 0);
    auto proxy_ep = proxy.local_endpoint();
    proxy.run();

    bool read_failed = false;
    bool closed_after_failure = false;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            httplib::client::proxy_client pc(ioc.get_executor(), proxy_ep.address().to_string(), proxy_ep.port());

            boost::system::error_code ec;
            co_await pc.async_connect(std::format("127.0.0.1:{}", upstream_port), {}, ec);
            if (ec)
            {
                proxy.stop();
                co_return;
            }

            std::vector<char> buf(64);
            co_await pc.async_read_some(net::buffer(buf), ec);
            read_failed = static_cast<bool>(ec);
            closed_after_failure = !pc.is_open();

            pc.close();
            proxy.stop();
        },
        net::detached);

    ioc.run();

    REQUIRE(read_failed);
    REQUIRE(closed_after_failure);
}

TEST_CASE("proxy: chunked request body forwarded", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](server::request& req, server::response& resp)
                { resp.set_string_content(as_string(req), "text/plain"); });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto writer = proxy_client.create_lazy_request();
            co_await writer->write_header(httplib::http::method::post, "/api/echo", {});
            co_await writer->write_body(net::buffer(std::string("Hello")), true);
            co_await writer->write_body(net::buffer(std::string(" World")), false);
            auto resp = co_await writer->read_response_lazy();
            REQUIRE(resp.has_value());
            REQUIRE(resp->result() == httplib::http::status::ok);
            auto body = co_await resp->read_string();
            REQUIRE(body == "Hello World");
        });
}

TEST_CASE("proxy: Set-Cookie Domain dropped for IP public host", "[proxy]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/set-cookie",
                [](server::request&, server::response& resp)
                {
                    resp.base().insert(httplib::http::field::set_cookie,
                                       "sid=abc; Domain=upstream.internal; Path=/api");
                    resp.base().insert(httplib::http::field::set_cookie, "theme=dark; Path=/");
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [](auto& upstream_client, auto& proxy_client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await proxy_client.async_get("/api/set-cookie"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            std::vector<std::string> cookies;
            for (auto const& f : resp.base().fields())
            {
                if (f.name() == httplib::http::field::set_cookie)
                {
                    cookies.push_back(std::string(f.value()));
                }
            }
            REQUIRE(cookies.size() == 2);
            auto has_cookie = [&](std::string_view name)
            {
                return std::find_if(cookies.begin(),
                                    cookies.end(),
                                    [&](std::string const& c) { return c.rfind(name, 0) == 0; })
                       != cookies.end();
            };
            REQUIRE(has_cookie("sid="));
            REQUIRE(has_cookie("theme="));
            bool leaked
                = std::any_of(cookies.begin(),
                              cookies.end(),
                              [](std::string const& c) { return c.find("upstream.internal") != std::string::npos; });
            // The upstream's internal Domain must not leak to the public client;
            // with an IP public host it is dropped so the cookie stays host-only.
            REQUIRE_FALSE(leaked);
            bool domain_set = std::any_of(cookies.begin(),
                                          cookies.end(),
                                          [](std::string const& c) { return c.find("Domain=") != std::string::npos; });
            REQUIRE_FALSE(domain_set);
            auto sid = has_cookie("sid=") ? *std::find_if(cookies.begin(),
                                                          cookies.end(),
                                                          [](std::string const& c) { return c.rfind("sid=", 0) == 0; })
                                          : std::string();
            REQUIRE(sid.find("Path=/api") != std::string::npos);
        });
}

TEST_CASE("proxy: Set-Cookie Domain rewritten to public hostname", "[proxy]")
{
    net::io_context ioc;

    std::unique_ptr<server::http_server> upstream;
    std::unique_ptr<server::http_server> proxy;
    std::string received;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            upstream = std::make_unique<server::http_server>(ioc.get_executor());
            proxy = std::make_unique<server::http_server>(ioc.get_executor());
            upstream->router().template set_http_handler<httplib::http::method::get>(
                "/set-cookie",
                [](server::request&, server::response& resp)
                {
                    resp.base().insert(httplib::http::field::set_cookie,
                                       "sid=abc; Domain=upstream.internal; Path=/api");
                    resp.set_string_content(std::string_view("ok"), "text/plain");
                });
            upstream->listen("127.0.0.1", 0);
            proxy->listen("127.0.0.1", 0);
            auto u_ep = upstream->local_endpoint();
            proxy->set_reverse_proxy("/api/*", std::format("http://{}:{}", u_ep.address().to_string(), u_ep.port()));
            upstream->run();
            proxy->run();

            tcp::socket sock(ioc.get_executor());
            co_await sock.async_connect(proxy->local_endpoint(), net::use_awaitable);
            std::string raw = "GET /api/set-cookie HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n";
            co_await net::async_write(sock, net::buffer(raw), net::use_awaitable);

            std::array<char, 8192> buf {};
            for (;;)
            {
                boost::system::error_code ec;
                auto n = co_await sock.async_read_some(net::buffer(buf), net::use_awaitable);
                received.append(buf.data(), n);
                if (received.find("\r\n\r\n") != std::string::npos)
                {
                    break;
                }
                if (ec == boost::asio::error::eof)
                {
                    break;
                }
            }
            sock.close();
            proxy->stop();
            upstream->stop();
        },
        net::detached);

    ioc.run();

    REQUIRE(received.find("Set-Cookie: sid=abc;Domain=api.example.com;Path=/api") != std::string::npos);
    REQUIRE(received.find("upstream.internal") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Streaming relay
// ---------------------------------------------------------------------------
TEST_CASE("proxy: relays streamed response body without truncation", "[proxy][stream]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/stream",
                [](server::request&, server::response& resp) -> net::awaitable<void>
                { co_await stream_chunks(resp, 5, std::chrono::milliseconds(100)); });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            client::request req(httplib::http::method::get, "/api/stream");
            auto resp = UNWRAP(co_await proxy_client.async_send_request(req, client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);

            boost::system::error_code ec;
            auto total = co_await read_all(resp, ec);
            INFO("read error: " << ec.message() << ", bytes=" << total);
            REQUIRE_FALSE(ec);
            REQUIRE(total == 5);
        });
}

// 隐藏用例（`[.` 前缀 = 默认不跑）：需要 65s 才能越过反代连接池 60s 的空闲窗口，
// 专门锁住「上游交换按空闲计时而非总时长」这一语义 —— timeout_policy::overall 会在
// 建连后 60s 处掐断任意在途流，step 则一直转发到上游正常收尾。
// 手动运行：httplib_test_proxy.exe "[.slow]"
TEST_CASE("proxy: stream outliving the idle window is not cut", "[.slow][proxy][stream]")
{
    run_proxy(
        [](auto& upstream)
        {
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/stream",
                [](server::request&, server::response& resp) -> net::awaitable<void>
                { co_await stream_chunks(resp, 65, std::chrono::seconds(1)); });
        },
        [](auto&, auto& proxy_client) -> net::awaitable<void>
        {
            // 测试客户端自己也不能用 10s 的整体超时。
            proxy_client.set_timeout(std::chrono::minutes(5));

            client::request req(httplib::http::method::get, "/api/stream");
            auto resp = UNWRAP(co_await proxy_client.async_send_request(req, client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);

            boost::system::error_code ec;
            auto total = co_await read_all(resp, ec);
            INFO("read error: " << ec.message() << ", bytes=" << total);
            REQUIRE_FALSE(ec);
            REQUIRE(total == 65);
        });
}

// 上游在 body 中途死亡（没写 chunked 终止块就断开）时，反代必须把下游连接标脏关闭：
// 半截 chunked body 与 Content-Length 都不可能补齐，复用该连接会让客户端把下一条
// 响应当成这条 body 的延续。用裸 socket 判定「已关闭」与「仍挂着等下一请求」。
TEST_CASE("proxy: truncated upstream body closes the downstream connection", "[proxy][stream][truncate]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            server::http_server proxy(pool.get_executor());

            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/truncated",
                [](server::request&, server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    co_await cw->write_header(httplib::http::status::ok, httplib::headers {});
                    co_await cw->write_body(net::buffer("partial", 7), true);
                    // 上游 handler 崩溃：既不写终止块，也不返回正常响应。
                    throw std::runtime_error("upstream died mid-body");
                });

            upstream.listen("127.0.0.1", 0);
            proxy.listen("127.0.0.1", 0);
            auto u_ep = upstream.local_endpoint();
            proxy.set_reverse_proxy("/api/*", std::format("http://{}:{}", u_ep.address().to_string(), u_ep.port()));
            upstream.run();
            proxy.run();

            net::ip::tcp::socket sock(co_await net::this_coro::executor);
            co_await sock.async_connect({ net::ip::make_address("127.0.0.1"), proxy.local_endpoint().port() },
                                        net::use_awaitable);
            auto request = std::string("GET /api/truncated HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            co_await net::async_write(sock, net::buffer(request), net::use_awaitable);

            bool closed = false;
            auto received = co_await read_until_closed(sock, closed, std::chrono::seconds(3));
            INFO("received: " << received);
            REQUIRE(received.find("Transfer-Encoding: chunked") != std::string::npos);
            REQUIRE(received.find("partial") != std::string::npos);
            // 关键断言：连接必须被对端关闭。未标脏时 session 会复用它等下一条请求，
            // 残留的半截 chunked body 就会污染后续响应。
            REQUIRE(closed);

            upstream.stop();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}
