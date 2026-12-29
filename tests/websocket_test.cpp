#include "httplib/client/client.hpp"
#include "httplib/client/ws_client.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"

#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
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
                httplib::server::http_server server(pool.get_executor());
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

    // ---- 裸 TCP WebSocket 辅助（协议错误与握手拒绝用例） ----

    struct raw_ws_conn
    {
        httplib::tcp::socket sock;
        std::string rx;

        explicit raw_ws_conn(net::any_io_executor const& ex)
            : sock(ex)
        {
        }
    };

    std::string
    make_masked_frame(unsigned char opcode, std::string_view payload, bool fin = true)
    {
        std::string frame;
        frame.push_back(static_cast<char>((fin ? 0x80 : 0x00) | (opcode & 0x0f)));
        constexpr unsigned char mask[4] = { 0x37, 0xfa, 0x21, 0x3d };
        if (payload.size() <= 125)
        {
            frame.push_back(static_cast<char>(0x80 | payload.size()));
        }
        else
        {
            frame.push_back(static_cast<char>(0x80 | 126));
            frame.push_back(static_cast<char>((payload.size() >> 8) & 0xff));
            frame.push_back(static_cast<char>(payload.size() & 0xff));
        }
        frame.append(reinterpret_cast<char const*>(mask), sizeof(mask));
        for (std::size_t i = 0; i < payload.size(); ++i)
        {
            frame.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i & 3]));
        }
        return frame;
    }

    net::awaitable<void>
    raw_ws_send(raw_ws_conn& c, std::string_view data, boost::system::error_code& ec)
    {
        co_await net::async_write(c.sock, net::buffer(data), net::redirect_error(net::use_awaitable, ec));
    }

    net::awaitable<void>
    raw_ws_fill(raw_ws_conn& c, std::size_t need, boost::system::error_code& ec)
    {
        char buf[1024];
        while (c.rx.size() < need && !ec)
        {
            auto n = co_await c.sock.async_read_some(net::buffer(buf), net::redirect_error(net::use_awaitable, ec));
            if (ec)
            {
                co_return;
            }
            c.rx.append(buf, n);
        }
    }

    net::awaitable<std::string>
    raw_ws_take(raw_ws_conn& c, std::size_t n, boost::system::error_code& ec)
    {
        co_await raw_ws_fill(c, n, ec);
        if (ec || c.rx.size() < n)
        {
            co_return std::string {};
        }
        auto out = c.rx.substr(0, n);
        c.rx.erase(0, n);
        co_return out;
    }

    net::awaitable<void>
    raw_ws_upgrade(raw_ws_conn& c,
                   httplib::tcp::endpoint ep,
                   std::string_view path,
                   boost::system::error_code& ec)
    {
        co_await c.sock.async_connect(ep, net::redirect_error(net::use_awaitable, ec));
        if (ec)
        {
            co_return;
        }
        std::string req;
        req.append("GET ").append(path).append(" HTTP/1.1\r\n");
        req.append("Host: localhost\r\n");
        req.append("Upgrade: websocket\r\n");
        req.append("Connection: Upgrade\r\n");
        req.append("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n");
        req.append("Sec-WebSocket-Version: 13\r\n\r\n");
        co_await raw_ws_send(c, req, ec);
        if (ec)
        {
            co_return;
        }
        for (;;)
        {
            auto const pos = c.rx.find("\r\n\r\n");
            if (pos != std::string::npos)
            {
                c.rx.erase(0, pos + 4);
                co_return;
            }
            co_await raw_ws_fill(c, c.rx.size() + 1, ec);
            if (ec)
            {
                co_return;
            }
        }
    }

    struct raw_ws_frame
    {
        bool fin = false;
        unsigned char opcode = 0;
        std::string payload;
        boost::system::error_code ec;
    };

    net::awaitable<raw_ws_frame>
    raw_ws_read_frame(raw_ws_conn& c)
    {
        raw_ws_frame f;
        auto hdr = co_await raw_ws_take(c, 2, f.ec);
        if (f.ec)
        {
            co_return f;
        }
        auto const b0 = static_cast<unsigned char>(hdr[0]);
        auto const b1 = static_cast<unsigned char>(hdr[1]);
        f.fin = (b0 & 0x80) != 0;
        f.opcode = static_cast<unsigned char>(b0 & 0x0f);
        bool const masked = (b1 & 0x80) != 0;
        std::uint64_t len = b1 & 0x7f;
        if (len == 126)
        {
            auto ext = co_await raw_ws_take(c, 2, f.ec);
            if (f.ec)
            {
                co_return f;
            }
            len = (static_cast<std::uint64_t>(static_cast<unsigned char>(ext[0])) << 8)
                  | static_cast<unsigned char>(ext[1]);
        }
        else if (len == 127)
        {
            auto ext = co_await raw_ws_take(c, 8, f.ec);
            if (f.ec)
            {
                co_return f;
            }
            len = 0;
            for (auto ch : ext)
            {
                len = (len << 8) | static_cast<unsigned char>(ch);
            }
        }
        unsigned char mask[4] = {};
        if (masked)
        {
            auto m = co_await raw_ws_take(c, 4, f.ec);
            if (f.ec)
            {
                co_return f;
            }
            for (int i = 0; i < 4; ++i)
            {
                mask[i] = static_cast<unsigned char>(m[i]);
            }
        }
        f.payload = co_await raw_ws_take(c, static_cast<std::size_t>(len), f.ec);
        if (masked)
        {
            for (std::size_t i = 0; i < f.payload.size(); ++i)
            {
                f.payload[i] = static_cast<char>(static_cast<unsigned char>(f.payload[i]) ^ mask[i & 3]);
            }
        }
        co_return f;
    }

    std::uint16_t
    close_code_from_payload(std::string_view payload)
    {
        if (payload.size() < 2)
        {
            return 0;
        }
        return static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8)
                                          | static_cast<unsigned char>(payload[1]));
    }

    /// 裸 TCP 一次性请求，读到对端关闭为止（用于握手被拒的 HTTP 响应）。
    net::awaitable<std::string>
    raw_http_exchange(httplib::tcp::endpoint ep, std::string_view request, boost::system::error_code& ec)
    {
        auto ex = co_await net::this_coro::executor;
        httplib::tcp::socket sock(ex);
        co_await sock.async_connect(ep, net::redirect_error(net::use_awaitable, ec));
        if (ec)
        {
            co_return std::string {};
        }
        co_await net::async_write(sock, net::buffer(request), net::redirect_error(net::use_awaitable, ec));
        if (ec)
        {
            co_return std::string {};
        }
        std::string resp;
        char buf[1024];
        for (;;)
        {
            boost::system::error_code read_ec;
            auto n = co_await sock.async_read_some(net::buffer(buf), net::redirect_error(net::use_awaitable, read_ec));
            if (read_ec)
            {
                break;
            }
            resp.append(buf, n);
        }
        co_return resp;
    }

    template <typename Server>
    void
    add_dummy_ws_route(Server& server, std::string_view path)
    {
        server.router().set_ws_handler(
            path,
            [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
            [](httplib::server::websocket_conn::weak_ptr, httplib::websocket_message) -> net::awaitable<void>
            { co_return; },
            [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
            { co_return; });
    }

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

// ===========================================================================
// Large message fragmentation and reassembly
// ===========================================================================

TEST_CASE("websocket: large message is fragmented and reassembled", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-large",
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
            std::string const big(12000, 'x');
            std::string received;
            ws_done done;

            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/ws-large",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    REQUIRE(!ec);
                    ws.send(httplib::websocket_message(big, false));
                    co_return;
                },
                [&](httplib::websocket_message msg) -> net::awaitable<void>
                {
                    received = msg.data();
                    ws.close();
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.wait();
            REQUIRE(received == big);
            co_return;
        });
}

