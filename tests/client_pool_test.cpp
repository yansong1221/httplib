#include "common.hpp"
#include "httplib/client/client_pool.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/stream_writer.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <array>
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <catch2/catch_test_macros.hpp>
#include <thread>
#include <type_traits>

namespace
{
    template <typename F>
    void
    run(F&& f)
    {
        net::io_context ioc;
        std::exception_ptr err;
        net::co_spawn(ioc, [&]() -> net::awaitable<void> { co_await f(ioc); }, [&](std::exception_ptr e) { err = e; });
        ioc.run();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    template <typename Setup, typename Test>
    void
    run_with_server(Setup&& setup, Test&& test)
    {
        net::thread_pool pool { 1 };
        std::exception_ptr err;
        net::co_spawn(
            pool.get_executor(),
            [&]() -> net::awaitable<void>
            {
                httplib::server::http_server server;
                auto null_sink = std::make_shared<spdlog::sinks::null_sink_mt>();
                server.set_logger(std::make_shared<spdlog::logger>("test", null_sink));
                setup(server);
                server.listen("127.0.0.1", 0);
                auto ep = server.local_endpoint();
                server.run();

                co_await test(pool.get_executor(), ep);

                server.stop();
            },
            [&](std::exception_ptr e) { err = e; });
        pool.join();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }
} // namespace

TEST_CASE("client_pool: stop lifecycle", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });
            auto h
                = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain, std::chrono::milliseconds(50));
            REQUIRE(h);
            REQUIRE_FALSE(h.has_error());
            p.stop();
            auto h2
                = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain, std::chrono::milliseconds(50));
            REQUIRE(h2.has_error());
        });
}

TEST_CASE("client_pool: max_size enforced", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h1 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h1);
            REQUIRE_FALSE(h1.has_error());

            auto h2
                = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain, std::chrono::milliseconds(50));
            REQUIRE(h2.has_error());

            p.stop();
        });
}

TEST_CASE("client_pool: per-host isolation", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h_a = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h_a);
            REQUIRE_FALSE(h_a.has_error());

            auto h_b = co_await p.async_acquire("192.168.0.1",
                                                9999,
                                                httplib::url::scheme::plain,
                                                std::chrono::milliseconds(50));
            REQUIRE(h_b);
            REQUIRE_FALSE(h_b.has_error());

            p.stop();
        });
}

TEST_CASE("client_pool: stats reflect correct counts", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            {
                auto s0 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
                REQUIRE(s0.active == 0);
                REQUIRE(s0.idle == 0);
            }

            auto h1 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h1);
            {
                auto s1 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
                REQUIRE(s1.active == 1);
                REQUIRE(s1.idle == 0);
            }

            auto h2 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h2);
            {
                auto s2 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
                REQUIRE(s2.active == 2);
                REQUIRE(s2.idle == 0);
            }

            h1 = {};
            {
                auto s3 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
                REQUIRE(s3.idle == 1);
            }

            p.stop();
        });
}

TEST_CASE("client_pool: global stats reflect counts", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            CHECK(p.active_count() == 0);
            CHECK(p.idle_count() == 0);
            CHECK(p.total_count() == 0);

            auto ha = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            auto hb = co_await p.async_acquire("192.168.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(ha);
            REQUIRE(hb);
            CHECK(p.active_count() == 2);
            CHECK(p.idle_count() == 0);
            CHECK(p.total_count() == 2);

            ha = {};
            CHECK(p.active_count() == 1);
            CHECK(p.idle_count() == 1);
            CHECK(p.total_count() == 2);

            hb = {};
            CHECK(p.active_count() == 0);
            CHECK(p.idle_count() == 2);
            CHECK(p.total_count() == 2);

            p.stop();
        });
}

TEST_CASE("client_pool: idle timeout evicts connection", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(),
                                                { .max_size = 4,
                                                  .idle_timeout = std::chrono::milliseconds(100),
                                                  .idle_check_interval = std::chrono::milliseconds(100) });

            {
                auto h = co_await p.async_acquire("127.0.0.1",
                                                  80,
                                                  httplib::url::scheme::plain,
                                                  std::chrono::milliseconds(50));
            }

            auto s0 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
            REQUIRE(s0.idle == 1);

            net::steady_timer timer(ioc.get_executor());
            timer.expires_after(std::chrono::milliseconds(300));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            auto s1 = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
            REQUIRE(s1.idle == 0);

            p.stop();
        });
}

