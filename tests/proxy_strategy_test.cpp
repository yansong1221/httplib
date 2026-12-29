#include "common.hpp"
#include "httplib/client/response.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "server/request_impl.hpp"
#include "server/upstream_group.hpp"
#include <atomic>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <map>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace httplib;
using namespace httplib::server;

namespace
{
    std::string
    as_string(httplib::client::response& resp)
    {
        return resp.as_string();
    }

    std::vector<upstream_backend>
    make_weighted(std::initializer_list<std::pair<std::string_view, uint32_t>> items)
    {
        std::vector<upstream_backend> result;
        result.reserve(items.size());
        for (auto [url, weight] : items)
        {
            result.push_back(upstream_backend { std::string(url), weight });
        }
        return result;
    }
} // namespace

TEST_CASE("upstream_group: make_backends from config")
{
    auto group = std::make_shared<upstream_group>(make_backends({
        upstream_backend { "http://a:80" },
        upstream_backend { "http://b:80", 3 }
    }));
    REQUIRE(group->size() == 2);
    CHECK(group->at(0).url == "http://a:80");
    CHECK(group->at(0).weight == 1);
    CHECK(group->at(1).weight == 3);
}

TEST_CASE("upstream_group: healthy_backends filters unhealthy")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://a:80" },
                                                                  upstream_backend { "http://b:80" },
                                                                  upstream_backend { "http://c:80" } }));
    group->mark_unhealthy(1);

    auto healthy = group->healthy_backends();
    REQUIRE(healthy.size() == 2);
    CHECK(healthy[0]->url == "http://a:80");
    CHECK(healthy[1]->url == "http://c:80");
}

TEST_CASE("upstream_group: mark_healthy restores backend")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }));
    group->mark_unhealthy(0);
    CHECK(group->healthy_backends().size() == 1);

    group->mark_healthy(0);
    CHECK(group->healthy_backends().size() == 2);
}

// ===========================================================================
// Round-robin (default locator)
// ===========================================================================

TEST_CASE("upstream_group: round_robin cycles through all backends")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://a:80" },
                                                                  upstream_backend { "http://b:80" },
                                                                  upstream_backend { "http://c:80" } }),
                                                  upstream_locator::round_robin);

    CHECK(group->resolve_url() == "http://a:80");
    CHECK(group->resolve_url() == "http://b:80");
    CHECK(group->resolve_url() == "http://c:80");
    CHECK(group->resolve_url() == "http://a:80");
    CHECK(group->resolve_url() == "http://b:80");
    CHECK(group->resolve_url() == "http://c:80");
}

TEST_CASE("upstream_group: round_robin skips unhealthy backends")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://a:80" },
                                                                  upstream_backend { "http://b:80" },
                                                                  upstream_backend { "http://c:80" } }),
                                                  upstream_locator::round_robin);
    group->mark_unhealthy(1); // b is down

    CHECK(group->resolve_url() == "http://a:80");
    CHECK(group->resolve_url() == "http://c:80");
    CHECK(group->resolve_url() == "http://a:80");
    CHECK(group->resolve_url() == "http://c:80");
}

TEST_CASE("upstream_group: round_robin single backend")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://only:80" } }),
                                                  upstream_locator::round_robin);
    for (int i = 0; i < 5; ++i)
    {
        CHECK(group->resolve_url() == "http://only:80");
    }
}

TEST_CASE("upstream_group: resolve defaults to round_robin")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }));
    CHECK(group->resolve_url() == "http://a:80");
    CHECK(group->resolve_url() == "http://b:80");
}

// ===========================================================================
// Weighted round-robin
// ===========================================================================

TEST_CASE("upstream_group: weighted_round_robin respects weights")
{
    auto group = std::make_shared<upstream_group>(make_backends(make_weighted({
                                                      { "http://a:80", 3 },
                                                      { "http://b:80", 1 }
    })),
                                                  upstream_locator::weighted_round_robin);

    std::map<std::string, size_t> counts;
    for (int i = 0; i < 12; ++i)
    {
        counts[group->resolve_url()]++;
    }

    CHECK(counts["http://a:80"] >= 7);
    CHECK(counts["http://b:80"] >= 2);
    CHECK(counts["http://a:80"] + counts["http://b:80"] == 12);
}

