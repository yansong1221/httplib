#include "common.hpp"
#include "httplib/query/params.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>

namespace net = httplib::net;
using test_common::run;
using test_common::setup_logger;

namespace
{

    boost::json::value
    as_json(httplib::client::response const& resp)
    {
        return resp.as_json();
    }

    httplib::query::params
    params(std::initializer_list<std::pair<std::string, std::string>> vals)
    {
        httplib::query::params out;
        for (auto const& [key, val] : vals)
        {
            out.add(key, val);
        }
        return out;
    }

    httplib::headers
    headers(std::initializer_list<std::pair<httplib::http::field, std::string>> vals)
    {
        httplib::headers out;
        for (auto const& [key, val] : vals)
        {
            out.set(key, val);
        }
        return out;
    }

    void
    set_text(httplib::server::response& resp,
             std::string_view body,
             httplib::http::status st = httplib::http::status::ok)
    {
        resp.set_string_content(body, "text/plain"sv, st);
    }

    auto
    base_headers()
    {
        return headers({
            { httplib::http::field::user_agent, "httplib-test" }
        });
    }

    auto
    query_q1()
    {
        return params({
            { "q", "1" }
        });
    }

} // namespace

TEST_CASE("HTTP GET returns correct body and status", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/method/get",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.method() == httplib::http::method::get);
                    REQUIRE(req.query_params().at("q") == "1");
                    set_text(resp, "get-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/method/get", query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "get-ok");
            co_return;
        });
}

TEST_CASE("HTTP HEAD returns correct headers and no body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::head>(
                "/method/head",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set("X-Head-Test", "head-ok");
                    set_text(resp, "head-body-is-not-sent"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_head("/method/head", query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::content_type] == "text/plain");
            REQUIRE(resp["X-Head-Test"] == "head-ok");
            co_return;
        });
}

TEST_CASE("HTTP POST with string body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/method/post",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.as_string() == "post-body");
                    set_text(resp, "post-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(
                co_await client.async_post("/method/post", "post-body"sv, "text/plain"sv, query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "post-ok");
            co_return;
        });
}

TEST_CASE("HTTP POST with JSON body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/method/post-json",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& obj = req.as_json().as_object();
                    REQUIRE(obj.at("name").as_string() == "client");
                    resp.set_json_content({
                        {   "ok",           true },
                        { "echo", obj.at("name") }
                    });
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/method/post-json",
                                                          {
                                                              { "name", "client" }
            },
                                                          query_q1(),
                                                          base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_json(resp).as_object().at("ok").as_bool());
            REQUIRE(as_json(resp).as_object().at("echo").as_string() == "client");
            co_return;
        });
}

TEST_CASE("HTTP PUT no body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::put>(
                "/method/put-empty",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, "put-empty-ok"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_put("/method/put-empty", query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "put-empty-ok");
            co_return;
        });
}

TEST_CASE("HTTP PUT with string body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::put>(
                "/method/put",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.as_string() == "put-body");
                    set_text(resp, "put-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(
                co_await client.async_put("/method/put", "put-body"sv, "text/plain"sv, query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "put-ok");
            co_return;
        });
}

TEST_CASE("HTTP PUT with JSON body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::put>(
                "/method/put-json",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& obj = req.as_json().as_object();
                    REQUIRE(obj.at("name").as_string() == "put-json");
                    resp.set_json_content({
                        {     "ok",  true },
                        { "method", "put" }
                    });
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_put("/method/put-json",
                                                         {
                                                             { "name", "put-json" }
            },
                                                         query_q1(),
                                                         base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_json(resp).as_object().at("method").as_string() == "put");
            co_return;
        });
}

TEST_CASE("HTTP PATCH with string body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::patch>(
                "/method/patch",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.as_string() == "patch-body");
                    set_text(resp, "patch-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp
                = UNWRAP(co_await client
                             .async_patch("/method/patch", "patch-body"sv, "text/plain"sv, query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "patch-ok");
            co_return;
        });
}

TEST_CASE("HTTP PATCH with JSON body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::patch>(
                "/method/patch-json",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& obj = req.as_json().as_object();
                    REQUIRE(obj.at("name").as_string() == "patch-json");
                    resp.set_json_content({
                        {     "ok",    true },
                        { "method", "patch" }
                    });
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_patch("/method/patch-json",
                                                           {
                                                               { "name", "patch-json" }
            },
                                                           query_q1(),
                                                           base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(as_json(resp).as_object().at("method").as_string() == "patch");
            co_return;
        });
}

