#include "common.hpp"
#include "httplib/http/body.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <array>
#include <boost/json/serialize.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <string>
#include <vector>

namespace net = httplib::net;

namespace
{
    using test_common::run;

    std::string
    big_payload()
    {
        std::string data;
        data.reserve(2 * 1024 * 1024);
        for (int i = 0; i < 2 * 1024 * 1024; ++i)
        {
            data.push_back(static_cast<char>('a' + (i % 26)));
        }
        return data;
    }

} // namespace

TEST_CASE("server lazy: read_string", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/string",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    REQUIRE(!req.is_body_done());
                    auto data = co_await req.read_string();
                    resp.set_string_content(std::move(data), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/string", std::string_view("hello lazy"), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "hello lazy");
        });
}

TEST_CASE("server lazy: read_json", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/json",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    boost::json::value value;
                    try
                    {
                        value = co_await req.read_json();
                    }
                    catch (boost::system::system_error const& e)
                    {
                        resp.set_string_content(std::string("ERR:") + e.code().message(), "text/plain");
                        co_return;
                    }
                    spdlog::info("server json value kind={} is_obj={} dump={}",
                                 (int)value.kind(),
                                 value.is_object(),
                                 boost::json::serialize(value));
                    if (!value.is_object())
                    {
                        resp.set_string_content(std::string("NOT-OBJECT"), "text/plain");
                        co_return;
                    }
                    resp.set_json_content(value);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/json",
                                                          boost::json::value({
                                                              { "msg", "hi" }
            })));
            REQUIRE(resp.result() == httplib::http::status::ok);
            spdlog::info("client json ct={} body={}",
                         std::string(resp.base()[httplib::http::field::content_type]),
                         boost::json::serialize(resp.as_json()));
            REQUIRE(resp.as_json().at("msg").as_string() == "hi");
        });
}

TEST_CASE("server lazy: read_body default content-type dispatch", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/any",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    co_await req.read_body();
                    // content-type: application/json 触发 json 派发，body 类型为 json_body
                    REQUIRE_NOTHROW(req.as_json());
                    auto const& value = req.as_json();
                    resp.set_json_content(value);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/any",
                                                          boost::json::value({
                                                              { "a", 1 }
            })));
            REQUIRE(resp.result() == httplib::http::status::ok);
        });
}

TEST_CASE("server lazy: read_form_urlencoded", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/params",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto qp = co_await req.read_form_urlencoded();
                    resp.set_string_content(std::string(qp.at("key")), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::query::params params;
            params.add("key", "url-value");
            auto req = httplib::client::request(httplib::http::method::post, "/params");
            req.set_body(std::move(params));
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "url-value");
        });
}

TEST_CASE("server lazy: read_some_body streaming", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/raw",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    std::string received;
                    std::array<char, 64 * 1024> buf;
                    for (;;)
                    {
                        std::size_t n;
                        try
                        {
                            n = co_await req.read_some_body(net::buffer(buf));
                        }
                        catch (boost::system::system_error const& e)
                        {
                            resp.set_string_content(std::string("ERR:") + e.what(), "text/plain");
                            co_return;
                        }
                        if (n == 0)
                        {
                            break;
                        }
                        received.append(buf.data(), n);
                    }
                    REQUIRE(req.is_body_done());
                    resp.set_string_content(std::move(received), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto big = big_payload();
            auto resp = UNWRAP(co_await client.async_post("/raw", std::string_view(big), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == big);
        });
}

TEST_CASE("server lazy: body not consumed forces connection close", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/ignore",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    REQUIRE(!req.is_body_done());
                    resp.set_string_content(std::string("ok"), "text/plain");
                    co_return;
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/ignore",
                                                          std::string_view("a request body that is never consumed"),
                                                          "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            // 服务端已发 Connection: close，客户端下一请求应自动重连并成功
            auto resp2 = UNWRAP(co_await client.async_post("/ignore", std::string_view("second"), "text/plain"sv));
            REQUIRE(resp2.result() == httplib::http::status::ok);
        });
}

TEST_CASE("server lazy: re-registering the same route replaces the handler", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/both",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.is_body_done());
                    resp.set_string_content(std::string("first-handler"), "text/plain");
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/both",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto body = co_await req.read_string();
                    resp.set_string_content(std::string("second-handler:") + body, "text/plain");
                    co_return;
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/both", std::string_view("body"), "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            // 同一 (path, method) 只保留一个 handler：后注册的 lazy handler 覆盖先注册的 regular handler
            REQUIRE(resp.as_string() == "second-handler:body");
        });
}

TEST_CASE("server lazy: read_form_data with file upload", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/upload",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto fd = co_await req.read_form_data();
                    auto fld = fd.field_by_name("file");
                    if (!fld || fld->content.empty())
                    {
                        resp.set_string_content(std::string("missing"), "text/plain");
                        co_return;
                    }
                    resp.set_string_content(fld->content, "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::form_data form;
            form.boundary = "----TestFormBoundary";
            form.fields.push_back({ "file", "data.txt", "text/plain", "file-contents" });
            auto req = httplib::client::request(httplib::http::method::post, "/upload");
            req.set_body(std::move(form));
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "file-contents");
        });
}

TEST_CASE("server lazy: typed read with ec reports errors without throwing", "[server-lazy]")
{
    run(
        [](auto& server)
        {
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/ec-ok",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    boost::system::error_code ec;
                    auto data = co_await req.read_string(ec);
                    REQUIRE_FALSE(ec);
                    resp.set_string_content(std::move(data), "text/plain");
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/ec-fail",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    // 先把 body 流式读走，类型化物化必然失败（already_streamed）。
                    std::array<char, 64> buf;
                    boost::system::error_code raw_ec;
                    for (;;)
                    {
                        auto n = co_await req.read_some_body(net::buffer(buf), raw_ec);
                        if (raw_ec || n == 0)
                        {
                            break;
                        }
                    }
                    REQUIRE_FALSE(raw_ec);

                    boost::system::error_code ec;
                    auto data = co_await req.read_string(ec);
                    REQUIRE(ec == httplib::make_error_code(httplib::body_error::already_streamed));
                    REQUIRE(data.empty());

                    // read_body 同一种风格：ec 重载返回错误码，不抛异常。
                    boost::system::error_code body_ec;
                    co_await req.read_body(body_ec);
                    REQUIRE(body_ec == httplib::make_error_code(httplib::body_error::already_streamed));
                    resp.set_string_content(std::string("ec-set"), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto ok = UNWRAP(co_await client.async_post("/ec-ok", std::string_view("with ec"), "text/plain"sv));
            REQUIRE(ok.result() == httplib::http::status::ok);
            REQUIRE(ok.as_string() == "with ec");

            auto fail = UNWRAP(co_await client.async_post("/ec-fail", std::string_view("streamed"), "text/plain"sv));
            REQUIRE(fail.result() == httplib::http::status::ok);
            REQUIRE(fail.as_string() == "ec-set");
        });
}