TEST_CASE("upstream_group: weighted_round_robin skips unhealthy")
{
    auto group = std::make_shared<upstream_group>(make_backends(make_weighted({
                                                      { "http://a:80", 3 },
                                                      { "http://b:80", 1 }
    })),
                                                  upstream_locator::weighted_round_robin);
    group->mark_unhealthy(0); // a is down

    for (int i = 0; i < 4; ++i)
    {
        CHECK(group->resolve_url() == "http://b:80");
    }
}

TEST_CASE("upstream_group: weighted_round_robin single backend")
{
    auto group = std::make_shared<upstream_group>(make_backends(make_weighted({
                                                      { "http://only:80", 5 }
    })),
                                                  upstream_locator::weighted_round_robin);
    for (int i = 0; i < 5; ++i)
    {
        CHECK(group->resolve_url() == "http://only:80");
    }
}

// ===========================================================================
// Least connections
// ===========================================================================

TEST_CASE("upstream_group: least_connections picks backend with fewest active")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://a:80" },
                                                                  upstream_backend { "http://b:80" },
                                                                  upstream_backend { "http://c:80" } }),
                                                  upstream_locator::least_connections);

    group->at(0).active.store(5);
    group->at(1).active.store(2);
    group->at(2).active.store(8);

    for (int i = 0; i < 3; ++i)
    {
        CHECK(group->resolve_url() == "http://b:80");
    }
}

TEST_CASE("upstream_group: least_connections skips unhealthy backends")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::least_connections);
    group->at(0).active.store(0);
    group->at(1).active.store(10);
    group->mark_unhealthy(0);

    for (int i = 0; i < 3; ++i)
    {
        CHECK(group->resolve_url() == "http://b:80");
    }
}

TEST_CASE("upstream_group: least_connections single backend")
{
    auto group = std::make_shared<upstream_group>(make_backends({ upstream_backend { "http://only:80" } }),
                                                  upstream_locator::least_connections);
    group->at(0).active.store(42);

    for (int i = 0; i < 3; ++i)
    {
        CHECK(group->resolve_url() == "http://only:80");
    }
}

TEST_CASE("upstream_group: least_connections ties go to first found")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::least_connections);
    group->at(0).active.store(3);
    group->at(1).active.store(3);

    for (int i = 0; i < 5; ++i)
    {
        CHECK(group->resolve_url() == "http://a:80");
    }
}

TEST_CASE("upstream_group: least_conn selection reserves atomically")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::least_connections);

    constexpr int n = 64;
    std::barrier gate(n);
    std::vector<std::uint64_t> tickets(n, 0);
    std::vector<std::thread> threads;
    threads.reserve(n);
    for (int i = 0; i < n; ++i)
    {
        threads.emplace_back(
            [&, i]
            {
                gate.arrive_and_wait();
                tickets[i] = group->acquire_least_conn_ticket();
            });
    }
    for (auto& t : threads)
    {
        t.join();
    }

    auto const a0 = group->at(0).active.load();
    auto const a1 = group->at(1).active.load();
    CHECK(a0 + a1 == n);
    CHECK((a0 >= a1 ? a0 - a1 : a1 - a0) <= 1);

    for (auto ticket : tickets)
    {
        group->release_ticket(ticket);
    }
    CHECK(group->at(0).active.load() == 0);
    CHECK(group->at(1).active.load() == 0);
}

TEST_CASE("upstream_group: on_acquired/on_released track in-flight load")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::least_connections);

    // a takes two in-flight requests -> least-conn prefers b
    group->on_acquired("http://a:80");
    group->on_acquired("http://a:80");
    CHECK(group->resolve_url() == "http://b:80");
    CHECK(group->resolve_url() == "http://b:80");

    // release both -> both idle, ties go to the first found backend (a)
    group->on_released("http://a:80");
    group->on_released("http://a:80");
    CHECK(group->resolve_url() == "http://a:80");

    // unknown urls are ignored
    group->on_acquired("http://unknown:80");
    CHECK(group->resolve_url() == "http://a:80");
}