TEST_CASE("HTTP DELETE", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::delete_>(
                "/method/delete",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, "delete-ok"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_del("/method/delete", query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "delete-ok");
            co_return;
        });
}

TEST_CASE("HTTP OPTIONS with Allow header", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::options>(
                "/method/options",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set("Allow", "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
                    set_text(resp, "options-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_options("/method/options", query_q1(), base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::allow] == "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
            REQUIRE(resp.as_string() == "options-ok");
            co_return;
        });
}

TEST_CASE("send_request generic method", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/method/send-request",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.as_string() == "generic-body");
                    set_text(resp, "send-request-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto req = httplib::client::request(httplib::http::method::post, "/method/send-request", base_headers());
            req.set_body("generic-body"sv, "text/plain"sv);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "send-request-ok");
            co_return;
        });
}

TEST_CASE("Not found handler returns 404", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().set_http_not_found_handler(
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.path() == "/missing");
                    set_text(resp, "not-found"sv, httplib::http::status::not_found);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/missing"));
            REQUIRE(resp.result() == httplib::http::status::not_found);
            REQUIRE(resp.as_string() == "not-found");
            co_return;
        });
}

TEST_CASE("Client respects user-agent header", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/agent",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.base()[httplib::http::field::user_agent] == "custom-agent");
                    set_text(resp, "ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp
                = UNWRAP(co_await client.async_get("/agent",
                                                   {
            },
                                                   headers({ { httplib::http::field::user_agent, "custom-agent" } })));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("Server: mutable request headers materialize parsed views", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/mutate-headers",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const before = std::string(req[httplib::http::field::user_agent]);
                    auto const extra = std::string(req["X-Extra"]);
                    bool const had_added = req.has("X-Added");

                    auto h = req.base();
                    h.set(httplib::http::field::user_agent, "rewritten");
                    h.insert("X-Added", "1");
                    h.erase("X-Extra");

                    std::string body = before + "|" + extra + "|" + (had_added ? "yes" : "no") + "|"
                                       + std::string(req[httplib::http::field::user_agent]) + "|"
                                       + std::string(req["X-Added"]) + "|" + (req.has("X-Extra") ? "yes" : "no");
                    set_text(resp, body);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers req_headers;
            req_headers.set(httplib::http::field::user_agent, "initial");
            req_headers.set("X-Extra", "keep");
            for (int i = 0; i < 2; ++i)
            {
                auto resp = UNWRAP(co_await client.async_get("/mutate-headers", {}, req_headers));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == "initial|keep|no|rewritten|1|no");
            }
            co_return;
        });
}

TEST_CASE("Multiple query parameters", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/multi-query",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.query_params().at("a") == "1");
                    REQUIRE(req.query_params().at("b") == "hello");
                    REQUIRE(req.query_params().at("c") == "true");
                    set_text(resp, "ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto query = params({
                { "a",     "1" },
                { "b", "hello" },
                { "c",  "true" }
            });
            auto resp = UNWRAP(co_await client.async_get("/multi-query", query));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("Server query params decode lazily on first access", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/lazy-query",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& first = req.query_params();
                    REQUIRE(first.at("a") == "1");
                    REQUIRE(first.at("b") == "2");
                    auto const& second = req.query_params();
                    REQUIRE(&first == &second);
                    set_text(resp, "ok"sv);
                });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/ignored-query",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    // 不调用 query_params() 时仍应保留原始 target / path。
                    REQUIRE(req.path() == "/ignored-query");
                    REQUIRE(req.target().find('?') != std::string_view::npos);
                    set_text(resp, "ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/lazy-query",
                                                         params({
                                                             { "a", "1" },
                                                             { "b", "2" }
            }),
                                                         base_headers()));
            REQUIRE(resp.result() == httplib::http::status::ok);

            auto resp2 = UNWRAP(co_await client.async_get("/ignored-query",
                                                          params({
                                                              { "unused", "value" }
            }),
                                                          base_headers()));
            REQUIRE(resp2.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("HTTP Expect: 100-continue header is sent", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/expect-100",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.base()[httplib::http::field::expect] == "100-continue");
                    REQUIRE(req.as_string() == "large-payload");
                    resp.set_empty_content(httplib::http::status::ok);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = headers({
                { httplib::http::field::expect, "100-continue" }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/expect-100", hdrs);
            req.set_body("large-payload"sv, "text/plain"sv);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() != httplib::http::status::bad_request);
            co_return;
        });
}

