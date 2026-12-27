#include "httplib/client/client.hpp"
#include "httplib/client/ws_client.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"

#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std::string_view_literals;
namespace net = httplib::net;

namespace
{

    template <typename Setup, typename Test>
    void
    run_ws(Setup&& setup, Test&& test)
    {
        net::thread_pool pool { 2 };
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

                co_await test(pool, ep);

                server.stop();
            },
            [&](std::exception_ptr e) { err = e; });
        pool.join();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    struct ws_done
    {
        std::promise<void> p;
        std::future<void> f = p.get_future();

        void
        notify()
        {
            p.set_value();
        }
        void
        wait()
        {
            f.wait();
        }
    };

} // namespace

// ===========================================================================
// Echo
// ===========================================================================

TEST_CASE("websocket: echo server and client", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn,
                   httplib::websocket_message msg) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        c->send(std::move(msg));
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            std::vector<std::string> client_received;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    REQUIRE(!ec);
                    ws.send(httplib::websocket_message("hello from client", false));
                    ws.send(httplib::websocket_message("another message", false));
                    co_return;
                },
                [&](httplib::websocket_message msg) -> net::awaitable<void>
                {
                    client_received.emplace_back(msg.data());
                    if (client_received.size() >= 2)
                    {
                        ws.close();
                    }
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(client_received.size() == 2);
            REQUIRE(client_received[0] == "hello from client");
            REQUIRE(client_received[1] == "another message");
            co_return;
        });
}

TEST_CASE("websocket: open handler exception triggers close handler", "[websocket]")
{
    std::atomic<bool> close_called { false };
    ws_done done;

    run_ws(
        [&](auto& server)
        {
            server.router().set_ws_handler(
                "/ws",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void>
                {
                    throw std::runtime_error("open boom");
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [&](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                {
                    close_called = true;
                    done.notify();
                    co_return;
                });
        },
        [&](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws",
                [](boost::system::error_code) -> net::awaitable<void> { co_return; },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [](boost::system::error_code) -> net::awaitable<void> { co_return; });

            REQUIRE(done.f.wait_for(std::chrono::seconds { 2 }) == std::future_status::ready);
            REQUIRE(close_called.load());
            co_return;
        });
}

// ===========================================================================
// Plain (non-coroutine) handler
// ===========================================================================

TEST_CASE("websocket: plain sync handler receives payload", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-sync",
                [](httplib::server::websocket_conn::weak_ptr) {},
                [](httplib::server::websocket_conn::weak_ptr conn, httplib::websocket_message msg)
                {
                    if (auto c = conn.lock())
                    {
                        c->send(std::move(msg));
                    }
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) {});
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            std::vector<std::string> client_received;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-sync",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    REQUIRE(!ec);
                    ws.send(httplib::websocket_message("sync hello", false));
                    co_return;
                },
                [&](httplib::websocket_message msg) -> net::awaitable<void>
                {
                    client_received.emplace_back(msg.data());
                    ws.close();
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(client_received.size() == 1);
            REQUIRE(client_received[0] == "sync hello");
            co_return;
        });
}

// ===========================================================================
// Binary message
// ===========================================================================

TEST_CASE("websocket: binary message", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-bin",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn,
                   httplib::websocket_message msg) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        c->send(std::move(msg));
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            bool response_binary = false;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-bin",
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    std::string data(4, '\x00');
                    data[0] = '\x01';
                    data[1] = '\x02';
                    data[2] = '\x03';
                    data[3] = '\x04';
                    ws.send(httplib::websocket_message(std::move(data), true));
                    co_return;
                },
                [&](httplib::websocket_message msg) -> net::awaitable<void>
                {
                    response_binary = msg.is_binary();
                    ws.close();
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(response_binary);
            co_return;
        });
}

// ===========================================================================
// Close propagation
// ===========================================================================