TEST_CASE("upstream_group: ticket accounting survives url variants")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::least_connections);

    auto ticket = group->acquire_ticket("http://a:80");
    REQUIRE(ticket != 0);
    CHECK(group->at(0).active.load() == 1);

    // release_ticket() must not re-resolve the URL; it identifies the backend by ticket.
    group->release_ticket(ticket);
    CHECK(group->at(0).active.load() == 0);

    CHECK(group->acquire_ticket("http://unknown:80") == 0);
    CHECK(group->at(0).active.load() == 0);
}

TEST_CASE("upstream_group: failure marks unhealthy and a half-open probe recovers it")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::round_robin,
        nullptr,
        std::chrono::milliseconds(20));

    auto ticket = group->acquire_ticket("http://a:80");
    REQUIRE(ticket != 0);
    group->report_failure(ticket, boost::system::errc::make_error_code(boost::system::errc::connection_refused));
    group->release_ticket(ticket);

    REQUIRE(group->healthy_backends().size() == 1);
    CHECK(group->resolve_url() == "http://b:80");

    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // The next request is the single half-open probe.
    auto probe_url = group->resolve_url();
    CHECK(probe_url == "http://a:80");
    auto probe_ticket = group->acquire_ticket(probe_url);
    REQUIRE(probe_ticket != 0);
    group->report_success(probe_ticket);
    group->release_ticket(probe_ticket);

    CHECK(group->healthy_backends().size() == 2);
}

TEST_CASE("upstream_group: cancelled probe re-arms the cooldown")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }),
        upstream_locator::round_robin,
        nullptr,
        std::chrono::milliseconds(20));

    group->mark_unhealthy(0);
    CHECK(group->resolve_url() == "http://b:80");

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    auto probe_url = group->resolve_url();
    CHECK(probe_url == "http://a:80");
    auto probe_ticket = group->acquire_ticket(probe_url);
    REQUIRE(probe_ticket != 0);

    // No success/failure: the probe is treated as cancelled and re-arms the cooldown.
    group->release_ticket(probe_ticket);
    CHECK(group->resolve_url() == "http://b:80");
}

TEST_CASE("upstream_group: duplicate backend urls are rejected")
{
    auto duplicates = make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://a:80" } });
    CHECK_THROWS_AS(std::make_shared<upstream_group>(duplicates), std::invalid_argument);
}

// ===========================================================================
// Error cases
// ===========================================================================

TEST_CASE("upstream_group: throws when all backends unhealthy")
{
    auto group = std::make_shared<upstream_group>(
        make_backends({ upstream_backend { "http://a:80" }, upstream_backend { "http://b:80" } }));
    group->mark_unhealthy(0);
    group->mark_unhealthy(1);

    CHECK_THROWS(group->resolve_url());
}

// ===========================================================================
// End-to-end: set_reverse_proxy with upstream backends
// ===========================================================================

