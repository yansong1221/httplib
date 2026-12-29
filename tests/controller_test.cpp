#include "common.hpp"
#include "httplib/server/controller.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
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

    struct test_controller
    {
        std::shared_ptr<std::vector<std::string>> events;
        std::string prefix = "ctrl:";

        void
        list(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("list");
            resp.set_string_content(prefix + "list", "text/plain"sv);
        }

        net::awaitable<void>
        get(httplib::server::request& req, httplib::server::response& resp)
        {
            events->push_back("get");
            resp.set_string_content(std::string(req.path_param("id")), "text/plain"sv);
            co_return;
        }

        void
        create(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("create");
            resp.set_string_content(prefix + "created", "text/plain"sv, httplib::http::status::created);
        }

        void
        replace(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("replace");
            resp.set_string_content(prefix + "replaced", "text/plain"sv);
        }

        void
        modify(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("modify");
            resp.set_string_content(prefix + "modified", "text/plain"sv);
        }

        void
        remove(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("remove");
            resp.set_string_content(prefix + "removed", "text/plain"sv);
        }

        void
        head_handler(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("head");
            resp.result(httplib::http::status::ok);
            resp.set("X-Controller-Head", "yes");
        }

        void
        options_handler(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("options");
            resp.result(httplib::http::status::ok);
            resp.set("Allow", "GET, POST, DELETE");
        }

        void
        lazy(httplib::server::request&, httplib::server::response& resp)
        {
            events->push_back("lazy");
            resp.set_string_content(prefix + "lazy", "text/plain"sv);
        }

        void
        const_handler(httplib::server::request&, httplib::server::response& resp) const
        {
            resp.set_string_content("const"sv, "text/plain"sv);
        }
    };
} // namespace

static_assert(std::is_constructible_v<httplib::server::controller<test_controller>,
                                      httplib::server::sub_router,
                                      test_controller&>);
static_assert(!std::is_constructible_v<httplib::server::controller<test_controller>,
                                       httplib::server::sub_router,
                                       test_controller&&>);

TEST_CASE("Controller: member handlers inherit group prefix, middleware and route aspects", "[router][controller]")
{
    auto events = std::make_shared<std::vector<std::string>>();
    test_controller instance { events };

    run(
        [&](auto& server)
        {
            auto group = server.router().group("/api", named_mw { "group", events });
            httplib::server::controller<test_controller> routes(group, instance);

            // 控制器级中间件由 use() 注册，同样作用于之后（以及已经注册）的控制器路由。
            routes.use(named_mw { "controller", events });
            routes.get("/items/:id", &test_controller::get, named_mw { "route", events });
            routes.post("/items", &test_controller::create);
            routes.put("/items/:id", &test_controller::replace);
            routes.patch("/items/:id", &test_controller::modify);
            routes.del("/items/:id", &test_controller::remove);
            routes.head("/items", &test_controller::head_handler);
            routes.options("/items", &test_controller::options_handler);
            routes.set_lazy_http_handler<httplib::http::method::post>("/lazy", &test_controller::lazy);
            routes.get("/const", &test_controller::const_handler);

            // 通过 router() 访问底层作用域时同样继承组前缀。
            routes.router().set_http_handler<httplib::http::method::get>(
                "/raw",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("raw"sv, "text/plain"sv); });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            events->clear();
            auto get = UNWRAP(co_await client.async_get("/api/items/42"));
            REQUIRE(get.result() == httplib::http::status::ok);
            REQUIRE(get.as_string() == "42");
            REQUIRE(*events
                    == std::vector<std::string> { "group_before",
                                                  "controller_before",
                                                  "route_before",
                                                  "get",
                                                  "route_after",
                                                  "group_after",
                                                  "controller_after" });

            auto post = UNWRAP(co_await client.async_post("/api/items", "body"sv, "text/plain"sv));
            REQUIRE(post.result() == httplib::http::status::created);
            REQUIRE(post.as_string() == "ctrl:created");

            auto put = UNWRAP(co_await client.async_put("/api/items/7", "body"sv, "text/plain"sv));
            REQUIRE(put.result() == httplib::http::status::ok);
            REQUIRE(put.as_string() == "ctrl:replaced");

            auto patch = UNWRAP(co_await client.async_patch("/api/items/7", "body"sv, "text/plain"sv));
            REQUIRE(patch.result() == httplib::http::status::ok);
            REQUIRE(patch.as_string() == "ctrl:modified");

            auto del = UNWRAP(co_await client.async_del("/api/items/7"));
            REQUIRE(del.result() == httplib::http::status::ok);
            REQUIRE(del.as_string() == "ctrl:removed");

            auto head = UNWRAP(co_await client.async_head("/api/items"));
            REQUIRE(head.result() == httplib::http::status::ok);
            REQUIRE(head["X-Controller-Head"] == "yes");

            auto options = UNWRAP(co_await client.async_options("/api/items"));
            REQUIRE(options.result() == httplib::http::status::ok);
            REQUIRE(options["Allow"] == "GET, POST, DELETE");

            auto lazy = UNWRAP(co_await client.async_post("/api/lazy", "body"sv, "text/plain"sv));
            REQUIRE(lazy.result() == httplib::http::status::ok);
            REQUIRE(lazy.as_string() == "ctrl:lazy");

            auto const_resp = UNWRAP(co_await client.async_get("/api/const"));
            REQUIRE(const_resp.result() == httplib::http::status::ok);
            REQUIRE(const_resp.as_string() == "const");

            auto raw = UNWRAP(co_await client.async_get("/api/raw"));
            REQUIRE(raw.result() == httplib::http::status::ok);
            REQUIRE(raw.as_string() == "raw");

            auto unprefixed = UNWRAP(co_await client.async_get("/items/42"));
            REQUIRE(unprefixed.result() == httplib::http::status::not_found);

            co_return;
        });
}

TEST_CASE("Controller: can bind root router and is copyable", "[router][controller]")
{
    auto events = std::make_shared<std::vector<std::string>>();
    test_controller instance { events, "root:" };

    run(
        [&](auto& server)
        {
            httplib::server::controller<test_controller> routes(server.router(), instance);
            routes.use(named_mw { "global", events });
            routes.get("/ping", &test_controller::const_handler);

            auto copy = routes;
            copy.get("/list", &test_controller::list);
        },
        [&](auto& client) -> net::awaitable<void>
        {
            events->clear();
            auto ping = UNWRAP(co_await client.async_get("/ping"));
            REQUIRE(ping.result() == httplib::http::status::ok);
            REQUIRE(ping.as_string() == "const");

            events->clear();
            auto list = UNWRAP(co_await client.async_get("/list"));
            REQUIRE(list.result() == httplib::http::status::ok);
            REQUIRE(list.as_string() == "root:list");
            REQUIRE(*events == std::vector<std::string> { "global_before", "list", "global_after" });

            co_return;
        });
}

TEST_CASE("Controller: expired scope throws std::logic_error", "[router][controller]")
{
    net::io_context ioc;
    std::optional<httplib::server::controller<test_controller>> saved;
    auto events = std::make_shared<std::vector<std::string>>();
    test_controller instance { events };

    {
        httplib::server::http_server server(ioc.get_executor());
        auto group = server.router().group("/api");
        saved.emplace(group, instance);
        saved->get("/ok", &test_controller::list);
    }

    // 析构投递的 stop 协程持有 impl 的 shared_ptr；跑完 io_context 才会释放后端。
    ioc.run();

    REQUIRE_THROWS_AS(saved->get("/late", &test_controller::list), std::logic_error);
    REQUIRE_THROWS_AS(saved->use(), std::logic_error);
}