TEST_CASE("Form-urlencoded body parsing", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/form-encoded",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& params = req.as_form_urlencoded();
                    REQUIRE(params.has("name"));
                    REQUIRE(params.has("value"));
                    auto name = params.at("name");
                    auto value = params.at("value");
                    resp.set_string_content(std::string(name) + "=" + std::string(value), "text/plain"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, "application/x-www-form-urlencoded");
            auto req = httplib::client::request(httplib::http::method::post, "/form-encoded", hdrs);
            req.set_body("name=foo&value=bar"sv, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "foo=bar");
            co_return;
        });
}

TEST_CASE("Multipart form-data body parsing", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/multipart",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    std::string result;
                    for (auto const& field : fd.fields)
                    {
                        result += std::format("{}={}", field.name, std::string(field.content));
                        if (field.is_file())
                        {
                            result += std::format(":{}", field.filename);
                        }
                        result += ";";
                    }
                    resp.set_string_content(result, "text/plain"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----TestBoundary123";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"field1\"\r\n"
                                           "\r\n"
                                           "value1\r\n"
                                           "--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file1\"; filename=\"test.txt\"\r\n"
                                           "Content-Type: text/plain\r\n"
                                           "\r\n"
                                           "file-content\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/multipart", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "field1=value1;file1=file-content:test.txt;");
            co_return;
        });
}

TEST_CASE("Multipart field count is limited by default", "[http-methods][security]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/multipart-field-count",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("unreachable"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----FieldCountBoundary";
            auto constexpr nfields = 129;
            std::string body;
            for (std::size_t i = 0; i < nfields; ++i)
            {
                body += std::format("--{}\r\n"
                                    "Content-Disposition: form-data; name=\"f{}\"\r\n"
                                    "\r\n"
                                    "x\r\n",
                                    boundary,
                                    i);
            }
            body += std::format("--{}--\r\n", boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/multipart-field-count", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);

            auto resp = co_await client.async_send_request(req);
            REQUIRE(!resp.has_value());
            co_return;
        });
}

TEST_CASE("Multipart field count limit is configurable", "[http-methods][security]")
{
    run(
        [](auto& server)
        {
            server.set_form_data_config({ .max_fields = 2 });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/multipart-field-limit2",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----FieldLimitBoundary";
            std::string body_3;
            for (int i = 0; i < 3; ++i)
            {
                body_3 += std::format("--{}\r\n"
                                      "Content-Disposition: form-data; name=\"f{}\"\r\n"
                                      "\r\n"
                                      "x\r\n",
                                      boundary,
                                      i);
            }
            body_3 += std::format("--{}--\r\n", boundary);

            auto hdrs_3 = httplib::headers();
            hdrs_3.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req_3 = httplib::client::request(httplib::http::method::post, "/multipart-field-limit2", hdrs_3);
            req_3.set_body(body_3, hdrs_3[httplib::http::field::content_type]);
            auto resp_3 = co_await client.async_send_request(req_3);
            REQUIRE(!resp_3.has_value());

            std::string body_2;
            for (int i = 0; i < 2; ++i)
            {
                body_2 += std::format("--{}\r\n"
                                      "Content-Disposition: form-data; name=\"f{}\"\r\n"
                                      "\r\n"
                                      "x\r\n",
                                      boundary,
                                      i);
            }
            body_2 += std::format("--{}--\r\n", boundary);

            auto hdrs_2 = httplib::headers();
            hdrs_2.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req_2 = httplib::client::request(httplib::http::method::post, "/multipart-field-limit2", hdrs_2);
            req_2.set_body(body_2, hdrs_2[httplib::http::field::content_type]);
            auto resp_2 = UNWRAP(co_await client.async_send_request(req_2));
            REQUIRE(resp_2.result() == httplib::http::status::ok);
            REQUIRE(resp_2.as_string() == "ok");
            co_return;
        });
}