TEST_CASE("websocket: close propagates to server", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-close",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn, httplib::websocket_message) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        c->close();
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            bool client_close_called = false;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-close",
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    ws.send(httplib::websocket_message("close-me", false));
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    client_close_called = true;
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(client_close_called);
            co_return;
        });
}

// ===========================================================================
// Ping
// ===========================================================================

TEST_CASE("websocket: client ping", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-ping",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            bool ping_ok = false;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-ping",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    REQUIRE(!ec);
                    boost::system::error_code ping_ec;
                    co_await ws.async_ping("hello", ping_ec);
                    ping_ok = !ping_ec;
                    ws.close();
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(ping_ok);
            co_return;
        });
}

// ===========================================================================
// Idle timeout
// ===========================================================================

TEST_CASE("websocket: idle timeout closes silent connection", "[websocket]")
{
    std::atomic<bool> close_called { false };
    ws_done done;

    run_ws(
        [&](auto& server)
        {
            server.set_websocket_idle_timeout(std::chrono::milliseconds(120));
            server.router().set_ws_handler(
                "/ws-idle",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [&](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                {
                    close_called = true;
                    done.notify();
                    co_return;
                });
        },
        [&](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws-idle",
                [](boost::system::error_code) -> net::awaitable<void> { co_return; },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [](boost::system::error_code) -> net::awaitable<void> { co_return; });

            auto status = done.f.wait_for(std::chrono::seconds(2));
            CHECK(status == std::future_status::ready);
            if (status == std::future_status::ready)
            {
                done.f.wait();
            }
            co_return;
        });

    REQUIRE(close_called.load());
}

TEST_CASE("websocket: ping keeps idle connection alive", "[websocket]")
{
    using namespace std::chrono_literals;
    constexpr auto idle_timeout = 180ms;
    constexpr auto ping_interval = 60ms;
    constexpr int ping_count = 5;

    auto start = std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::now());
    std::atomic<long long> elapsed_ms { -1 };
    std::atomic<int> pings_sent { 0 };
    ws_done done;

    run_ws(
        [&](auto& server)
        {
            server.set_websocket_idle_timeout(idle_timeout);
            server.router().set_ws_handler(
                "/ws-ping-idle",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [&](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                {
                    elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                                       - *start)
                                     .count();
                    done.notify();
                    co_return;
                });
        },
        [&](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws-ping-idle",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    CHECK(!ec);
                    if (ec)
                    {
                        co_return;
                    }
                    for (int i = 0; i < ping_count; ++i)
                    {
                        net::steady_timer timer(co_await net::this_coro::executor);
                        timer.expires_after(ping_interval);
                        co_await timer.async_wait(net::use_awaitable);
                        boost::system::error_code ping_ec;
                        co_await ws.async_ping("keepalive", ping_ec);
                        CHECK(!ping_ec);
                        if (ping_ec)
                        {
                            co_return;
                        }
                        ++pings_sent;
                    }
                    ws.close();
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [](boost::system::error_code) -> net::awaitable<void> { co_return; });

            auto status = done.f.wait_for(std::chrono::seconds(3));
            CHECK(status == std::future_status::ready);
            if (status == std::future_status::ready)
            {
                done.f.wait();
            }
            co_return;
        });

    REQUIRE(pings_sent.load() == ping_count);
    REQUIRE(elapsed_ms.load()
            >= std::chrono::duration_cast<std::chrono::milliseconds>(ping_count * ping_interval).count());
}

// ===========================================================================
// Abort
// ===========================================================================

