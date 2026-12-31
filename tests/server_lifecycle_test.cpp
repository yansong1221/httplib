#include "common.hpp"
#include "httplib/server/response.hpp"
#include <atomic>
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
            httplib::server::http_server server;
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
            httplib::server::http_server server;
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

TEST_CASE("http_server: multiple worker cores share one listening port", "[server]")
{
    constexpr std::size_t core_count = 3;

    httplib::server::http_server server(core_count);
    auto exs = server.executors();
    REQUIRE(exs.size() == core_count);
    REQUIRE(server.executor() == exs.front());
    REQUIRE(exs[0] != exs[1]);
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
}

TEST_CASE("http_server: multi-core restart with pending read timeouts", "[server]")
{
    constexpr std::size_t core_count = 4;

    httplib::server::http_server server(core_count);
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

        // 建立多条只连接不发送请求的连接，让各核都挂起读超时 entry，再直接停机。
        net::io_context client_ioc;
        std::vector<net::ip::tcp::socket> stalled;
        stalled.reserve(core_count * 2);
        for (std::size_t i = 0; i < core_count * 2; ++i)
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
}

TEST_CASE("http_server: runtime config setters are safe under concurrent requests", "[server]")
{
    httplib::server::http_server server(2);
    test_common::setup_logger(server);
    server.router().set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"sv); });
    server.listen("127.0.0.1", 0);
    auto ep = server.local_endpoint();
    auto run_future = server.run();

    std::atomic<bool> done { false };
    std::exception_ptr setter_err;
    std::thread setter(
        [&]
        {
            try
            {
                auto sink = std::make_shared<spdlog::sinks::null_sink_mt>();
                httplib::form_data::param params;
                params.max_file_size = 1024;
                for (int i = 0; i < 200 && !done.load(); ++i)
                {
                    server.set_logger(std::make_shared<spdlog::logger>("churn", sink));
                    server.set_compress_content_types([](std::string_view) { return false; });
                    server.set_form_data_config(params);
                }
                server.set_compress_content_types({});
                server.set_logger(nullptr);
            }
            catch (...)
            {
                setter_err = std::current_exception();
            }
        });

    for (int i = 0; i < 60; ++i)
    {
        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));
    }
    done.store(true);
    setter.join();
    if (setter_err)
    {
        std::rethrow_exception(setter_err);
    }

    server.stop().wait();
    run_future.wait();
}

TEST_CASE("http_server: serves connections across multiple cores", "[server]")
{
    httplib::server::http_server server(2);
    test_common::setup_logger(server);
    server.router().set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"sv); });
    server.listen("127.0.0.1", 0);
    auto ep = server.local_endpoint();
    auto run_future = server.run();

    for (int i = 0; i < 16; ++i)
    {
        auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
        REQUIRE(response.find("200 OK") != std::string::npos);
        REQUIRE(response.ends_with("pong"));
    }

    server.stop().wait();
    REQUIRE(run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
}

TEST_CASE("http_server: borrows an external io_context", "[server]")
{
    net::io_context ioc;
    std::future<boost::system::error_code> run_future;
    {
        httplib::server::http_server server(ioc);
        test_common::setup_logger(server);
        server.router().set_http_handler<httplib::http::method::get>(
            "/ping",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("pong"sv, "text/plain"sv); });
        server.listen("127.0.0.1", 0);
        auto ep = server.local_endpoint();
        run_future = server.run();

        std::atomic<bool> run_exited { false };
        std::atomic<bool> forced_stop { false };
        std::thread io(
            [&]
            {
                ioc.run();
                run_exited.store(true);
            });
        for (int i = 0; i < 8; ++i)
        {
            auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
            REQUIRE(response.find("200 OK") != std::string::npos);
            REQUIRE(response.ends_with("pong"));
        }

        server.stop().wait();
        REQUIRE(run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
        // 停止后服务器不应在外部执行器上残留保活工作：io_context.run() 应自然返回。
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!run_exited.load() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!run_exited.load())
        {
            forced_stop.store(true);
            ioc.stop();
        }
        io.join();
        REQUIRE_FALSE(forced_stop.load());
    }
}

TEST_CASE("http_server: borrows an external thread_pool across multiple strands", "[server]")
{
    net::thread_pool pool(2);
    {
        httplib::server::http_server server(pool.get_executor(), 2);
        test_common::setup_logger(server);
        server.router().set_http_handler<httplib::http::method::get>(
            "/ping",
            [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content("pong"sv, "text/plain"sv); });
        server.listen("127.0.0.1", 0);
        auto ep = server.local_endpoint();
        auto run_future = server.run();

        for (int i = 0; i < 16; ++i)
        {
            auto response = test_common::raw_request(ep, "GET /ping HTTP/1.0\r\nHost: localhost\r\n\r\n");
            REQUIRE(response.find("200 OK") != std::string::npos);
            REQUIRE(response.ends_with("pong"));
        }

        server.stop().wait();
        REQUIRE(run_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    }
    pool.join();
}

TEST_CASE("http_server: listen protocol set validation", "[server]")
{
    using httplib::server::http_protocol;
    REQUIRE(has_protocol(http_protocol::http1 | http_protocol::h2c, http_protocol::http1));
    REQUIRE_FALSE(has_protocol(http_protocol::http1, http_protocol::h2c));

    {
        httplib::server::http_server server;
        REQUIRE_NOTHROW(server.listen("127.0.0.1", 0, http_protocol::none));
        REQUIRE(server.local_endpoint().port() != 0);
    }
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen("127.0.0.1", 0, http_protocol::http2);
        }(),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen_tls("127.0.0.1", 0, http_protocol::h2c);
        }(),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen_tls("127.0.0.1", 0, http_protocol::http1);
        }(),
        boost::system::system_error);
#if !HTTPLIB_TEST_HTTP2
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen("127.0.0.1", 0, http_protocol::h2c);
        }(),
        boost::system::system_error);
    REQUIRE_THROWS_AS(
        []()
        {
            httplib::server::http_server server;
            server.listen_tls("127.0.0.1", 0, http_protocol::http2);
        }(),
        boost::system::system_error);
#endif
}