TEST_CASE("client_pool: acquire via url string", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            auto h = co_await p.async_acquire("http://127.0.0.1:80");
            REQUIRE(h);
            REQUIRE(h->port() == 80);

            p.stop();
        });
}

TEST_CASE("client_pool: acquire timeout", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h1 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h1);

            auto t0 = std::chrono::steady_clock::now();
            auto h2 = co_await p.async_acquire("127.0.0.1",
                                               80,
                                               httplib::url::scheme::plain,
                                               std::chrono::milliseconds(100));
            auto elapsed = std::chrono::steady_clock::now() - t0;
            REQUIRE(h2.has_error());
            REQUIRE(elapsed >= std::chrono::milliseconds(50));

            p.stop();
        });
}

TEST_CASE("client_pool: wait_timeout zero fails fast", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h1 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h1);

            // Pool is at capacity: wait_timeout == 0 must return acquire_timeout
            // immediately instead of waiting.
            auto t0 = std::chrono::steady_clock::now();
            auto h2 = co_await p.async_acquire("127.0.0.1",
                                               80,
                                               httplib::url::scheme::plain,
                                               std::chrono::steady_clock::duration::zero());
            auto elapsed = std::chrono::steady_clock::now() - t0;

            REQUIRE(h2.has_error());
            CHECK(h2.error() == httplib::client::make_error_code(httplib::client::error::acquire_timeout));
            CHECK(elapsed < std::chrono::milliseconds(50));

            p.stop();
        });
}

TEST_CASE("client_pool: default handle carries invalid_handle", "[client_pool]")
{
    // An empty/expired handle is a pool-lifecycle state, not a socket state:
    // it must not masquerade as errc::not_connected or as a pool-capacity error.
    httplib::client::http_client_pool::client_handle h;
    REQUIRE(h.has_error());
    REQUIRE(h.error() == httplib::client::make_error_code(httplib::client::error::invalid_handle));
}

TEST_CASE("client_pool: waiter wakes up on release", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h1 = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h1);

            std::optional<httplib::client::http_client_pool::client_handle> h2;
            net::co_spawn(
                ioc,
                [&]() -> net::awaitable<void>
                {
                    h2 = co_await p.async_acquire("127.0.0.1",
                                                  80,
                                                  httplib::url::scheme::plain,
                                                  std::chrono::seconds(5));
                },
                [](std::exception_ptr) {});

            net::steady_timer timer(ioc.get_executor());
            timer.expires_after(std::chrono::milliseconds(50));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            h1 = {};

            net::steady_timer timer2(ioc.get_executor());
            timer2.expires_after(std::chrono::milliseconds(100));
            co_await timer2.async_wait(httplib::util::net_awaitable[ec]);

            REQUIRE(h2.has_value());
            REQUIRE_FALSE(h2->has_error());

            p.stop();
        });
}

TEST_CASE("client_pool: stats for non-existent host returns zeros", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            auto s = (co_await p.async_stats("10.0.0.1", 9999, httplib::url::scheme::plain));
            REQUIRE(s.active == 0);
            REQUIRE(s.idle == 0);

            p.stop();
            co_return;
        });
}

TEST_CASE("client_pool: waiter only wakes for matching host", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto h_a = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h_a);

            auto h_b_busy = co_await p.async_acquire("192.168.0.1", 9999, httplib::url::scheme::plain);
            REQUIRE(h_b_busy);

            std::optional<httplib::client::http_client_pool::client_handle> h_b_wait;
            net::co_spawn(
                ioc,
                [&]() -> net::awaitable<void>
                {
                    h_b_wait = co_await p.async_acquire("192.168.0.1",
                                                        9999,
                                                        httplib::url::scheme::plain,
                                                        std::chrono::milliseconds(200));
                },
                [](std::exception_ptr) {});

            net::steady_timer timer(ioc.get_executor());
            timer.expires_after(std::chrono::milliseconds(10));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            h_a = {};

            net::steady_timer timer2(ioc.get_executor());
            timer2.expires_after(std::chrono::milliseconds(300));
            co_await timer2.async_wait(httplib::util::net_awaitable[ec]);

            REQUIRE(h_b_wait.has_value());
            REQUIRE(h_b_wait->has_error());

            p.stop();
        });
}