TEST_CASE("proxy[group]: distributes round-robin across upstreams", "[proxy][group]")
{
    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream1(pool.get_executor());
            upstream1.router().template set_http_handler<httplib::http::method::get>(
                "/who",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u1"), "text/plain"); });

            server::http_server upstream2(pool.get_executor());
            upstream2.router().template set_http_handler<httplib::http::method::get>(
                "/who",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u2"), "text/plain"); });

            auto e1 = upstream1.listen("127.0.0.1", 0).local_endpoint();
            auto e2 = upstream2.listen("127.0.0.1", 0).local_endpoint();

            std::vector<upstream_backend> backends {
                upstream_backend { std::format("http://{}:{}", e1.address().to_string(), e1.port()) },
                upstream_backend { std::format("http://{}:{}", e2.address().to_string(), e2.port()) },
            };

            server::http_server proxy(pool.get_executor());
            proxy.set_reverse_proxy("/api/*", backends, upstream_locator::round_robin);
            proxy.listen("127.0.0.1", 0);
            auto pep = proxy.local_endpoint();

            upstream1.run();
            upstream2.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", pep.port());
            c.set_timeout(std::chrono::seconds(10));

            std::vector<std::string> hits;
            for (int i = 0; i < 6; ++i)
            {
                auto resp = UNWRAP(co_await c.async_get("/api/who"));
                REQUIRE(resp.result() == httplib::http::status::ok);
                hits.push_back(as_string(resp));
            }

            CHECK(hits[0] == "u1");
            CHECK(hits[1] == "u2");
            CHECK(hits[2] == "u1");
            CHECK(hits[3] == "u2");
            CHECK(hits[4] == "u1");
            CHECK(hits[5] == "u2");

            c.close();
            proxy.stop();
            upstream1.stop();
            upstream2.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy[group]: least_connections picks least busy upstream", "[proxy][group]")
{
    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream1(pool.get_executor());
            upstream1.router().template set_http_handler<httplib::http::method::get>(
                "/who",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u1"), "text/plain"); });

            server::http_server upstream2(pool.get_executor());
            upstream2.router().template set_http_handler<httplib::http::method::get>(
                "/who",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u2"), "text/plain"); });

            auto e1 = upstream1.listen("127.0.0.1", 0).local_endpoint();
            auto e2 = upstream2.listen("127.0.0.1", 0).local_endpoint();

            std::vector<upstream_backend> backends {
                upstream_backend { std::format("http://{}:{}", e1.address().to_string(), e1.port()) },
                upstream_backend { std::format("http://{}:{}", e2.address().to_string(), e2.port()) },
            };

            server::http_server proxy(pool.get_executor());
            proxy.set_reverse_proxy("/api/*", backends, upstream_locator::least_connections);
            proxy.listen("127.0.0.1", 0);
            auto pep = proxy.local_endpoint();

            upstream1.run();
            upstream2.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", pep.port());
            c.set_timeout(std::chrono::seconds(10));

            // All connections idle -> least-conn ties to first (u1)
            auto r1 = UNWRAP(co_await c.async_get("/api/who"));
            REQUIRE(as_string(r1) == "u1");

            c.close();
            proxy.stop();
            upstream1.stop();
            upstream2.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

// ===========================================================================
// End-to-end: set_reverse_proxy with an upstream_provider returning a URL
// ===========================================================================

TEST_CASE("proxy[url-provider]: per-request single upstream URL", "[proxy][url-provider]")
{
    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream1(pool.get_executor());
            upstream1.router().template set_http_handler<httplib::http::method::get>(
                "/u1",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u1"), "text/plain"); });

            server::http_server upstream2(pool.get_executor());
            upstream2.router().template set_http_handler<httplib::http::method::get>(
                "/u2",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("u2"), "text/plain"); });

            auto e1 = upstream1.listen("127.0.0.1", 0).local_endpoint();
            auto e2 = upstream2.listen("127.0.0.1", 0).local_endpoint();

            auto url1 = std::format("http://{}:{}", e1.address().to_string(), e1.port());
            auto url2 = std::format("http://{}:{}", e2.address().to_string(), e2.port());

            struct pick_provider final : server::upstream_provider
            {
                pick_provider(std::string u1, std::string u2) : url1_(std::move(u1)), url2_(std::move(u2)) {}
                net::awaitable<std::string>
                url(server::request& req) override
                {
                    co_return req.target().ends_with("/u1") ? url1_ : url2_;
                }
                std::string url1_;
                std::string url2_;
            };

            server::http_server proxy(pool.get_executor());
            proxy.set_reverse_proxy("/api/*", std::make_shared<pick_provider>(url1, url2));
            proxy.listen("127.0.0.1", 0);
            auto pep = proxy.local_endpoint();

            upstream1.run();
            upstream2.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", pep.port());
            c.set_timeout(std::chrono::seconds(10));

            auto r1 = UNWRAP(co_await c.async_get("/api/u1"));
            REQUIRE(as_string(r1) == "u1");
            auto r2 = UNWRAP(co_await c.async_get("/api/u2"));
            REQUIRE(as_string(r2) == "u2");

            c.close();
            proxy.stop();
            upstream1.stop();
            upstream2.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy[ticket]: lifecycle provider gets success and release by ticket", "[proxy][ticket]")
{
    struct recording_provider final : server::upstream_provider
    {
        explicit recording_provider(std::string url) : url_(std::move(url)) {}

        net::awaitable<std::string>
        url(server::request&) override
        {
            co_return url_;
        }

        std::uint64_t
        acquire_ticket(std::string const&) override
        {
            acquired.fetch_add(1);
            return 1;
        }

        void
        release_ticket(std::uint64_t ticket) noexcept override
        {
            if (ticket != 1)
            {
                wrong_ticket.fetch_add(1);
            }
            released.fetch_add(1);
        }

        void
        report_success(std::uint64_t ticket) noexcept override
        {
            if (ticket != 1)
            {
                wrong_ticket.fetch_add(1);
            }
            succeeded.fetch_add(1);
        }

        void
        report_failure(std::uint64_t, boost::system::error_code const&) noexcept override
        {
            failed.fetch_add(1);
        }

        std::string url_;
        std::atomic<int> acquired { 0 };
        std::atomic<int> released { 0 };
        std::atomic<int> succeeded { 0 };
        std::atomic<int> failed { 0 };
        std::atomic<int> wrong_ticket { 0 };
    };

    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            server::http_server upstream(pool.get_executor());
            upstream.router().template set_http_handler<httplib::http::method::get>(
                "/who",
                [](server::request&, server::response& resp)
                { resp.set_string_content(std::string("ok"), "text/plain"); });

            auto ep = upstream.listen("127.0.0.1", 0).local_endpoint();
            auto provider = std::make_shared<recording_provider>(
                std::format("http://{}:{}", ep.address().to_string(), ep.port()));

            server::http_server proxy(pool.get_executor());
            proxy.set_reverse_proxy("/api/*", provider);
            proxy.listen("127.0.0.1", 0);
            auto pep = proxy.local_endpoint();

            upstream.run();
            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", pep.port());
            c.set_timeout(std::chrono::seconds(10));

            auto resp = UNWRAP(co_await c.async_get("/api/who"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            CHECK(as_string(resp) == "ok");
            CHECK(provider->acquired.load() >= 1);
            CHECK(provider->succeeded.load() >= 1);

            for (int i = 0; i < 100 && provider->released.load() == 0; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(provider->released.load() >= 1);
            CHECK(provider->failed.load() == 0);
            CHECK(provider->wrong_ticket.load() == 0);

            c.close();
            proxy.stop();
            upstream.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("proxy[ticket]: upstream transport failure is reported", "[proxy][ticket]")
{
    struct failing_provider final : server::upstream_provider
    {
        net::awaitable<std::string>
        url(server::request&) override
        {
            co_return std::string("http://127.0.0.1:1");
        }

        std::uint64_t
        acquire_ticket(std::string const&) override
        {
            acquired.fetch_add(1);
            return 1;
        }

        void
        release_ticket(std::uint64_t) noexcept override
        {
            released.fetch_add(1);
        }

        void
        report_success(std::uint64_t) noexcept override
        {
            succeeded.fetch_add(1);
        }

        void
        report_failure(std::uint64_t, boost::system::error_code const&) noexcept override
        {
            failed.fetch_add(1);
        }

        std::atomic<int> acquired { 0 };
        std::atomic<int> released { 0 };
        std::atomic<int> succeeded { 0 };
        std::atomic<int> failed { 0 };
    };

    net::thread_pool pool { 4 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            auto provider = std::make_shared<failing_provider>();

            server::http_server proxy(pool.get_executor());
            proxy.set_reverse_proxy("/api/*", provider);
            proxy.listen("127.0.0.1", 0);
            auto pep = proxy.local_endpoint();

            proxy.run();

            client::http_client c(pool.get_executor(), "127.0.0.1", pep.port());
            c.set_timeout(std::chrono::seconds(10));

            auto resp = UNWRAP(co_await c.async_get("/api/who"));
            CHECK(resp.result() == httplib::http::status::bad_gateway);
            CHECK(provider->acquired.load() >= 1);
            CHECK(provider->failed.load() >= 1);
            CHECK(provider->succeeded.load() == 0);

            for (int i = 0; i < 100 && provider->released.load() == 0; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(provider->released.load() >= 1);

            c.close();
            proxy.stop();
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}
