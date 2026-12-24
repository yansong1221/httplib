#include "common.hpp"
#include "httplib/client/ws_client.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <atomic>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace std::string_view_literals;
namespace net = httplib::net;
using test_common::run;

namespace
{
    struct named_mw
    {
        std::string name;
        std::shared_ptr<std::vector<std::string>> events;

        bool
        before(httplib::server::request&, httplib::server::response&)
        {
            events->push_back(name + "_before");
            return true;
        }

        bool
        after(httplib::server::request&, httplib::server::response&)
        {
            events->push_back(name + "_after");
            return true;
        }
    };

    struct short_circuit_mw
    {
        std::shared_ptr<std::vector<std::string>> events;

        bool
        before(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("short_before");
            resp.set_string_content("blocked"sv, "text/plain"sv, httplib::status::forbidden);
            return false;
        }

        bool
        after(httplib::server::request&, httplib::server::response&)
        {
            events->push_back("short_after");
            return true;
        }
    };

    struct status_recording_mw
    {
        std::shared_ptr<std::vector<std::string>> events;

        bool
        before(httplib::server::request&, httplib::server::response&)
        {
            events->push_back("group_before");
            return true;
        }

        bool
        after(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back(resp.result() == httplib::status::bad_request ? "group_after_handled"
                                                                            : "group_after_other");
            return true;
        }
    };

    struct counting_mw
    {
        std::shared_ptr<std::atomic<int>> calls;

        bool
        before(httplib::server::request&, httplib::server::response&)
        {
            ++(*calls);
            return true;
        }
    };

    struct ws_done
    {
        std::promise<void> promise;
        std::future<void> future = promise.get_future();

        void
        notify()
        {
            promise.set_value();
        }
    };

    template <typename T>
    concept has_root_hooks
        = requires(T& r,
                   void (*nf)(httplib::server::request&, httplib::server::response&),
                   void (*ex)(httplib::server::request&, httplib::server::response&, std::exception_ptr),
                   void (*post)(httplib::server::request&, httplib::server::response&)) {
              r.set_http_not_found_handler(nf);
              r.set_exception_handler(ex);
              r.set_post_routing_handler(post);
          };
} // namespace