TEST_CASE("client_pool: idle reuse cycles", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 2 });

            for (int i = 0; i < 5; ++i)
            {
                auto h = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
                REQUIRE(h);
            }

            auto s = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
            REQUIRE(s.idle == 1);
            REQUIRE(s.active == 0);

            p.stop();
        });
}

TEST_CASE("client_pool: release with unmatched url is safe", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            auto h_a = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h_a);
            REQUIRE((co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain)).active == 1);

            auto h_b = co_await p.async_acquire("10.0.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(h_b);

            h_a = {};
            REQUIRE((co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain)).idle == 1);

            h_b = {};
            REQUIRE((co_await p.async_stats("10.0.0.1", 80, httplib::url::scheme::plain)).idle == 1);

            p.stop();
        });
}

// ===========================================================================
// URL normalization, max-size semantics, error codes and move semantics
// ===========================================================================

TEST_CASE("client_pool: stats(url) should match acquire(url) normalization", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            auto h = co_await p.async_acquire("http://127.0.0.1:80");
            REQUIRE(h);
            REQUIRE_FALSE(h.has_error());

            // pool key drops the default port ("http://127.0.0.1"), but stats(url)
            // looks up the raw string, so the two disagree.
            auto sUrl = (co_await p.async_stats("http://127.0.0.1:80"));
            auto sHost = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
            CHECK(sHost.active == 1);
            CHECK(sUrl.active == sHost.active);

            p.stop();
        });
}

TEST_CASE("client_pool: stats(url) with path/query does not resolve to pool key", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

            auto h = co_await p.async_acquire("http://127.0.0.1:9999");
            REQUIRE(h);
            REQUIRE_FALSE(h.has_error());

            auto s = (co_await p.async_stats("http://127.0.0.1:9999/some/path?x=1"));
            CHECK(s.active == 1);

            p.stop();
        });
}

TEST_CASE("client_pool: stats copies its inputs before deferring", "[client_pool]")
{
    net::io_context ioc;
    httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 4 });

    httplib::client::http_client_pool::client_handle held;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        { held = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain); },
        net::detached);

    // Acquire without running the pool's long-lived ticker loop.
    for (int i = 0; i < 100 && !held; ++i)
    {
        ioc.poll();
    }
    REQUIRE(held);

    std::string host = "127.0.0.1";
    std::string url = "http://127.0.0.1";

    // The executor is not running here, so these co_spawns cannot start until
    // poll() below. stats() must snapshot the inputs before returning.
    auto by_host = p.stats(host, 80, httplib::url::scheme::plain);
    auto by_url = p.stats(url);

    host.assign("10.0.0.1");
    url.assign("http://10.0.0.1:9999");

    for (int i = 0; i < 1000
                    && (by_host.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready
                        || by_url.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
         ++i)
    {
        ioc.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    REQUIRE(by_host.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    REQUIRE(by_url.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    CHECK(by_host.get().active == 1);
    CHECK(by_url.get().active == 1);

    p.stop();
    ioc.poll();
}

TEST_CASE("client_pool: pool should be movable", "[client_pool]")
{
    CHECK(std::is_move_constructible_v<httplib::client::http_client_pool>);
    CHECK(std::is_move_assignable_v<httplib::client::http_client_pool>);
}

TEST_CASE("client_pool: max_size is enforced per host", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 1 });

            auto ha = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            auto hb = co_await p.async_acquire("192.168.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(ha);
            REQUIRE(hb);
            CHECK((co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain)).active == 1);
            CHECK((co_await p.async_stats("192.168.0.1", 80, httplib::url::scheme::plain)).active == 1);

            p.stop();
        });
}

TEST_CASE("client_pool: max_total caps total across hosts", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(
                ioc.get_executor(),
                { .max_size = 2, .max_total = 2, .idle_timeout = std::chrono::seconds(60) });

            auto ha = co_await p.async_acquire("127.0.0.1", 80, httplib::url::scheme::plain);
            auto hb = co_await p.async_acquire("192.168.0.1", 80, httplib::url::scheme::plain);
            REQUIRE(ha);
            REQUIRE(hb);

            auto hc
                = co_await p.async_acquire("10.0.0.1", 80, httplib::url::scheme::plain, std::chrono::milliseconds(50));
            REQUIRE(hc.has_error());

            p.stop();
        });
}