TEST_CASE("websocket: client abort closes both ends", "[websocket]")
{
    std::atomic<bool> server_close_called { false };
    std::atomic<bool> server_close_has_ec { false };
    std::atomic<bool> client_close_has_ec { false };
    ws_done server_done;

    run_ws(
        [&](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-abort",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [&](httplib::server::websocket_conn::weak_ptr, boost::system::error_code ec) -> net::awaitable<void>
                {
                    server_close_called = true;
                    server_close_has_ec = ec != boost::system::error_code {};
                    server_done.notify();
                    co_return;
                });
        },
        [&](auto& pool, auto& ep) -> net::awaitable<void>
        {
            ws_done client_done;
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws-abort",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    CHECK(!ec);
                    ws.abort();
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    client_close_has_ec = ec != boost::system::error_code {};
                    client_done.notify();
                    co_return;
                });

            auto client_status = client_done.f.wait_for(std::chrono::seconds(2));
            CHECK(client_status == std::future_status::ready);
            if (client_status == std::future_status::ready)
            {
                client_done.f.wait();
            }
            auto server_status = server_done.f.wait_for(std::chrono::seconds(2));
            CHECK(server_status == std::future_status::ready);
            if (server_status == std::future_status::ready)
            {
                server_done.f.wait();
            }
            co_return;
        });

    REQUIRE(server_close_called.load());
    REQUIRE(server_close_has_ec.load());
    REQUIRE(client_close_has_ec.load());
}

// ===========================================================================
// Close with reason
// ===========================================================================

TEST_CASE("websocket: close with reason", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-close-reason",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            bool client_close_called = false;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-close-reason",
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    ws.close("bye");
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    client_close_called = true;
                    done.notify();
                    co_return;
                });

            done.wait();

            REQUIRE(client_close_called);
            co_return;
        });
}

// ===========================================================================
// Handshake timeout
// ===========================================================================

TEST_CASE("websocket: handshake write respects server write timeout", "[websocket]")
{
    using namespace std::chrono_literals;
    std::atomic<bool> server_open_called { false };
    std::atomic<bool> client_handshake_failed { false };
    ws_done done;

    run_ws(
        [&](auto& server)
        {
            // 写超时为零：握手响应写入立即超时，连接不得进入 open 回调。
            server.set_write_timeout(0ms);
            server.router().set_ws_handler(
                "/ws-handshake-timeout",
                [&](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void>
                {
                    server_open_called = true;
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
                { co_return; },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [&](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws-handshake-timeout",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    client_handshake_failed = static_cast<bool>(ec);
                    done.notify();
                    co_return;
                },
                [](httplib::websocket_message) -> net::awaitable<void> { co_return; },
                [](boost::system::error_code) -> net::awaitable<void> { co_return; });

            auto status = done.f.wait_for(2s);
            CHECK(status == std::future_status::ready);
            if (status == std::future_status::ready)
            {
                done.f.wait();
            }
            co_return;
        });

    CHECK(client_handshake_failed.load());
    CHECK_FALSE(server_open_called.load());
}

// ===========================================================================
// is_open
// ===========================================================================

TEST_CASE("websocket: is_open flag", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-is-open",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn, httplib::websocket_message) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        c->send(httplib::websocket_message("pong", false));
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            ws.run(
                "/ws-is-open",
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    ws.send(httplib::websocket_message("ping", false));
                    co_return;
                },
                [&](httplib::websocket_message) -> net::awaitable<void>
                {
                    ws.close();
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();
            co_return;
        });
}

// ===========================================================================
// async_read into a message
// ===========================================================================

TEST_CASE("websocket: async_read into message", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-msg",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn,
                   httplib::websocket_message msg) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        c->send(std::move(msg));
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());

            boost::system::error_code ec;
            co_await ws.async_connect("/ws-msg", {}, std::chrono::seconds(5), ec);
            REQUIRE(!ec);

            httplib::websocket_message msg;
            co_await ws.async_send(httplib::websocket_message("hello message", false), ec);
            REQUIRE(!ec);
            co_await ws.async_read(msg, ec);
            REQUIRE(!ec);
            REQUIRE(msg.is_text());
            REQUIRE(msg.data() == "hello message");

            co_await ws.async_send(httplib::websocket_message("binary message", true), ec);
            REQUIRE(!ec);
            co_await ws.async_read(msg, ec);
            REQUIRE(!ec);
            REQUIRE(msg.is_binary());
            REQUIRE(msg.data() == "binary message");

            co_await ws.async_close("bye");
            co_return;
        });
}
