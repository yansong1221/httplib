#include "common.hpp"
#include "httplib/json.hpp"
#include "httplib/query.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace reflection_test
{
    struct page_query
    {
        int64_t page = 0;
        std::optional<int64_t> size;
        std::vector<std::string> tags;
        std::string secret = "keep";
    };
    HTTPLIB_DTO(page_query, (), (page, size, tags, secret))
    HTTPLIB_DTO_ALIAS(page_query, page, "p", httplib::dto::query)
    HTTPLIB_DTO_ALIAS(page_query, size, "psize", httplib::dto::query)
    HTTPLIB_DTO_COLUMN(page_query, secret, httplib::query::skip_read | httplib::query::skip_write)

    struct form_dto
    {
        std::string name;
        int64_t count = 0;
    };
    HTTPLIB_DTO(form_dto, (), (name, count))

    struct echo_dto
    {
        int64_t id = 0;
        std::string name;
        std::string hidden = "hidden-default";
        std::optional<int> score;
        std::string server_only = "server-default";
    };
    HTTPLIB_DTO(echo_dto, (), (id, name, hidden, score, server_only))
    HTTPLIB_DTO_ALIAS(echo_dto, id, "userId", httplib::dto::json)
    HTTPLIB_DTO_COLUMN(echo_dto, hidden, httplib::json::skip_read | httplib::json::skip_write)
    HTTPLIB_DTO_COLUMN(echo_dto, server_only, httplib::json::skip_read)
} // namespace reflection_test

using namespace reflection_test;

TEST_CASE("reflection: server request query DTO and client query constructor", "[reflection]")
{
    test_common::run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/query",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto q = req.query_as<page_query>();
                    resp.set_string_content(std::to_string(q.page) + ":"
                                                + (q.size ? std::to_string(*q.size) : std::string("-")) + ":"
                                                + std::to_string(q.tags.size()) + ":" + q.secret,
                                            "text/plain");
                });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/try-query",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto r = req.try_query_as<page_query>();
                    if (!r)
                    {
                        if (r.error() == httplib::make_error_code(httplib::error::not_found))
                        {
                            resp.set_string_content("not_found"sv, "text/plain");
                        }
                        else if (r.error() == httplib::make_error_code(httplib::error::invalid_value))
                        {
                            resp.set_string_content("invalid_value"sv, "text/plain");
                        }
                        else
                        {
                            resp.set_string_content("other"sv, "text/plain");
                        }
                        return;
                    }
                    resp.set_string_content("ok:" + std::to_string(r->page), "text/plain");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            page_query q;
            q.page = 3;
            q.size = 8;
            q.tags = { "a", "b" };
            q.secret = "ignored";
            auto resp = UNWRAP(
                co_await client.async_send_request(httplib::client::request(httplib::http::method::get, "/query", q)));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "3:8:2:keep");

            auto missing = UNWRAP(co_await client.async_get("/try-query?psize=2&tags=a"));
            REQUIRE(missing.as_string() == "not_found");
            auto invalid = UNWRAP(co_await client.async_get("/try-query?p=abc"));
            REQUIRE(invalid.as_string() == "invalid_value");
            auto valid = UNWRAP(co_await client.async_get("/try-query?p=4&tags=a"));
            REQUIRE(valid.as_string() == "ok:4");
        });
}

TEST_CASE("reflection: server request form-urlencoded DTO eager and lazy", "[reflection]")
{
    test_common::run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/form",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto f = req.as_form_urlencoded<form_dto>();
                    resp.set_string_content(f.name + ":" + std::to_string(f.count), "text/plain");
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/lazy-form",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto f = co_await req.read_form_urlencoded<form_dto>();
                    resp.set_string_content(f.name + ":" + std::to_string(f.count), "text/plain");
                    co_return;
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/lazy-form-ec",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    boost::system::error_code ec;
                    auto f = co_await req.read_form_urlencoded<form_dto>(ec);
                    if (ec)
                    {
                        if (ec == httplib::make_error_code(httplib::error::not_found))
                        {
                            resp.set_string_content("not_found"sv, "text/plain");
                        }
                        else
                        {
                            resp.set_string_content("error"sv, "text/plain");
                        }
                        co_return;
                    }
                    resp.set_string_content(f.name, "text/plain");
                    co_return;
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            form_dto f;
            f.name = "bob";
            f.count = 5;

            httplib::client::request eager_req(httplib::http::method::post, "/form");
            eager_req.set_form_urlencoded_body(f);
            auto eager_resp = UNWRAP(co_await client.async_send_request(eager_req));
            REQUIRE(eager_resp.as_string() == "bob:5");

            httplib::client::request lazy_req(httplib::http::method::post, "/lazy-form");
            lazy_req.set_form_urlencoded_body(f);
            auto lazy_resp = UNWRAP(co_await client.async_send_request(lazy_req));
            REQUIRE(lazy_resp.as_string() == "bob:5");

            httplib::client::request bad_req(httplib::http::method::post, "/lazy-form-ec");
            bad_req.set_body("count=5"sv, "application/x-www-form-urlencoded"sv);
            auto bad_resp = UNWRAP(co_await client.async_send_request(bad_req));
            REQUIRE(bad_resp.as_string() == "not_found");
        });
}