TEST_CASE("client_pool: concurrent acquire/release under multithreaded executor", "[client_pool]")
{
    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(pool.get_executor(), { .max_size = 8 });

            constexpr int kWorkers = 8;
            constexpr int kIterations = 50;

            std::atomic<int> acquired { 0 };
            std::atomic<int> timed_out { 0 };
            std::atomic<int> remaining { kWorkers };

            for (int i = 0; i < kWorkers; ++i)
            {
                net::co_spawn(
                    pool.get_executor(),
                    [&]() -> net::awaitable<void>
                    {
                        for (int j = 0; j < kIterations; ++j)
                        {
                            auto h = co_await p.async_acquire("127.0.0.1",
                                                              80,
                                                              httplib::url::scheme::plain,
                                                              std::chrono::seconds(5));
                            if (h)
                            {
                                ++acquired;
                            }
                            else
                            {
                                ++timed_out;
                            }

                            // Hold the handle briefly so concurrent workers overlap.
                            net::steady_timer t(pool.get_executor());
                            t.expires_after(std::chrono::milliseconds(1));
                            boost::system::error_code ec;
                            co_await t.async_wait(httplib::util::net_awaitable[ec]);
                        }
                        --remaining;
                    },
                    [](std::exception_ptr) {});
            }

            while (remaining.load() > 0)
            {
                net::steady_timer t(pool.get_executor());
                t.expires_after(std::chrono::milliseconds(1));
                boost::system::error_code ec;
                co_await t.async_wait(httplib::util::net_awaitable[ec]);
            }

            CHECK(timed_out.load() == 0);
            CHECK(acquired.load() == kWorkers * kIterations);

            auto s = (co_await p.async_stats("127.0.0.1", 80, httplib::url::scheme::plain));
            CHECK(s.active == 0);
            CHECK(s.idle <= 8);
            CHECK(s.idle + s.active <= 8);

            p.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("client_pool: reuses a server-closed connection transparently", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.set_read_timeout(std::chrono::milliseconds(200));
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ok",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 1, .idle_timeout = std::chrono::seconds(30) });

            auto host = ep.address().to_string();
            auto port = ep.port();

            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
                REQUIRE(h);
                auto r = co_await h->async_get("/ok");
                REQUIRE(r.has_value());
            }
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 1);

            // The server closes the idle connection after its read timeout.
            net::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds(800));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            // The pool hands back the same (now-dead) connection; http_client must
            // transparently reconnect instead of failing the request.
            auto h2 = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h2);
            auto r2 = co_await h2->async_get("/ok");
            CHECK(r2.has_value());

            p.stop();
        });
}

TEST_CASE("client_pool: reuses a server-closed connection with POST body", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.set_read_timeout(std::chrono::milliseconds(200));
            server.router().template set_http_handler<httplib::http::method::post>(
                "/echo",
                [](httplib::server::request& req, httplib::server::response& resp)
                { resp.set_string_content(req.as_string(), "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 1, .idle_timeout = std::chrono::seconds(30) });
            auto host = ep.address().to_string();
            auto port = ep.port();

            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
                REQUIRE(h);
                auto r = co_await h->async_post("/echo", std::string_view("first"), "text/plain"sv);
                REQUIRE(r.has_value());
            }

            // The server closes the idle connection after its read timeout.
            net::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds(800));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            // Deferred head + first body batch is one write; on a dead pooled connection
            // it must reconnect and replay the same buffered batch instead of failing.
            auto h2 = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h2);
            auto r2 = co_await h2->async_post("/echo", std::string_view("second-body"), "text/plain"sv);
            REQUIRE(r2.has_value());
            CHECK(r2->result() == httplib::http::status::ok);
            CHECK(r2->as_string() == "second-body");

            p.stop();
        });
}