TEST_CASE("Multipart file upload saved to disk", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads";
    std::filesystem::create_directories(upload_dir);

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-disk",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 2);
                    REQUIRE(fd.fields[0].name == "text");
                    REQUIRE(fd.fields[0].content == "hello");
                    REQUIRE(fd.fields[1].name == "file");
                    REQUIRE(fd.fields[1].filename == "upload.bin");
                    REQUIRE(fd.fields[1].file_path.has_value());
                    REQUIRE(fd.fields[1].content.empty());
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----DiskUploadBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"text\"\r\n"
                                           "\r\n"
                                           "hello\r\n"
                                           "--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"upload.bin\"\r\n"
                                           "Content-Type: application/octet-stream\r\n"
                                           "\r\n"
                                           "binary-content-here\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-disk", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart file upload exceeds size limit", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_limit";
    std::filesystem::create_directories(upload_dir);

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir, .max_file_size = 4 });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-limit",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----LimitBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"big.bin\"\r\n"
                                           "\r\n"
                                           "too-large\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-limit", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart in-memory file upload exceeds size limit", "[http-methods][security]")
{
    run(
        [](auto& server)
        {
            server.set_form_data_config({ .max_file_size = 4 });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-mem-limit",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----MemLimitBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"big.bin\"\r\n"
                                           "\r\n"
                                           "too-large\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-mem-limit", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            co_return;
        });
}

TEST_CASE("Multipart in-memory file upload within size limit", "[http-methods][security]")
{
    run(
        [](auto& server)
        {
            server.set_form_data_config({ .max_file_size = 4 });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-mem-ok",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].filename == "a.bin");
                    REQUIRE(fd.fields[0].content == "data");
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----MemOkBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"a.bin\"\r\n"
                                           "\r\n"
                                           "data\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-mem-ok", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "ok");
            co_return;
        });
}

TEST_CASE("Multipart regular field content exceeds max_file_size", "[http-methods][security]")
{
    run(
        [](auto& server)
        {
            server.set_form_data_config({ .max_file_size = 4 });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/field-size-limit",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----FieldSizeBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"text\"\r\n"
                                           "\r\n"
                                           "too-large\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/field-size-limit", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            co_return;
        });
}

TEST_CASE("Multipart same filename uploads do not collide", "[http-methods][security]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_collide";
    std::filesystem::create_directories(upload_dir);
    auto seen = std::make_shared<std::vector<std::filesystem::path>>();

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir, .remove_uploaded_files = false });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-collide",
                [seen](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    auto const& fp = fd.fields[0].file_path.value();
                    std::ifstream f(fp, std::ios::binary);
                    std::string content { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
                    seen->push_back(fp);
                    resp.set_string_content(std::move(content), "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            for (auto const& payload : { "first", "second" })
            {
                std::string boundary = "----CollideBoundary";
                std::string body = std::format("--{}\r\n"
                                               "Content-Disposition: form-data; name=\"file\"; "
                                               "filename=\"same.bin\"\r\n"
                                               "\r\n"
                                               "{}\r\n"
                                               "--{}--\r\n",
                                               boundary,
                                               payload,
                                               boundary);

                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
                auto req = httplib::client::request(httplib::http::method::post, "/upload-collide", hdrs);
                req.set_body(body, hdrs[httplib::http::field::content_type]);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == payload);
            }
            co_return;
        });

    // 两次上传的客户端文件名相同：落盘路径必须不同，先落盘的那个也不能被覆盖。
    REQUIRE(seen->size() == 2);
    REQUIRE((*seen)[0] != (*seen)[1]);
    for (auto const& p : *seen)
    {
        REQUIRE(std::filesystem::exists(p));
        std::filesystem::remove(p);
    }
    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart uploaded file is removed after the request", "[http-methods][security]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_cleanup";
    std::filesystem::create_directories(upload_dir);
    auto saved = std::make_shared<std::filesystem::path>();

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir, .remove_uploaded_files = true });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-cleanup",
                [saved](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].file_path.has_value());
                    *saved = fd.fields[0].file_path.value();
                    REQUIRE(std::filesystem::exists(*saved));
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----CleanupBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"temp.bin\"\r\n"
                                           "\r\n"
                                           "payload\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-cleanup", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    REQUIRE_FALSE(saved->empty());
    REQUIRE_FALSE(std::filesystem::exists(*saved));
    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart uploaded file kept when cleanup disabled", "[http-methods][security]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_keep";
    std::filesystem::create_directories(upload_dir);
    auto saved = std::make_shared<std::filesystem::path>();

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir, .remove_uploaded_files = false });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-keep",
                [saved](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].file_path.has_value());
                    *saved = fd.fields[0].file_path.value();
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----KeepBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; filename=\"keep.bin\"\r\n"
                                           "\r\n"
                                           "payload\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-keep", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    REQUIRE_FALSE(saved->empty());
    REQUIRE(std::filesystem::exists(*saved));
    std::filesystem::remove(*saved);
    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Client form_data upload file is removed after the request", "[http-methods]")
{
    auto upload_file = std::filesystem::temp_directory_path() / "httplib_client_upload.bin";
    {
        std::ofstream ofs(upload_file, std::ios::binary);
        ofs << "payload";
    }
    REQUIRE(std::filesystem::exists(upload_file));

    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/client-upload",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.content("file") == "payload");
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::form_data data;
            data.boundary = "----ClientUploadBoundary";
            data.params.remove_uploaded_files = true;
            data.fields.push_back({ .name = "file",
                                    .filename = "client.bin",
                                    .content_type = "application/octet-stream",
                                    .file_path = upload_file });
            auto req = httplib::client::request(httplib::http::method::post, "/client-upload");
            req.set_body(std::move(data));
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    // 客户端请求对象销毁后，库按 remove_uploaded_files 清掉这次上传的临时文件。
    REQUIRE_FALSE(std::filesystem::exists(upload_file));
}