// ===========================================================================
// Control frame payload limit
// ===========================================================================

TEST_CASE("websocket: ping payload over 125 bytes is rejected", "[websocket]")
{
    run_ws(
        [](auto& server) { add_dummy_ws_route(server, "/ws-ping-limit"); },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            boost::system::error_code ec;
            co_await ws.async_connect("/ws-ping-limit", {}, std::chrono::seconds(5), ec);
            REQUIRE(!ec);

            std::string const too_long(126, 'p');
            co_await ws.async_ping(too_long, ec);
            REQUIRE(ec == net::error::make_error_code(net::error::message_size));
            co_return;
        });
}

// ===========================================================================
// Frame / close payload validation
// ===========================================================================

TEST_CASE("websocket: invalid utf8 text frame closes with 1007", "[websocket]")
{
    run_ws(
        [](auto& server) { add_dummy_ws_route(server, "/ws-bad-utf8"); },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            raw_ws_conn c(pool.get_executor());
            boost::system::error_code ec;
            co_await raw_ws_upgrade(c, ep, "/ws-bad-utf8", ec);
            REQUIRE(!ec);

            std::string const invalid_utf8("\xC3\x28", 2);
            co_await raw_ws_send(c, make_masked_frame(0x1, invalid_utf8), ec);
            REQUIRE(!ec);

            auto frame = co_await raw_ws_read_frame(c);
            REQUIRE(!frame.ec);
            REQUIRE(frame.opcode == 0x8);
            REQUIRE(close_code_from_payload(frame.payload) == 1007);

            boost::system::error_code ignored;
            c.sock.close(ignored);
            co_return;
        });
}