TEST_CASE("client_pool: validate_on_borrow discards dead idle connection", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.set_read_timeout(std::chrono::milliseconds(200));
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ok",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(
                ex,
                { .max_size = 1, .idle_timeout = std::chrono::seconds(30), .validate_on_borrow = true });

            auto host = ep.address().to_string();
            auto port = ep.port();

            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
                REQUIRE(h);
                auto r = co_await h->async_get("/ok");
                REQUIRE(r.has_value());
            }
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 1);

            // Server closes the idle connection after its read timeout.
            net::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds(800));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            // validate_on_borrow must discard the dead connection and hand back a
            // fresh working one instead of reusing the dead socket.
            auto h2 = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h2);
            auto r2 = co_await h2->async_get("/ok");
            CHECK(r2.has_value());

            p.stop();
        });
}

TEST_CASE("http_client: is_alive detects peer close", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.set_read_timeout(std::chrono::milliseconds(200));
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ok",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 1, .idle_timeout = std::chrono::seconds(30) });

            auto host = ep.address().to_string();
            auto port = ep.port();

            auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h);
            auto r = co_await h->async_get("/ok");
            REQUIRE(r.has_value());
            CHECK(co_await h->async_is_alive());

            // Server closes the idle connection after its read timeout.
            net::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds(800));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);

            CHECK_FALSE(co_await h->async_is_alive());

            p.stop();
        });
}

TEST_CASE("client_pool: reader survives handle destruction", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/stream",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    httplib::headers headers;
                    headers.set(httplib::http::field::content_type, "text/plain");
                    co_await cw->write_header(httplib::http::status::ok, headers);
                    co_await cw->write_body(net::buffer("ABC"), false);
                });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 1, .idle_timeout = std::chrono::seconds(30) });

            auto host = ep.address().to_string();
            auto port = ep.port();

            httplib::client::response resp;
            std::string streamed;
            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
                REQUIRE(h);
                auto writer = h->create_lazy_request();

                co_await writer->write_header(httplib::http::method::get, "/stream", {});
                co_await writer->write_body(net::buffer("", 0), false);

                resp = UNWRAP(co_await writer->read_response_lazy());

                std::array<char, 1> buf;
                boost::system::error_code ec;
                auto r = co_await resp.read_some_body(net::buffer(buf), ec);
                REQUIRE_FALSE(ec);
                REQUIRE(r == 1);
                streamed.append(buf.data(), r);
            }
            // handle (and writer) destroyed above; the response keeps the impl alive.

            std::array<char, 1> buf;
            for (;;)
            {
                boost::system::error_code ec;
                auto r = co_await resp.read_some_body(net::buffer(buf), ec);
                if (ec || r == 0)
                {
                    break;
                }
                streamed.append(buf.data(), r);
            }
            CHECK(streamed.size() >= 3);
            CHECK(streamed.substr(0, 3) == "ABC");

            p.stop();
        });
}

TEST_CASE("client_pool: live lazy writer keeps the connection out of the pool", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ping",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("pong"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 2, .idle_timeout = std::chrono::seconds(30) });
            auto host = ep.address().to_string();
            auto port = ep.port();

            // 只创建、不发送的 writer 也占用连接：它随时可能开始写。
            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
                REQUIRE(h);
                auto writer = h->create_lazy_request();
                REQUIRE(writer);
                REQUIRE(h->has_active_session());

                h.release(); // writer 仍存活
                CHECK(p.active_count() == 0);
                CHECK(p.idle_count() == 0);  // 不回池
                CHECK(p.total_count() == 0); // 连接已从池丢弃，由 writer 持有
            } // writer 析构后 impl/socket 才回收

            // 下一次借出新建连接；旧 writer 不可能写到这条连接上。
            auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h);
            CHECK(p.total_count() == 1);
            auto resp = UNWRAP(co_await h->async_get("/ping"));
            CHECK(resp.as_string() == "pong");
            h.release();
            CHECK(p.idle_count() == 1);

            p.stop();
        });
}

TEST_CASE("client_pool: releasing the writer before the handle allows pooling", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ping",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("pong"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex, { .max_size = 2, .idle_timeout = std::chrono::seconds(30) });
            auto host = ep.address().to_string();
            auto port = ep.port();

            auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h);
            {
                auto writer = h->create_lazy_request();
                co_await writer->write_header(httplib::http::method::get, "/ping", {});
                co_await writer->write_body(net::buffer("", 0), false);

                auto resp = UNWRAP(co_await writer->read_response());
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == "pong");
                REQUIRE(h->has_active_session()); // writer 还在
            } // writer 释放

            REQUIRE_FALSE(h->has_active_session());
            h.release();
            CHECK(p.idle_count() == 1);
            CHECK(p.total_count() == 1);

            // 复用的就是上一条连接。
            auto h2 = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h2);
            auto resp2 = UNWRAP(co_await h2->async_get("/ping"));
            CHECK(resp2.as_string() == "pong");
            CHECK(p.total_count() == 1);
            h2.release();

            p.stop();
        });
}

