#include "common.hpp"
#include "client/sse_event_parser.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/sse_writer.hpp"
#include <catch2/catch_test_macros.hpp>

namespace net = httplib::net;
using test_common::run;
using test_common::setup_logger;

// ===========================================================================
// SSE basic
// ===========================================================================

TEST_CASE("SSE: server sends single event", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("hello world", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].data == "hello world");
            co_return;
        });
}

TEST_CASE("SSE: server sends multiple events", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("first", {}, {}, true);
                    co_await sse->send_event("second", {}, {}, true);
                    co_await sse->send_event("third", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 3);
            REQUIRE(events[0].data == "first");
            REQUIRE(events[1].data == "second");
            REQUIRE(events[2].data == "third");
            co_return;
        });
}

TEST_CASE("SSE: event with id and type", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("payload", "custom_type", "42", false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].id == "42");
            REQUIRE(events[0].event == "custom_type");
            REQUIRE(events[0].data == "payload");
            co_return;
        });
}

TEST_CASE("SSE: retry interval", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_retry(std::chrono::milliseconds(3000), false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].retry == std::chrono::milliseconds(3000));
            REQUIRE(events[0].data.empty());
            co_return;
        });
}

TEST_CASE("SSE: comment is ignored", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_comment("keep-alive", true);
                    co_await sse->send_event("real data", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].data == "real data");
            co_return;
        });
}

// ===========================================================================
// SSE headers
// ===========================================================================

TEST_CASE("SSE: Content-Type is text/event-stream", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("test", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            REQUIRE(resp[httplib::http::field::content_type] == "text/event-stream");
            REQUIRE(resp[httplib::http::field::cache_control] == "no-cache");
            co_return;
        });
}

// ===========================================================================
// SSE client control
// ===========================================================================

TEST_CASE("SSE: client can stop receiving by returning false", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("first", {}, {}, true);
                    co_await sse->send_event("second", {}, {}, true);
                    co_await sse->send_event("third", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            while (!sse->is_done())
            {
                auto result = co_await sse->read_event();
                if (result.has_error())
                {
                    break;
                }
                events.push_back(std::move(result.value()));
                if (events.size() >= 2)
                {
                    co_return;
                }
            }

            co_return;
        });
}

// ===========================================================================
// SSE data
// ===========================================================================

TEST_CASE("SSE: multi-line data", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("line1\nline2\nline3", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].data == "line1\nline2\nline3");
            co_return;
        });
}

// ===========================================================================
// SSE lazy response
// ===========================================================================

TEST_CASE("SSE: lazy response reader", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto sse = resp.create_sse_writer();
                    co_await sse->begin();
                    co_await sse->send_event("lazy-event", {}, {}, false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::vector<httplib::client::sse_reader::sse_event> events;

            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);

            auto sse = resp.create_sse_reader();
            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 1);
            REQUIRE(events[0].data == "lazy-event");
        });
}

TEST_CASE("SSE: reader flushes final event without trailing blank line", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    // 原始 SSE 字节：第一个事件有空行结尾，第二个没有 —— EOF 时必须补发。
                    resp.set_string_content(std::string("data: first\n\ndata: tail"), "text/event-stream");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::client::request req(httplib::http::method::get, "/events");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto sse = resp.create_sse_reader();

            std::vector<httplib::client::sse_reader::sse_event> events;
            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == 2);
            CHECK(events[0].data == "first");
            CHECK(events[1].data == "tail");
            CHECK(sse->is_done());
            co_return;
        });
}

// ===========================================================================
// SSE parser EOF
// ===========================================================================

TEST_CASE("SSE parser: empty data line is a deliverable event", "[sse]")
{
    httplib::client::detail::sse_event_parser parser;
    parser.feed("data:\n\n");

    REQUIRE(parser.has_event());
    auto ev = parser.next();
    CHECK(ev.data.empty());
    CHECK(ev.id.empty());
    CHECK(ev.event.empty());
    CHECK_FALSE(parser.has_pending());

    // 多行 data 中夹一个空行：data 内容应保留中间的换行。
    parser.feed("data: a\ndata:\ndata: b\n\n");
    REQUIRE(parser.has_event());
    CHECK(parser.next().data == "a\n\nb");
}

TEST_CASE("SSE parser: EOF flushes an event with no trailing blank line", "[sse]")
{
    httplib::client::detail::sse_event_parser parser;
    parser.feed("event: tick\nid: 7\ndata: tail");

    CHECK_FALSE(parser.has_event());
    CHECK(parser.has_pending());

    parser.flush_at_eof();

    REQUIRE(parser.has_event());
    auto ev = parser.next();
    CHECK(ev.event == "tick");
    CHECK(ev.id == "7");
    CHECK(ev.data == "tail");
    CHECK_FALSE(parser.has_pending());
    CHECK_FALSE(parser.has_event());

    // 幂等：再 flush 一次不会产出重复事件。
    parser.flush_at_eof();
    CHECK_FALSE(parser.has_event());
}

TEST_CASE("SSE parser: EOF does not emit an event for a trailing comment", "[sse]")
{
    httplib::client::detail::sse_event_parser parser;
    parser.feed(": keep-alive");
    parser.flush_at_eof();
    CHECK_FALSE(parser.has_event());
    CHECK_FALSE(parser.has_pending());
}

TEST_CASE("SSE parser: CRLF lines are trimmed, including the last line", "[sse]")
{
    httplib::client::detail::sse_event_parser parser;
    parser.feed("data: x\r\n\r\ndata: y\r");

    REQUIRE(parser.has_event());
    CHECK(parser.next().data == "x");

    parser.flush_at_eof();
    REQUIRE(parser.has_event());
    CHECK(parser.next().data == "y");
}

#ifdef HTTPLIB_ENABLED_COMPRESS
TEST_CASE("SSE: reader decodes gzip-compressed event stream", "[sse]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events-gzip",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("data: hello gzip\n\n"sv, "text/event-stream"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "gzip");
            httplib::client::request req(httplib::http::method::get, "/events-gzip", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::content_encoding] == "gzip");

            std::vector<httplib::client::sse_reader::sse_event> events;
            auto sse = resp.create_sse_reader();
            co_await collect_sse_events(*sse, events);
            REQUIRE(events.size() == 1);
            REQUIRE(events[0].data == "hello gzip");
            co_return;
        });
}

// 回归：大体积 gzip 流必须完整解出。此前 read_some_decoded_locked 在最后一块
// 原始数据读到且 parser 恰好完成时不会 flush 解压器，而 is_body_done() 会先返回 true，
// 导致 SSE reader 提前结束、丢掉 flush 才吐出的尾部数据。
TEST_CASE("SSE: reader decodes large gzip event stream without truncation", "[sse]")
{
    constexpr int kCount = 5000;
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/events-gzip-large",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    std::string body;
                    body.reserve(std::size_t(kCount) * 24);
                    for (int i = 0; i < kCount; ++i)
                    {
                        body += "data: data-" + std::to_string(i) + "\n\n";
                    }
                    resp.set_string_content(body, "text/event-stream");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "gzip");
            httplib::client::request req(httplib::http::method::get, "/events-gzip-large", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::content_encoding] == "gzip");

            auto sse = resp.create_sse_reader();
            std::vector<httplib::client::sse_reader::sse_event> events;
            co_await collect_sse_events(*sse, events);

            REQUIRE(events.size() == kCount);
            for (int i = 0; i < kCount; ++i)
            {
                REQUIRE(events[i].data == "data-" + std::to_string(i));
            }
            co_return;
        });
}
#endif