TEST_CASE("reflection: JSON DTO request/response eager and lazy", "[reflection]")
{
    test_common::run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/json-echo",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto dto = req.as_json<echo_dto>();
                    resp.set_json_content(dto, httplib::http::status::created);
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/json-lazy",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto dto = co_await req.read_json<echo_dto>();
                    resp.set_json_content(dto);
                    co_return;
                });
            server.router().template set_lazy_http_handler<httplib::http::method::post>(
                "/json-lazy-ec",
                [](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    boost::system::error_code ec;
                    auto dto = co_await req.read_json<echo_dto>(ec);
                    if (ec)
                    {
                        resp.set_string_content("error"sv, "text/plain");
                        co_return;
                    }
                    resp.set_string_content(dto.name, "text/plain");
                    co_return;
                });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/text",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("plain"sv, "text/plain"); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/bad-json",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content(R"({"userId":"oops","name":"x"})"sv, "application/json"); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/form-resp",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("name=bob&count=3"sv, "application/x-www-form-urlencoded"); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/form-resp-bad",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("name=bob&count=oops"sv, "application/x-www-form-urlencoded"); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            echo_dto input;
            input.id = 7;
            input.name = "alice";
            input.hidden = "secret";
            input.score = 9;
            input.server_only = "client-extra";

            httplib::client::request req(httplib::http::method::post, "/json-echo");
            req.set_json_body(input);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::created);
            auto raw = resp.as_json();
            REQUIRE(raw.at("userId").as_int64() == 7);
            REQUIRE(raw.as_object().find("hidden") == raw.as_object().end());
            REQUIRE(raw.at("server_only") == "server-default");

            auto out = resp.template as_json<echo_dto>();
            REQUIRE(out.id == 7);
            REQUIRE(out.name == "alice");
            REQUIRE(out.hidden == "hidden-default");
            REQUIRE(out.score == 9);
            REQUIRE(out.server_only == "server-default");

            auto ok = resp.template try_as_json<echo_dto>();
            REQUIRE(ok.has_value());
            REQUIRE(ok->name == "alice");

            auto text_resp = UNWRAP(co_await client.async_get("/text"));
            try
            {
                (void)text_resp.template try_as_json<echo_dto>();
                FAIL("expected body_error::type_mismatch");
            }
            catch (boost::system::system_error const& e)
            {
                REQUIRE(e.code() == httplib::make_error_code(httplib::body_error::type_mismatch));
            }

            auto bad_resp = UNWRAP(co_await client.async_get("/bad-json"));
            auto bad = bad_resp.template try_as_json<echo_dto>();
            REQUIRE_FALSE(bad.has_value());
            REQUIRE(bad.error());

            httplib::client::request lazy_req(httplib::http::method::post, "/json-lazy");
            lazy_req.set_json_body(input);
            auto lazy_resp = UNWRAP(co_await client.async_send_request(lazy_req,
                                                                     httplib::client::http_client::body_mode::lazy));
            auto lazy_out = co_await lazy_resp.template read_json<echo_dto>();
            REQUIRE(lazy_out.id == 7);
            REQUIRE(lazy_out.name == "alice");
            REQUIRE(lazy_out.hidden == "hidden-default");

            httplib::client::request lazy_ec_req(httplib::http::method::post, "/json-lazy-ec");
            lazy_ec_req.set_body(std::string_view(R"({"userId":"oops","name":"x"})"), "application/json"sv);
            auto lazy_ec_resp = UNWRAP(co_await client.async_send_request(lazy_ec_req));
            REQUIRE(lazy_ec_resp.as_string() == "error");

            auto form_resp = UNWRAP(co_await client.async_get("/form-resp"));
            auto form = form_resp.template as_form_urlencoded<form_dto>();
            REQUIRE(form.name == "bob");
            REQUIRE(form.count == 3);
            auto form_try = form_resp.template try_as_form_urlencoded<form_dto>();
            REQUIRE(form_try.has_value());
            REQUIRE(form_try->count == 3);

            auto form_bad = UNWRAP(co_await client.async_get("/form-resp-bad"));
            auto form_bad_try = form_bad.template try_as_form_urlencoded<form_dto>();
            REQUIRE_FALSE(form_bad_try.has_value());
            REQUIRE(form_bad_try.error() == httplib::make_error_code(httplib::error::invalid_value));

            httplib::client::request form_lazy_req(httplib::http::method::get, "/form-resp");
            auto form_lazy_resp = UNWRAP(co_await client.async_send_request(
                form_lazy_req, httplib::client::http_client::body_mode::lazy));
            auto lazy_form = co_await form_lazy_resp.template read_form_urlencoded<form_dto>();
            REQUIRE(lazy_form.name == "bob");
            REQUIRE(lazy_form.count == 3);
        });
}