TEST_CASE("client_pool: idle eviction wakes a waiting acquire", "[client_pool]")
{
    run_with_server(
        [](httplib::server::http_server& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ok",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"); });
        },
        [](net::any_io_executor ex, httplib::tcp::endpoint const& ep) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ex,
                                                { .max_size = 2,
                                                  .idle_timeout = std::chrono::milliseconds(100),
                                                  .idle_check_interval = std::chrono::milliseconds(100) });

            auto host = ep.address().to_string();
            auto port = ep.port();

            auto a = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(a);
            auto r0 = co_await a->async_get("/ok");
            REQUIRE(r0.has_value());

            auto b = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(b);

            a.release(); // idle=1, active=1, route total=2=max_size
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 1);
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).active == 1);

            struct waiter_result
            {
                bool completed = false;
                bool success = false;
                std::chrono::milliseconds elapsed { 0 };
            };
            auto result = std::make_shared<waiter_result>();
            auto start = std::chrono::steady_clock::now();

            net::co_spawn(
                ex,
                [result, start, &p, host, port]() -> net::awaitable<void>
                {
                    try
                    {
                        auto h = co_await p.async_acquire(host,
                                                          port,
                                                          httplib::url::scheme::plain,
                                                          std::chrono::seconds(2));
                        if (h)
                        {
                            auto r = co_await h->async_get("/ok");
                            result->success = r.has_value();
                        }
                    }
                    catch (...)
                    {
                    }
                    result->elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start);
                    result->completed = true;
                },
                [](std::exception_ptr) {});

            net::steady_timer sleep(ex);
            sleep.expires_after(std::chrono::milliseconds(700));
            boost::system::error_code ec;
            co_await sleep.async_wait(httplib::util::net_awaitable[ec]);

            REQUIRE(result->completed);
            CHECK(result->success);
            CHECK(result->elapsed < std::chrono::milliseconds(1500)); // 被驱逐唤醒，而不是睡满 2s
            b.release();
            p.stop();
        });
}

TEST_CASE("client_pool: stop is terminal", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(), { .max_size = 2 });

            constexpr char const* host = "127.0.0.1";
            uint16_t port = 80;

            auto old = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(old);

            p.stop();

            // stop() 之后池不再接受借出。
            auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            REQUIRE(h.has_error());
            CHECK(h.error() == boost::system::errc::make_error_code(boost::system::errc::operation_canceled));

            // 旧 handle 归还不得复活计数，也不得崩溃。
            old.release();
            CHECK(p.active_count() == 0);
            CHECK(p.total_count() == 0);
        });
}

TEST_CASE("client_pool: idle_check_interval decouples eviction tick from idle_timeout", "[client_pool]")
{
    run(
        [](net::io_context& ioc) -> net::awaitable<void>
        {
            httplib::client::http_client_pool p(ioc.get_executor(),
                                                { .max_size = 4,
                                                  .idle_timeout = std::chrono::milliseconds(100),
                                                  .idle_check_interval = std::chrono::milliseconds(500) });

            constexpr char const* host = "127.0.0.1";
            uint16_t port = 80;

            {
                auto h = co_await p.async_acquire(host, port, httplib::url::scheme::plain);
            }
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 1);

            // idle_timeout 已到，但检查周期尚未到：不应回收。
            net::steady_timer t1(ioc.get_executor());
            t1.expires_after(std::chrono::milliseconds(200));
            boost::system::error_code ec;
            co_await t1.async_wait(httplib::util::net_awaitable[ec]);
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 1);

            // 检查周期到达后，按 idle_timeout 回收。
            net::steady_timer t2(ioc.get_executor());
            t2.expires_after(std::chrono::milliseconds(600));
            co_await t2.async_wait(httplib::util::net_awaitable[ec]);
            CHECK((co_await p.async_stats(host, port, httplib::url::scheme::plain)).idle == 0);

            p.stop();
        });
}