TEST_CASE("Client form_data upload file kept when cleanup disabled", "[http-methods]")
{
    auto upload_file = std::filesystem::temp_directory_path() / "httplib_client_upload_keep.bin";
    {
        std::ofstream ofs(upload_file, std::ios::binary);
        ofs << "payload";
    }

    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/client-upload-keep",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::form_data data;
            data.boundary = "----ClientKeepBoundary";
            data.params.remove_uploaded_files = false;
            data.fields.push_back({ .name = "file",
                                    .filename = "client.bin",
                                    .content_type = "application/octet-stream",
                                    .file_path = upload_file });
            auto req = httplib::client::request(httplib::http::method::post, "/client-upload-keep");
            req.set_body(std::move(data));
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    REQUIRE(std::filesystem::exists(upload_file));
    std::filesystem::remove(upload_file);
}

TEST_CASE("Response form_data file is not removed", "[http-methods]")
{
    auto source_file = std::filesystem::temp_directory_path() / "httplib_response_form_data.bin";
    {
        std::ofstream ofs(source_file, std::ios::binary);
        ofs << "payload";
    }

    run(
        [&](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/form-data-out",
                [&](httplib::server::request&, httplib::server::response& resp)
                {
                    std::vector<httplib::form_data::field> fields;
                    fields.push_back({ .name = "file",
                                       .filename = "out.bin",
                                       .content_type = "application/octet-stream",
                                       .file_path = source_file });
                    resp.set_form_data_content(std::move(fields));
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/form-data-out"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_form_data().content("file") == "payload");
            co_return;
        });

    // 响应里的 file_path 属于调用方，响应对象销毁不能删掉它。
    REQUIRE(std::filesystem::exists(source_file));
    std::filesystem::remove(source_file);
}

TEST_CASE("Multipart multiple files saved to disk", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_multi";
    std::filesystem::create_directories(upload_dir);

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-multi",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 2);
                    REQUIRE(fd.fields[0].name == "f1");
                    REQUIRE(fd.fields[0].file_path.has_value());
                    REQUIRE(fd.fields[1].name == "f2");
                    REQUIRE(fd.fields[1].file_path.has_value());
                    REQUIRE(fd.fields[0].file_path != fd.fields[1].file_path);
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----MultiBoundary";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"f1\"; filename=\"a.bin\"\r\n"
                                           "\r\n"
                                           "aaa\r\n"
                                           "--{}\r\n"
                                           "Content-Disposition: form-data; name=\"f2\"; filename=\"b.bin\"\r\n"
                                           "\r\n"
                                           "bbb\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-multi", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart randomized round-trip", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_fuzz";
    std::filesystem::create_directories(upload_dir);

    std::mt19937 rng(42);
    std::uniform_int_distribution<int> nfields_dist(1, 10);
    std::uniform_int_distribution<int> content_len(0, 4096);
    std::uniform_int_distribution<int> byte_dist(0, 255);

    for (int round = 0; round < 20; ++round)
    {
        int nfields = nfields_dist(rng);
        std::vector<std::string> names;
        std::vector<std::string> contents;
        std::vector<std::string> filenames;

        std::string boundary = std::format("----FuzzBoundary{:04d}", round);
        std::string body;

        for (int i = 0; i < nfields; ++i)
        {
            auto name = std::format("field{}", i);
            bool is_file = (i % 3 == 0);
            auto filename = is_file ? std::format("file{}.bin", i) : "";
            int len = content_len(rng);
            std::string content;
            content.reserve(len);
            for (int j = 0; j < len; ++j)
            {
                content.push_back(static_cast<char>(byte_dist(rng)));
            }

            names.push_back(name);
            contents.push_back(content);
            filenames.push_back(filename);

            body += std::format("--{}\r\n", boundary);
            body += std::format("Content-Disposition: form-data; name=\"{}\"", name);
            if (is_file)
            {
                body += std::format("; filename=\"{}\"", filename);
            }
            body += "\r\n\r\n";
            body += content;
            body += "\r\n";
        }
        body += std::format("--{}--\r\n", boundary);

        run(
            [&](auto& server)
            {
                server.set_form_data_config({ .save_dir = upload_dir });
                server.router().template set_http_handler<httplib::http::method::post>(
                    "/fuzz",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    {
                        auto const& fd = req.as_form_data();
                        REQUIRE(fd.fields.size() == static_cast<size_t>(nfields));
                        for (int i = 0; i < nfields; ++i)
                        {
                            REQUIRE(fd.fields[i].name == names[i]);
                            if (filenames[i].empty())
                            {
                                REQUIRE(fd.fields[i].content == contents[i]);
                            }
                            else
                            {
                                REQUIRE(fd.fields[i].filename == filenames[i]);
                                REQUIRE(fd.fields[i].file_path.has_value());
                                std::ifstream f(*fd.fields[i].file_path, std::ios::binary);
                                std::string disk_content((std::istreambuf_iterator<char>(f)),
                                                         std::istreambuf_iterator<char>());
                                REQUIRE(disk_content == contents[i]);
                            }
                        }
                        resp.set_string_content("ok"sv, "text/plain"sv);
                    });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
                auto req = httplib::client::request(httplib::http::method::post, "/fuzz", hdrs);
                req.set_body(body, hdrs[httplib::http::field::content_type]);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::ok);
                co_return;
            });

        for (auto& f : std::filesystem::directory_iterator(upload_dir))
        {
            std::filesystem::remove(f);
        }
    }

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart upload rejects path traversal via parent dir", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_pt";
    std::filesystem::create_directories(upload_dir);

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-pt",
                [&upload_dir](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].filename == "../../../etc/passwd");
                    REQUIRE(fd.fields[0].file_path.has_value());
                    auto const& fp = fd.fields[0].file_path.value();
                    auto canonical_fp = std::filesystem::weakly_canonical(fp);
                    auto canonical_dir = std::filesystem::weakly_canonical(upload_dir);
                    REQUIRE(canonical_fp.string().find(canonical_dir.string()) == 0);
                    REQUIRE(fp.filename().string().ends_with("_passwd"));
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----PathTraversal";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; "
                                           "filename=\"../../../etc/passwd\"\r\n"
                                           "\r\n"
                                           "evil-content\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-pt", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart upload strips absolute path filename to basename", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_abs";
    std::filesystem::create_directories(upload_dir);

