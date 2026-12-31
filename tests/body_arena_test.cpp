#include "body/body_reader.hpp"
#include "body/body_writer.hpp"
#include "common.hpp"
#include "http/response_parser.h"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/async_mutex.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json/serialize.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>

namespace
{
    /// 记录分配/释放字节数的自定义 memory_resource，用来确认内部对象确实落在
    /// 指定 arena 上，并且在 arena 复用前已全部析构归还。
    class counting_resource : public std::pmr::memory_resource
    {
      public:
        std::size_t allocated = 0;
        std::size_t deallocated = 0;

      private:
        void*
        do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            allocated += bytes;
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }

        void
        do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
        {
            deallocated += bytes;
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }

        bool
        do_is_equal(std::pmr::memory_resource const& other) const noexcept override
        {
            return this == &other;
        }
    };

    struct dummy_task
    {
    };

    struct dummy_source
    {
    };
} // namespace

TEST_CASE("body_writer: arena-backed source is released with the writer", "[arena][body]")
{
    counting_resource res;
    {
        httplib::detail::body_writer<false, dummy_task> writer(&res);
        writer.set_string("hello arena", "text/plain");
        CHECK(res.allocated > 0);
        CHECK(writer.base()[httplib::http::field::content_type] == "text/plain");
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("body_reader: arena-backed read mutex is released with the reader", "[arena][body]")
{
    net::io_context ioc;
    counting_resource res;
    {
        httplib::http::response_parser parser;
        httplib::detail::body_reader<false, dummy_source, httplib::http::response_parser> reader(ioc.get_executor(),
                                                                                                 nullptr,
                                                                                                 std::move(parser),
                                                                                                 1024,
                                                                                                 {},
                                                                                                 &res);
        CHECK(res.allocated > 0);
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("async_mutex: arena-backed impl is balanced on timeout and destruction", "[arena][async_mutex]")
{
    counting_resource res;
    net::io_context ioc;
    {
        httplib::util::async_mutex mutex(ioc.get_executor(), &res);
        CHECK(res.allocated > 0);

        auto held = mutex.try_lock();
        REQUIRE(held.owns_lock());

        std::optional<httplib::util::lock_status> status;
        net::co_spawn(
            ioc,
            [&]() -> net::awaitable<void>
            {
                auto g = co_await mutex.lock_for(std::chrono::milliseconds(10));
                status = g.status();
                ioc.stop();
            },
            net::detached);
        ioc.restart();
        ioc.run();
        CHECK(status == httplib::util::lock_status::timeout);

        held.reset();
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("async_mutex: arena-backed impl survives its mutex until waiter finishes", "[arena][async_mutex]")
{
    counting_resource res;
    net::io_context ioc;
    std::optional<httplib::util::async_mutex> mutex;
    mutex.emplace(ioc.get_executor(), &res);
    CHECK(res.allocated > 0);

    auto held = mutex->try_lock();
    REQUIRE(held.owns_lock());

    std::optional<httplib::util::lock_status> status;
    auto* raw = &*mutex;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto g = co_await raw->lock();
            status = g.status();
            ioc.stop();
        },
        net::detached);

    net::steady_timer destroyer(ioc);
    destroyer.expires_after(std::chrono::milliseconds(10));
    destroyer.async_wait(
        [&](boost::system::error_code ec)
        {
            if (!ec)
            {
                mutex.reset();
            }
        });

    net::steady_timer watchdog(ioc);
    watchdog.expires_after(std::chrono::seconds(2));
    watchdog.async_wait(
        [&](boost::system::error_code ec)
        {
            if (!ec)
            {
                ioc.stop();
            }
        });

    ioc.run();
    CHECK(status == httplib::util::lock_status::closed);

    held.reset();
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("server: arena-backed request/response objects survive keep-alive reuse", "[arena][server]")
{
    test_common::run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/text",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("hello"sv, "text/plain"sv); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/json",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set_json_content(boost::json::value {
                        { "ok", 1 }
                    });
                });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto body = co_await req.read_string();
                    resp.set_string_content(std::move(body), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            for (int i = 0; i < 3; ++i)
            {
                auto text = UNWRAP(co_await client.async_get("/text"));
                REQUIRE(text.as_string() == "hello");

                auto json = UNWRAP(co_await client.async_get("/json"));
                REQUIRE(boost::json::serialize(json.as_json()) == R"({"ok":1})");

                auto echo = UNWRAP(co_await client.async_post("/echo", std::string_view("payload"), "text/plain"sv));
                REQUIRE(echo.as_string() == "payload");
            }
        });
}

TEST_CASE("server: connection arena reset across 512 requests keeps exchange objects valid", "[arena][server]")
{
    test_common::run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ping",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("pong"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            // 单连接跨过 512 请求边界（parser / response_serializer 与请求槽位都被重建）。
            for (int i = 0; i < 600; ++i)
            {
                auto text = UNWRAP(co_await client.async_get("/ping"));
                REQUIRE(text.as_string() == "pong");
            }
        });
}
