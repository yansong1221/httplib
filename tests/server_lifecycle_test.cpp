#include "common.hpp"
#include "httplib/server/response.hpp"
#include <boost/asio/use_awaitable.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <thread>

TEST_CASE("http_server: async_stop waits for the run loop to finish", "[server]")
{
    net::thread_pool pool { 1 };
    std::exception_ptr err;
    bool stop_done = false;
    bool run_ready_on_return = false;

    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            httplib::server::http_server server(pool.get_executor());
            test_common::setup_logger(server);
            server.listen("127.0.0.1", 0);

            auto run_future = server.run();

            // Let async_run() claim the running flag and start accepting.
            co_await net::post(pool.get_executor(), net::use_awaitable);

            co_await server.async_stop();
            stop_done = true;

            run_ready_on_return = (run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
        },
        [&](std::exception_ptr e) { err = e; });

    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
    REQUIRE(stop_done);
    REQUIRE(run_ready_on_return);
}

TEST_CASE("http_server: can be run again after async_stop", "[server]")
{
    net::thread_pool pool { 1 };
    std::exception_ptr err;
    int completed_runs = 0;

    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            httplib::server::http_server server(pool.get_executor());
            test_common::setup_logger(server);

            for (int i = 0; i < 2; ++i)
            {
                server.listen("127.0.0.1", 0);
                auto run_future = server.run();

                // Let async_run() claim the running flag and start accepting.
                co_await net::post(pool.get_executor(), net::use_awaitable);

                co_await server.async_stop();
                if (run_future.wait_for(std::chrono::seconds(1)) != std::future_status::ready)
                {
                    co_return;
                }
                ++completed_runs;
            }
        },
        [&](std::exception_ptr e) { err = e; });

    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
    REQUIRE(completed_runs == 2);
}

TEST_CASE("http_server: prearmed accept loops share one listening port", "[server]")
{
    net::thread_pool pool { 4 };
    httplib::server::http_server server(pool.get_executor());
    REQUIRE(server.executor() == pool.get_executor());
    test_common::setup_logger(server);
    server.router().set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"sv); });
    server.listen("127.0.0.1", 0);
    auto ep = server.local_endpoint();
    auto run_future = server.run();

    for (int i = 0; i < 24; ++i)
    {
        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));
    }

    server.stop();
    run_future.wait();
    pool.join();
}

TEST_CASE("http_server: restart with pending read timeouts", "[server]")
{
    constexpr std::size_t stalled_count = 8;

    net::thread_pool pool { 4 };
    httplib::server::http_server server(pool.get_executor());
    test_common::setup_logger(server);
    server.set_read_timeout(std::chrono::milliseconds(200));

    for (int round = 0; round < 3; ++round)
    {
        // router 在 stop 后会 reset，重启前需重新注册路由。
        server.router().set_http_handler<httplib::http::method::get>(
            "/ping",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("pong"sv, "text/plain"sv); });
        server.listen("127.0.0.1", 0);
        auto ep = server.local_endpoint();
        auto run_future = server.run();

        // 建立多条只连接不发送请求的连接，让它们挂起读超时 entry，再直接停机。
        net::io_context client_ioc;
        std::vector<net::ip::tcp::socket> stalled;
        stalled.reserve(stalled_count);
        for (std::size_t i = 0; i < stalled_count; ++i)
        {
            stalled.emplace_back(client_ioc);
            boost::system::error_code ec;
            stalled.back().connect(ep, ec);
            REQUIRE_FALSE(ec);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));

        server.stop().wait();
        run_future.wait();
        REQUIRE(run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    }
    pool.join();
}

TEST_CASE("http_server: external io_context drives the server", "[server]")
{
    net::io_context ioc;
    httplib::server::http_server server(ioc);
    test_common::setup_logger(server);
    REQUIRE(&net::query(server.executor(), net::execution::context) == &ioc);

    server.router().set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"sv); });
    server.listen("127.0.0.1", 0);
    auto ep = server.local_endpoint();

    auto run_future = server.run();
    std::thread driver([&]() { ioc.run(); });

    for (int i = 0; i < 16; ++i)
    {
        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));
    }

    server.stop().wait();
    run_future.wait();
    driver.join();
    REQUIRE(run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
}

TEST_CASE("http_server: external any_io_executor with multi-threaded io_context", "[server]")
{
    net::io_context ioc;
    httplib::server::http_server server(net::any_io_executor(ioc.get_executor()));
    test_common::setup_logger(server);

    server.router().set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"sv); });
    server.listen("127.0.0.1", 0);
    auto ep = server.local_endpoint();

    auto run_future = server.run();
    std::thread driver_a([&]() { ioc.run(); });
    std::thread driver_b([&]() { ioc.run(); });

    for (int i = 0; i < 32; ++i)
    {
        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));
    }

    server.stop().wait();
    run_future.wait();
    driver_a.join();
    driver_b.join();
}