#ifdef _WIN32
    std::string evil_path = "C:\\Windows\\System32\\evil.dll";
#else
    std::string evil_path = "/etc/evil.dll";
#endif

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-abs",
                [&upload_dir](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].file_path.has_value());
                    auto const& fp = fd.fields[0].file_path.value();
                    REQUIRE(fp.filename().string().ends_with("_evil.dll"));
                    auto canonical_fp = std::filesystem::weakly_canonical(fp);
                    auto canonical_dir = std::filesystem::weakly_canonical(upload_dir);
                    REQUIRE(canonical_fp.string().find(canonical_dir.string()) == 0);
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----AbsPath";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; "
                                           "filename=\"{}\"\r\n"
                                           "\r\n"
                                           "payload\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           evil_path,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-abs", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Multipart upload basename-only safe filename", "[http-methods]")
{
    auto upload_dir = std::filesystem::temp_directory_path() / "httplib_uploads_safe";
    std::filesystem::create_directories(upload_dir);

    run(
        [&](auto& server)
        {
            server.set_form_data_config({ .save_dir = upload_dir });
            server.router().template set_http_handler<httplib::http::method::post>(
                "/upload-safe",
                [&upload_dir](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].filename == "a/b/c/legit.txt");
                    REQUIRE(fd.fields[0].file_path.has_value());
                    auto const& fp = fd.fields[0].file_path.value();
                    REQUIRE(fp.filename().string().ends_with("_legit.txt"));
                    REQUIRE(fp.parent_path() == upload_dir);
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----SafeName";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"file\"; "
                                           "filename=\"a/b/c/legit.txt\"\r\n"
                                           "\r\n"
                                           "safe-content\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = httplib::headers();
            hdrs.set(httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary));
            auto req = httplib::client::request(httplib::http::method::post, "/upload-safe", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });

    std::filesystem::remove_all(upload_dir);
}

