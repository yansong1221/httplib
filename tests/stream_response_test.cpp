// =============================================================================
// 流式响应生命周期回归：handler 写出响应头后未以 more=false 收尾时，连接必须
// 标脏关闭；正常收尾则保持 keep-alive。覆盖低层 stream_writer / SSE / NDJSON。
// =============================================================================
#include "common.hpp"
#include "httplib/server/ndjson_writer.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/sse_writer.hpp"
#include "httplib/server/stream_writer.hpp"
#include "httplib/util/use_awaitable.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/steady_timer.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <exception>
#include <string>
#include <string_view>

using namespace std::string_view_literals;
namespace net = httplib::net;

namespace
{

    template <typename Setup, typename Exchange>
    void
    run_with_ep(Setup&& setup, Exchange&& exchange)
    {
        net::thread_pool pool { 1 };
        std::exception_ptr err;

        net::co_spawn(
            pool.get_executor(),
            [&]() -> net::awaitable<void>
            {
                httplib::server::http_server server(pool.get_executor());
                test_common::setup_logger(server);
                setup(server);
                server.listen("127.0.0.1", 0);
                auto ep = server.local_endpoint();
                server.run();

                co_await exchange(ep);

                server.stop();
            },
            [&](std::exception_ptr e) { err = e; });

        pool.join();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    struct stream_raw_result
    {
        std::string bytes;
    };

    /// 裸 TCP 连接，一次性写出 payload，读到 EOF/对端关闭/看门狗超时为止。
    net::awaitable<stream_raw_result>
    stream_raw_exchange(httplib::tcp::endpoint ep, std::string_view payload, std::chrono::milliseconds budget)
    {
        auto ex = co_await net::this_coro::executor;
        net::ip::tcp::socket sock { ex };
        net::steady_timer watchdog { ex, budget };
        char buf[8192];
        stream_raw_result out;

        watchdog.async_wait(
            [&](boost::system::error_code ec)
            {
                if (!ec)
                {
                    boost::system::error_code close_ec;
                    sock.close(close_ec);
                }
            });

        co_await sock.async_connect(ep, net::use_awaitable);
        co_await net::async_write(sock, net::buffer(payload), net::use_awaitable);
        boost::system::error_code sec;
        sock.shutdown(net::socket_base::shutdown_send, sec);

        for (;;)
        {
            boost::system::error_code ec;
            auto n = co_await sock.async_read_some(net::buffer(buf), httplib::util::net_awaitable[ec]);
            if (ec)
            {
                break;
            }
            out.bytes.append(buf, n);
        }

        watchdog.cancel();
        co_await watchdog.async_wait(net::use_awaitable);
        co_return out;
    }

    std::string
    stream_pipelined(std::string_view first, std::string_view second)
    {
        std::string out;
        out.append("GET ").append(first).append(" HTTP/1.1\r\nHost: localhost\r\n\r\n");
        out.append("GET ").append(second).append(" HTTP/1.1\r\nHost: localhost\r\n\r\n");
        return out;
    }

    /// 流式响应已发出探针字节但未收尾：连接必须在第二个请求被应答前关闭。
    void
    require_stream_closed(std::string_view bytes, std::string_view probe)
    {
        auto pos = bytes.find(probe);
        INFO("流式未收尾却复用了连接，原始流截取: "
             << (bytes.size() > 120 ? bytes.substr(0, 120) : bytes));
        REQUIRE(pos != std::string_view::npos);
        REQUIRE(bytes.find("HTTP/1.", pos + probe.size()) == std::string_view::npos);
    }

} // namespace

TEST_CASE("Stream: unfinished low-level writer on normal return closes the connection", "[stream]")
{
    run_with_ep(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::method::get>(
                "/half",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    httplib::headers headers;
                    headers.set(httplib::field::content_type, "text/plain");
                    co_await cw->write_header(httplib::status::ok,
                                              headers,
                                              httplib::server::stream_writer::mode::chunked);
                    co_await cw->write_body(net::buffer("AAAA", 4), true);
                    // 正常返回，没有 more=false 结束块。
                });
            server.router().template set_http_handler<httplib::method::get>(
                "/after",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto ep) -> net::awaitable<void>
        {
            auto result = co_await stream_raw_exchange(
                ep, stream_pipelined("/half", "/after"), std::chrono::seconds { 2 });
            require_stream_closed(result.bytes, "4\r\nAAAA\r\n");
        });
}

TEST_CASE("Stream: unfinished SSE writer on normal return closes the connection", "[stream][sse]")
{
    run_with_ep(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::method::get>(
                "/half-sse",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("hello", "", "", true);
                });
            server.router().template set_http_handler<httplib::method::get>(
                "/after",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto ep) -> net::awaitable<void>
        {
            auto result = co_await stream_raw_exchange(
                ep, stream_pipelined("/half-sse", "/after"), std::chrono::seconds { 2 });
            require_stream_closed(result.bytes, "data: hello");
        });
}

TEST_CASE("Stream: unfinished NDJSON writer on normal return closes the connection", "[stream][ndjson]")
{
    run_with_ep(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::method::get>(
                "/half-ndjson",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto nd = resp.create_ndjson_writer();
                    co_await nd->begin();
                    co_await nd->write(boost::json::value { "x" }, true);
                });
            server.router().template set_http_handler<httplib::method::get>(
                "/after",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto ep) -> net::awaitable<void>
        {
            auto result = co_await stream_raw_exchange(
                ep, stream_pipelined("/half-ndjson", "/after"), std::chrono::seconds { 2 });
            require_stream_closed(result.bytes, "\"x\"");
        });
}

TEST_CASE("Stream: properly finished stream still allows keep-alive", "[stream]")
{
    run_with_ep(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::method::get>(
                "/done",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    httplib::headers headers;
                    headers.set(httplib::field::content_type, "text/plain");
                    co_await cw->write_header(httplib::status::ok,
                                              headers,
                                              httplib::server::stream_writer::mode::chunked);
                    co_await cw->write_body(net::buffer("BBBB", 4), false);
                });
            server.router().template set_http_handler<httplib::method::get>(
                "/after",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto ep) -> net::awaitable<void>
        {
            auto result = co_await stream_raw_exchange(
                ep, stream_pipelined("/done", "/after"), std::chrono::seconds { 2 });
            auto bytes = std::string_view { result.bytes };
            auto first = bytes.find("HTTP/1.");
            auto second = bytes.find("HTTP/1.", first + 1);
            INFO("正常收尾的流式响应未复用连接，原始流截取: "
                 << (bytes.size() > 200 ? bytes.substr(0, 200) : bytes));
            REQUIRE(first != std::string_view::npos);
            REQUIRE(second != std::string_view::npos);
            REQUIRE(bytes.find("0\r\n\r\n", first) < second);
        });
}