TEST_CASE("websocket: invalid close code closes with 1002", "[websocket]")
{
    run_ws(
        [](auto& server) { add_dummy_ws_route(server, "/ws-bad-close"); },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            raw_ws_conn c(pool.get_executor());
            boost::system::error_code ec;
            co_await raw_ws_upgrade(c, ep, "/ws-bad-close", ec);
            REQUIRE(!ec);

            // 1005 (no status) 不允许出现在 close 帧负载中。
            std::string const bad_close("\x03\xED", 2);
            co_await raw_ws_send(c, make_masked_frame(0x8, bad_close), ec);
            REQUIRE(!ec);

            auto frame = co_await raw_ws_read_frame(c);
            REQUIRE(!frame.ec);
            REQUIRE(frame.opcode == 0x8);
            REQUIRE(close_code_from_payload(frame.payload) == 1002);

            boost::system::error_code ignored;
            c.sock.close(ignored);
            co_return;
        });
}

// ===========================================================================
// Handshake rejection responses
// ===========================================================================

TEST_CASE("websocket: handshake missing Sec-WebSocket-Key returns 400", "[websocket]")
{
    run_ws(
        [](auto& server) { add_dummy_ws_route(server, "/ws-no-key"); },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            (void)pool;
            std::string const req = "GET /ws-no-key HTTP/1.1\r\n"
                                    "Host: localhost\r\n"
                                    "Connection: Upgrade\r\n"
                                    "Upgrade: websocket\r\n"
                                    "Sec-WebSocket-Version: 13\r\n\r\n";
            boost::system::error_code ec;
            auto resp = co_await raw_http_exchange(ep, req, ec);
            REQUIRE(!ec);
            REQUIRE(resp.starts_with("HTTP/1.1 400"));
            REQUIRE(resp.find("Sec-WebSocket-Key") != std::string::npos);
            co_return;
        });
}

TEST_CASE("websocket: handshake unsupported version returns 426", "[websocket]")
{
    run_ws(
        [](auto& server) { add_dummy_ws_route(server, "/ws-bad-version"); },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            (void)pool;
            std::string const req = "GET /ws-bad-version HTTP/1.1\r\n"
                                    "Host: localhost\r\n"
                                    "Connection: Upgrade\r\n"
                                    "Upgrade: websocket\r\n"
                                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                    "Sec-WebSocket-Version: 8\r\n\r\n";
            boost::system::error_code ec;
            auto resp = co_await raw_http_exchange(ep, req, ec);
            REQUIRE(!ec);
            REQUIRE(resp.starts_with("HTTP/1.1 426"));
            REQUIRE(resp.find("Sec-WebSocket-Version: 13\r\n") != std::string::npos);
            co_return;
        });
}

// ===========================================================================
// 回调期出站合批：一次读批内的多条 frame 回显保持顺序，超 64KB 阈值自动分段写出
// ===========================================================================

TEST_CASE("websocket: pipelined frames are echoed in order with batched writes", "[websocket]")
{
    run_ws(
        [](auto& server)
        {
            server.router().set_ws_handler(
                "/ws-pipe",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn,
                   httplib::websocket_message msg) -> net::awaitable<void>
                {
                    if (auto c = conn.lock())
                    {
                        boost::system::error_code ec;
                        co_await c->async_send(msg, ec);
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });
        },
        [](auto& pool, auto& ep) -> net::awaitable<void>
        {
            boost::system::error_code ec;
            raw_ws_conn conn(pool.get_executor());
            co_await raw_ws_upgrade(conn, ep, "/ws-pipe", ec);
            REQUIRE_FALSE(ec);

            constexpr int kCount = 12;
            constexpr std::size_t kBig = 12 * 1024;
            std::vector<std::string> expected;
            std::string wire;
            wire.reserve(kCount * (kBig + 14));
            for (int i = 0; i < kCount; ++i)
            {
                std::string payload = "msg-" + std::to_string(i);
                if (i % 2 == 1)
                {
                    payload.assign(kBig, static_cast<char>('a' + i));
                }
                expected.push_back(payload);
                wire += make_masked_frame(0x1, payload);
            }
            REQUIRE(wire.size() > 64 * 1024);

            co_await raw_ws_send(conn, wire, ec);
            REQUIRE_FALSE(ec);

            for (int i = 0; i < kCount; ++i)
            {
                // 服务端默认 4096 自动分片：大消息会拆成首帧 + 续帧，按 fin 拼回整条消息。
                std::string assembled;
                for (;;)
                {
                    auto frame = co_await raw_ws_read_frame(conn);
                    REQUIRE_FALSE(frame.ec);
                    REQUIRE(frame.opcode == (assembled.empty() ? 0x1 : 0x0));
                    assembled += frame.payload;
                    if (frame.fin)
                    {
                        break;
                    }
                }
                REQUIRE(assembled == expected[static_cast<std::size_t>(i)]);
            }
            co_return;
        });
}