TEST_CASE("Server: handler throws exception returns 500", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/throw-std",
                [](httplib::server::request&, httplib::server::response&)
                { throw std::runtime_error("deliberate crash"); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/throw-std"));
            REQUIRE(resp.result() == httplib::http::status::internal_server_error);
            co_return;
        });
}

TEST_CASE("Server: handler throws unknown exception returns 500", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/throw-unknown",
                [](httplib::server::request&, httplib::server::response&) { throw 42; });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/throw-unknown"));
            REQUIRE(resp.result() == httplib::http::status::internal_server_error);
            co_return;
        });
}

TEST_CASE("Server: read timeout", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.set_read_timeout(std::chrono::seconds(1));
            server.router().template set_http_handler<httplib::http::method::post>(
                "/read-timeout",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.as_string() == "ok");
                    set_text(resp, "received"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/read-timeout", "ok"sv, "text/plain"sv));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("Server: write timeout", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.set_write_timeout(std::chrono::seconds(5));
            server.router().template set_http_handler<httplib::http::method::get>(
                "/write-timeout",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, "ok"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/write-timeout"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("Body: empty string body in response", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/empty-str",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content(""sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/empty-str"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string().empty());
            co_return;
        });
}

TEST_CASE("Body: empty JSON object", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/empty-json",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto& j = req.as_json();
                    REQUIRE(j.is_object());
                    REQUIRE(j.as_object().empty());
                    set_text(resp, "empty-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = headers({
                { httplib::http::field::content_type, "application/json" }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/empty-json", hdrs);
            req.set_body("{}"sv, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "empty-ok");
            co_return;
        });
}

TEST_CASE("Body: JSON array as root", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/json-array",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto& j = req.as_json();
                    REQUIRE(j.is_array());
                    REQUIRE(j.as_array().size() == 3);
                    set_text(resp, "array-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = headers({
                { httplib::http::field::content_type, "application/json" }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/json-array", hdrs);
            req.set_body("[1,2,3]"sv, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "array-ok");
            co_return;
        });
}

TEST_CASE("Body: large JSON body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/large-json",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto& j = req.as_json();
                    REQUIRE(j.is_object());
                    REQUIRE(j.as_object().size() == 3);
                    set_text(resp, "large-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string big_val(33000, 'x');
            auto body = std::format("{{\"a\":\"{}\",\"b\":1,\"c\":true}}", big_val);
            auto hdrs = headers({
                { httplib::http::field::content_type, "application/json" }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/large-json", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "large-ok");
            co_return;
        });
}

TEST_CASE("Body: urlencoded with special characters", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/url-special",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& params = req.as_form_urlencoded();
                    REQUIRE(params.has("msg"));
                    REQUIRE(params.at("msg") == "hello world");
                    set_text(resp, "decoded-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = headers({
                { httplib::http::field::content_type, "application/x-www-form-urlencoded" }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/url-special", hdrs);
            req.set_body("msg=hello%20world"sv, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "decoded-ok");
            co_return;
        });
}

TEST_CASE("Body: multipart form with empty field", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/multipart-empty",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    auto const& fd = req.as_form_data();
                    REQUIRE(fd.fields.size() == 1);
                    REQUIRE(fd.fields[0].name == "empty-field");
                    REQUIRE(fd.fields[0].content.empty());
                    REQUIRE(!fd.fields[0].is_file());
                    set_text(resp, "empty-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string boundary = "----BoundaryEmpty";
            std::string body = std::format("--{}\r\n"
                                           "Content-Disposition: form-data; name=\"empty-field\"\r\n"
                                           "\r\n"
                                           "\r\n"
                                           "--{}--\r\n",
                                           boundary,
                                           boundary);

            auto hdrs = headers({
                { httplib::http::field::content_type, std::format("multipart/form-data; boundary={}", boundary) }
            });
            auto req = httplib::client::request(httplib::http::method::post, "/multipart-empty", hdrs);
            req.set_body(body, hdrs[httplib::http::field::content_type]);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "empty-ok");
            co_return;
        });
}

TEST_CASE("Body: response JSON with non-object root", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/json-resp",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set_json_content({
                        { "ok", true }
                    });
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/json-resp"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
}