TEST_CASE("Router group: prefix joins route keys and child handle is copyable", "[router][group]")
{
    run(
        [](auto& server)
        {
            std::optional<httplib::server::sub_router> saved;
            auto& root = server.router();

            auto api = root.group("api/");
            saved.emplace(api);
            api.set_http_handler<httplib::method::get>("/users",
                                                       [](httplib::server::request&, httplib::server::response& resp)
                                                       { resp.set_string_content("users"sv, "text/plain"sv); });
            api.set_http_handler<httplib::method::get>("/",
                                                       [](httplib::server::request&, httplib::server::response& resp)
                                                       { resp.set_string_content("slash"sv, "text/plain"sv); });
            api.set_http_handler<httplib::method::get>("",
                                                       [](httplib::server::request&, httplib::server::response& resp)
                                                       { resp.set_string_content("bare"sv, "text/plain"sv); });

            // 保存下来的子句柄在 group() 返回后仍可继续向同一张路由表注册。
            saved->set_http_handler<httplib::method::get>("/late",
                                                          [](httplib::server::request&, httplib::server::response& resp)
                                                          { resp.set_string_content("late"sv, "text/plain"sv); });
            saved->set_lazy_http_handler<httplib::method::get>(
                "/lazy",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("lazy"sv, "text/plain"sv); });

            auto v1 = root.group("/v1");
            auto v2 = v1.group("/v2/");
            v2.set_http_handler<httplib::method::get>("/deep",
                                                      [](httplib::server::request&, httplib::server::response& resp)
                                                      { resp.set_string_content("deep"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto users = UNWRAP(co_await client.async_get("/api/users"));
            REQUIRE(users.result() == httplib::status::ok);
            REQUIRE(users.as_string() == "users");

            auto slash = UNWRAP(co_await client.async_get("/api/"));
            REQUIRE(slash.result() == httplib::status::ok);
            REQUIRE(slash.as_string() == "slash");

            auto bare = UNWRAP(co_await client.async_get("/api"));
            REQUIRE(bare.result() == httplib::status::ok);
            REQUIRE(bare.as_string() == "bare");

            auto late = UNWRAP(co_await client.async_get("/api/late"));
            REQUIRE(late.result() == httplib::status::ok);
            REQUIRE(late.as_string() == "late");

            auto lazy = UNWRAP(co_await client.async_get("/api/lazy"));
            REQUIRE(lazy.result() == httplib::status::ok);
            REQUIRE(lazy.as_string() == "lazy");

            auto deep = UNWRAP(co_await client.async_get("/v1/v2/deep"));
            REQUIRE(deep.result() == httplib::status::ok);
            REQUIRE(deep.as_string() == "deep");

            auto unprefixed = UNWRAP(co_await client.async_get("/users"));
            REQUIRE(unprefixed.result() == httplib::status::not_found);

            auto wrong_nesting = UNWRAP(co_await client.async_get("/v1/deep"));
            REQUIRE(wrong_nesting.result() == httplib::status::not_found);

            co_return;
        });
}

TEST_CASE("Router group: middleware order, scoping and registration-order independence", "[router][group]")
{
    auto events = std::make_shared<std::vector<std::string>>();

    run(
        [&](auto& server)
        {
            server.router().use(named_mw { "global", events });
            auto api = server.router().group("/api", named_mw { "outer", events });
            api.set_http_handler<httplib::method::get>(
                "/flat",
                [events](httplib::server::request&, httplib::server::response& resp)
                {
                    events->push_back("flat_handler");
                    resp.set_string_content("flat"sv, "text/plain"sv);
                },
                named_mw { "route", events });

            // 路由先注册、use() 后追加，请求期仍能看到该中间件。
            api.use(named_mw { "scope", events });

            auto v1 = api.group("/v1", named_mw { "nested", events });
            v1.set_http_handler<httplib::method::get>(
                "/deep",
                [events](httplib::server::request&, httplib::server::response& resp)
                {
                    events->push_back("deep_handler");
                    resp.set_string_content("deep"sv, "text/plain"sv);
                },
                named_mw { "deep_route", events });
            v1.use(named_mw { "deep_scope", events });

            server.router().set_http_handler<httplib::method::get>(
                "/root",
                [events](httplib::server::request&, httplib::server::response& resp)
                {
                    events->push_back("root_handler");
                    resp.set_string_content("root"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            events->clear();
            auto flat = UNWRAP(co_await client.async_get("/api/flat"));
            REQUIRE(flat.result() == httplib::status::ok);
            REQUIRE(flat.as_string() == "flat");
            REQUIRE(*events
                    == std::vector<std::string> { "global_before",
                                                  "outer_before",
                                                  "scope_before",
                                                  "route_before",
                                                  "flat_handler",
                                                  "route_after",
                                                  "outer_after",
                                                  "scope_after",
                                                  "global_after" });

            events->clear();
            auto deep = UNWRAP(co_await client.async_get("/api/v1/deep"));
            REQUIRE(deep.result() == httplib::status::ok);
            REQUIRE(deep.as_string() == "deep");
            REQUIRE(*events
                    == std::vector<std::string> { "global_before",
                                                  "outer_before",
                                                  "scope_before",
                                                  "nested_before",
                                                  "deep_scope_before",
                                                  "deep_route_before",
                                                  "deep_handler",
                                                  "deep_route_after",
                                                  "nested_after",
                                                  "deep_scope_after",
                                                  "outer_after",
                                                  "scope_after",
                                                  "global_after" });

            events->clear();
            auto root = UNWRAP(co_await client.async_get("/root"));
            REQUIRE(root.result() == httplib::status::ok);
            REQUIRE(root.as_string() == "root");
            REQUIRE(*events == std::vector<std::string> { "global_before", "root_handler", "global_after" });

            co_return;
        });
}

TEST_CASE("Router group: middleware short-circuits nested group without entering it", "[router][group]")
{
    auto events = std::make_shared<std::vector<std::string>>();

    run(
        [&](auto& server)
        {
            auto api = server.router().group("/api", short_circuit_mw { events });
            auto v1 = api.group("/v1", named_mw { "nested", events });
            v1.set_http_handler<httplib::method::get>(
                "/blocked",
                [events](httplib::server::request&, httplib::server::response& resp)
                {
                    events->push_back("handler");
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            events->clear();
            auto resp = UNWRAP(co_await client.async_get("/api/v1/blocked"));
            REQUIRE(resp.result() == httplib::status::forbidden);
            REQUIRE(resp.as_string() == "blocked");
            REQUIRE(*events == std::vector<std::string> { "short_before", "short_after" });
            co_return;
        });
}

TEST_CASE("Router group: after sees exception handler result and runs after throw", "[router][group]")
{
    auto events = std::make_shared<std::vector<std::string>>();

    run(
        [&](auto& server)
        {
            server.router().set_exception_handler(
                [](httplib::server::request&, httplib::server::response& resp, std::exception_ptr eptr)
                {
                    try
                    {
                        std::rethrow_exception(eptr);
                    }
                    catch (std::runtime_error const&)
                    {
                        resp.set_string_content("handled"sv, "text/plain"sv, httplib::status::bad_request);
                    }
                });
            auto api = server.router().group("/api", status_recording_mw { events });
            api.set_http_handler<httplib::method::get>("/boom",
                                                       [events](httplib::server::request&, httplib::server::response&)
                                                       {
                                                           events->push_back("handler");
                                                           throw std::runtime_error("boom");
                                                       });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            events->clear();
            auto resp = UNWRAP(co_await client.async_get("/api/boom"));
            REQUIRE(resp.result() == httplib::status::bad_request);
            REQUIRE(resp.as_string() == "handled");
            REQUIRE(*events == std::vector<std::string> { "group_before", "handler", "group_after_handled" });
            co_return;
        });
}

TEST_CASE("Router group: invalid prefixes are rejected and root hooks are router-only", "[router][group]")
{
    static_assert(has_root_hooks<httplib::server::router>);
    static_assert(!has_root_hooks<httplib::server::sub_router>);

    run(
        [](auto& server)
        {
            auto& root = server.router();
            REQUIRE_THROWS_AS(root.group("/api/*"), std::invalid_argument);
            REQUIRE_THROWS_AS(root.group("/api/*/v1"), std::invalid_argument);
            REQUIRE_THROWS_AS(root.group("api/*/"), std::invalid_argument);

            // "/" 归一为空前缀，但仍然是独立作用域。
            auto all = root.group("/");
            all.set_http_handler<httplib::method::get>("/ok",
                                                       [](httplib::server::request&, httplib::server::response& resp)
                                                       { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/ok"));
            REQUIRE(resp.result() == httplib::status::ok);
            REQUIRE(resp.as_string() == "ok");
            co_return;
        });
}

TEST_CASE("Router group: expired handle throws std::logic_error", "[router][group]")
{
    net::io_context ioc;
    std::optional<httplib::server::sub_router> saved;

    {
        httplib::server::http_server server(ioc.get_executor());
        auto api = server.router().group("/api");
        saved.emplace(api);
        api.set_http_handler<httplib::method::get>("/ok",
                                                   [](httplib::server::request&, httplib::server::response& resp)
                                                   { resp.set_string_content("ok"sv, "text/plain"sv); });
        REQUIRE(saved.has_value());
    }

    // 析构投递的 stop 协程持有 impl 的 shared_ptr；跑完 io_context 才会真正释放后端。
    ioc.run();

    REQUIRE_THROWS_AS(
        saved->set_http_handler<httplib::method::get>("/late",
                                                      [](httplib::server::request&, httplib::server::response&) {}),
        std::logic_error);
    REQUIRE_THROWS_AS(saved->set_lazy_http_handler<httplib::method::get>(
                          "/late",
                          [](httplib::server::request&, httplib::server::response&) {}),
                      std::logic_error);
    REQUIRE_THROWS_AS(saved->group("/nested"), std::logic_error);
    REQUIRE_THROWS_AS(saved->use(), std::logic_error);
}

TEST_CASE("Router group: websocket inherits prefix but not group middleware", "[router][group][websocket]")
{
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    auto calls = std::make_shared<std::atomic<int>>(0);

    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            httplib::server::http_server server(pool.get_executor());
            test_common::setup_logger(server);

            auto api = server.router().group("/api", counting_mw { calls });
            api.set_ws_handler(
                "/ws",
                [](httplib::server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; },
                [](httplib::server::websocket_conn::weak_ptr conn,
                   httplib::websocket_message msg) -> net::awaitable<void>
                {
                    if (auto locked = conn.lock())
                    {
                        locked->send(std::move(msg));
                    }
                    co_return;
                },
                [](httplib::server::websocket_conn::weak_ptr, boost::system::error_code) -> net::awaitable<void>
                { co_return; });

            server.listen("127.0.0.1", 0);
            auto ep = server.local_endpoint();
            server.run();

            std::vector<std::string> received;
            ws_done done;
            httplib::client::ws_client ws(pool.get_executor(), ep.address().to_string(), ep.port());
            ws.run(
                "/api/ws",
                [&](boost::system::error_code ec) -> net::awaitable<void>
                {
                    REQUIRE(!ec);
                    ws.send(httplib::websocket_message("hello", false));
                    co_return;
                },
                [&](httplib::websocket_message msg) -> net::awaitable<void>
                {
                    received.emplace_back(msg.data());
                    ws.close();
                    co_return;
                },
                [&](boost::system::error_code) -> net::awaitable<void>
                {
                    done.notify();
                    co_return;
                });

            done.future.wait();

            REQUIRE(received == std::vector<std::string> { "hello" });
            REQUIRE(calls->load() == 0);

            server.stop();
            co_return;
        },
        [&](std::exception_ptr e) { err = e; });

    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}