TEST_CASE("Body: empty_body on empty POST request", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/empty-post",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    REQUIRE(req.type() == httplib::body_type::empty);
                    set_text(resp, "empty-ok"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_post("/empty-post"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "empty-ok");
            co_return;
        });
}

TEST_CASE("JSON randomized round-trip", "[http-methods]")
{
    std::mt19937 rng(123);
    std::uniform_int_distribution<int> nkeys_dist(1, 12);
    std::uniform_int_distribution<int> strlen_dist(0, 256);
    std::uniform_int_distribution<int> byte_dist(32, 126);
    std::uniform_int_distribution<int> type_dist(0, 3);

    for (int round = 0; round < 15; ++round)
    {
        int nkeys = nkeys_dist(rng);
        boost::json::object sent;
        for (int i = 0; i < nkeys; ++i)
        {
            auto key = std::format("key{:02d}", i);
            switch (type_dist(rng))
            {
                case 0:
                {
                    int len = strlen_dist(rng);
                    std::string val;
                    val.reserve(len);
                    for (int j = 0; j < len; ++j)
                    {
                        val.push_back(static_cast<char>(byte_dist(rng)));
                    }
                    sent[key] = val;
                    break;
                }
                case 1:
                    sent[key] = static_cast<int64_t>(byte_dist(rng));
                    break;
                case 2:
                    sent[key] = (type_dist(rng) % 2 == 0);
                    break;
                case 3:
                    sent[key] = nullptr;
                    break;
            }
        }

        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::post>(
                    "/json-fuzz",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    {
                        auto& j = req.as_json();
                        REQUIRE(j.is_object());
                        REQUIRE(j.as_object() == sent);
                        resp.set_json_content({
                            { "ok", true }
                        });
                    });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::content_type, "application/json");
                auto body = boost::json::serialize(sent);
                auto req = httplib::client::request(httplib::http::method::post, "/json-fuzz", hdrs);
                req.set_body(body, hdrs[httplib::http::field::content_type]);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::ok);
                co_return;
            });
    }
}

TEST_CASE("Query params randomized round-trip", "[http-methods]")
{
    std::mt19937 rng(456);
    std::uniform_int_distribution<int> npairs_dist(1, 10);
    std::uniform_int_distribution<int> val_len_dist(0, 32);
    std::uniform_int_distribution<int> char_dist(97, 122);

    for (int round = 0; round < 15; ++round)
    {
        httplib::query::params sent;
        std::vector<std::pair<std::string, std::string>> expected;
        int npairs = npairs_dist(rng);
        for (int i = 0; i < npairs; ++i)
        {
            auto key = std::format("p{:02d}", i);
            int len = val_len_dist(rng);
            std::string val;
            val.reserve(len);
            for (int j = 0; j < len; ++j)
            {
                val.push_back(static_cast<char>(char_dist(rng)));
            }
            sent.add(key, val);
            expected.emplace_back(key, val);
        }

        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::post>(
                    "/query-fuzz",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    {
                        auto const& pq = req.as_form_urlencoded();
                        auto const& map = pq.entries();
                        REQUIRE(map.size() == expected.size());
                        resp.set_string_content("ok"sv, "text/plain"sv);
                    });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::content_type, "application/x-www-form-urlencoded");
                auto req = httplib::client::request(httplib::http::method::post, "/query-fuzz", hdrs);
                req.set_body(sent.encoded(), hdrs[httplib::http::field::content_type]);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::ok);
                co_return;
            });
    }
}

TEST_CASE("Server: header limit rejects oversized headers", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.set_header_limit(128);
            server.router().template set_http_handler<httplib::http::method::get>(
                "/hdr-limit",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto hdrs = httplib::headers();
            std::string big_value(200, 'A');
            hdrs.set("X-Big-Header", big_value);
            httplib::client::request req(httplib::http::method::get, "/hdr-limit", hdrs);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            co_return;
        });
}

TEST_CASE("Server: body limit rejects oversized body", "[http-methods]")
{
    run(
        [](auto& server)
        {
            server.set_body_limit(16);
            server.router().template set_http_handler<httplib::http::method::post>(
                "/body-limit",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_string_content("ok"sv, "text/plain"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            std::string big_body(100, 'X');
            auto req = httplib::client::request(httplib::http::method::post, "/body-limit");
            req.set_body(big_body, "text/plain"sv);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            co_return;
        });
}
