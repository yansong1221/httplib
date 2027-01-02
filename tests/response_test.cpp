#include "body/codec.hpp"
#include "common.hpp"
#include "compress/compressor.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/server/ndjson_writer.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/sse_writer.hpp"
#include "httplib/server/stream_writer.hpp"
#include "server/response_impl.hpp"
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>

namespace net = httplib::net;
using test_common::run;
using test_common::setup_logger;

namespace
{

    void
    set_text(httplib::server::response& resp,
             std::string_view body,
             httplib::http::status status = httplib::http::status::ok)
    {
        resp.set_string_content(body, "text/plain"sv, status);
    }

} // namespace

TEST_CASE("Response: result setter", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/setter",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set_string_content(std::string_view("missing"), std::string_view("text/plain"));
                    resp.result(httplib::http::status::not_found);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/setter"));
            REQUIRE(resp.result() == httplib::http::status::not_found);
            REQUIRE(resp.as_string() == "missing");
            co_return;
        });
}

TEST_CASE("Response: set_empty_content", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/empty",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_empty_content(httplib::http::status::no_content); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/empty"));
            REQUIRE(resp.result() == httplib::http::status::no_content);
            co_return;
        });
}

TEST_CASE("Response: set_error_content", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/error",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_error_content(httplib::http::status::internal_server_error); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/error"));
            REQUIRE(resp.result() == httplib::http::status::internal_server_error);
            REQUIRE_FALSE(resp.as_string().empty());
            co_return;
        });
}

TEST_CASE("Response: set_redirect", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/old",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_redirect("/new", httplib::http::status::moved_permanently); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/new",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, "new-location"); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/old"));
            REQUIRE(resp.result() == httplib::http::status::moved_permanently);
            REQUIRE(resp[httplib::http::field::location] == "/new");
            co_return;
        });
}

TEST_CASE("Response: set_chunked_write_handler with multiple chunks", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/stream",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    httplib::headers headers;
                    headers.set(httplib::http::field::content_type, "text/plain");
                    co_await cw->write_header(httplib::http::status::ok, headers);
                    constexpr std::string_view chunks[] = { "A", "B", "C" };
                    for (int i = 0; i < 3; ++i)
                    {
                        co_await cw->write_body(net::buffer(chunks[i]), i < 2);
                    }
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto writer = client.create_lazy_request();
            std::string streamed;
            co_await writer->write_header(httplib::http::method::get, "/stream", {});
            co_await writer->write_body(net::buffer("", 0), false);

            auto resp = UNWRAP(co_await writer->read_response_lazy());
            std::array<char, 4096> buf;
            boost::system::error_code ec;
            while (true)
            {
                auto result = co_await resp.read_some_body(net::buffer(buf), ec);
                if (ec || result == 0)
                {
                    break;
                }
                streamed.append(buf.data(), result);
            }

            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(streamed == "ABC");
            co_return;
        });
}

TEST_CASE("Response: stream writer reports operation_aborted after response destruction", "[response][stream]")
{
    std::shared_ptr<httplib::server::stream_writer> writer;
    {
        auto resp = httplib::server::response::impl::create(11, true, nullptr);
        writer = resp.create_stream_writer();
        REQUIRE(writer);
    } // response 析构，writer 仍存活

    net::io_context ioc;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            boost::system::error_code ec;
            co_await writer->write_header(httplib::http::status::ok, {}, ec);
            CHECK(ec == net::error::operation_aborted);

            boost::system::error_code body_ec;
            co_await writer->write_body(net::buffer("x", 1), false, body_ec);
            CHECK(body_ec == net::error::operation_aborted);
        },
        net::use_future);
    ioc.run();
    fut.get();
}

TEST_CASE("Response: sse writer reports operation_aborted after response destruction", "[response][sse]")
{
    std::unique_ptr<httplib::server::sse_writer> sse;
    {
        auto resp = httplib::server::response::impl::create(11, true, nullptr);
        sse = resp.create_sse_writer();
        REQUIRE(sse);
    }

    net::io_context ioc;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            boost::system::error_code ec;
            co_await sse->begin(ec);
            CHECK(ec == net::error::operation_aborted);

            co_await sse->send_event("x", {}, {}, false, ec);
            CHECK(ec == net::error::operation_aborted);
        },
        net::use_future);
    ioc.run();
    fut.get();
}

TEST_CASE("Response: ndjson writer reports operation_aborted after response destruction", "[response][ndjson]")
{
    std::unique_ptr<httplib::server::ndjson_writer> ndjson;
    {
        auto resp = httplib::server::response::impl::create(11, true, nullptr);
        ndjson = resp.create_ndjson_writer();
        REQUIRE(ndjson);
    }

    net::io_context ioc;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            boost::system::error_code ec;
            co_await ndjson->begin(ec);
            CHECK(ec == net::error::operation_aborted);

            co_await ndjson->write(boost::json::value { "x" }, false, ec);
            CHECK(ec == net::error::operation_aborted);
        },
        net::use_future);
    ioc.run();
    fut.get();
}

#ifdef HTTPLIB_ENABLED_COMPRESS
TEST_CASE("Response: preencoded body is sent verbatim", "[response][compression]")
{
    std::string encoded;
    {
        auto& factory = httplib::compress::compressor_factory::instance();
        auto encoder = factory.create("gzip");
        REQUIRE(encoder);
        boost::system::error_code ec;
        encoder->init(httplib::compress::compressor::mode::encode, ec);
        REQUIRE_FALSE(ec);
        encoder->write(net::buffer(std::string("preencoded payload")), false, ec);
        REQUIRE_FALSE(ec);
        auto buf = encoder->buffer();
        encoded.assign(static_cast<char const*>(buf.data()), buf.size());
    }

    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/preencoded",
        [&](httplib::server::request&, httplib::server::response& resp)
        {
            resp.set(httplib::http::field::content_encoding, "gzip");
            resp.set_preencoded(true);
            resp.set_string_content(std::string(encoded), "text/plain");
        });
    sc.start();

    // Accept-Encoding 首选 br，但响应头已声明 gzip 且 body 已预编码：不得被重新协商覆盖，
    // 也不得再走 gzip 压缩器（否则长度与字节都会变）。
    auto raw = test_common::raw_request(sc.endpoint,
                                        "GET /preencoded HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                        "Accept-Encoding: br, gzip\r\n\r\n");
    REQUIRE(raw.starts_with("HTTP/1.1 200"));
    REQUIRE(test_common::raw_header(raw, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(raw, "Content-Length") == std::to_string(encoded.size()));
    REQUIRE(test_common::raw_header(raw, "Transfer-Encoding").empty());
    auto body = raw.substr(raw.find("\r\n\r\n") + 4);
    REQUIRE(body == encoded);
}

TEST_CASE("Response: stream_writer gzip compression", "[response][compression]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/stream-gzip",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    auto cw = resp.create_stream_writer();
                    httplib::headers headers;
                    headers.set(httplib::http::field::content_type, "text/plain");
                    headers.set(httplib::http::field::content_encoding, "gzip");
                    co_await cw->write_header(httplib::http::status::ok, headers);
                    constexpr std::string_view chunks[] = { "A", "B", "C" };
                    for (int i = 0; i < 3; ++i)
                    {
                        co_await cw->write_body(net::buffer(chunks[i]), i < 2);
                    }
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/stream-gzip"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::content_encoding] == "gzip");
            REQUIRE(resp.as_string() == "ABC");
            co_return;
        });
}
#endif

TEST_CASE("Response: set_form_data_content", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/form-resp",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    std::vector<httplib::form_data::field> fields;
                    fields.push_back({ "name", "", "text/plain", "test-value" });
                    resp.set_form_data_content(std::move(fields));
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/form-resp"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE_FALSE(resp[httplib::http::field::content_type].empty());
            REQUIRE(resp[httplib::http::field::content_type].starts_with("multipart/form-data"));
            co_return;
        });
}

TEST_CASE("Response: set_form_data_content with file_path", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_form_file.bin";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "file content from disk";
    }

    run(
        [&](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/form-file",
                [&](httplib::server::request&, httplib::server::response& resp)
                {
                    std::vector<httplib::form_data::field> fields;
                    auto& fld = fields.emplace_back();
                    fld.name = "file";
                    fld.filename = "test.bin";
                    fld.content_type = "application/octet-stream";
                    fld.file_path = tmp_path;
                    resp.set_form_data_content(std::move(fields));
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/form-file"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            auto const& fd = resp.as_form_data();
            REQUIRE(fd.fields.size() == 1);
            REQUIRE(fd.fields[0].name == "file");
            REQUIRE(fd.fields[0].filename == "test.bin");
            REQUIRE(fd.fields[0].content == "file content from disk");
            co_return;
        });

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: set_file_content serves a file", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_file.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "hello from test file\n";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file",
                    [&](httplib::server::request&, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto resp = UNWRAP(co_await client.async_get("/file"));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.as_string() == "hello from test file\n");
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: set_file_content with Range request", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "0123456789";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-range",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=0-4");

                httplib::client::request req(httplib::http::method::get, "/file-range", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::partial_content);
                REQUIRE(resp.as_string() == "01234");
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Range request open-ended (bytes=N-)", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range_open.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "0123456789";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-range-open",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=7-");

                httplib::client::request req(httplib::http::method::get, "/file-range-open", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::partial_content);
                REQUIRE(resp.as_string() == "789");
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Range request suffix (bytes=-N)", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range_suffix.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "0123456789";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-range-suffix",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=-4");

                httplib::client::request req(httplib::http::method::get, "/file-range-suffix", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::partial_content);
                REQUIRE(resp.as_string() == "6789");
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Range request Content-Range header", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_cr.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "abcdefghij";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-cr",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=2-5");

                httplib::client::request req(httplib::http::method::get, "/file-cr", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::partial_content);
                REQUIRE(resp.as_string() == "cdef");
                REQUIRE(resp.base().has(httplib::http::field::content_range));
                REQUIRE_FALSE(std::string(resp[httplib::http::field::content_range]).empty());
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

// 回归：畸形 Range 不得越界读。util::split 对空串返回空 vector，而解析器曾直接取
// sub_range[0] —— "bytes=," 之类会产生空段，debug 下 STL 断言中止进程（0xC0000005），
// release 下是 UB。Range 直接来自客户端且 set_static_mount_point / set_file_content 都会走到
// 这里，所以这是无需认证即可触发的远程崩溃。
// util::split 只丢首尾分隔符，中间空段会保留：","、",,"、"1,," 均产生空元素。
TEST_CASE("Response: malformed Range returns 416 without crashing", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range_malformed.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "01234";
    }

    // 全部会产生空段（空 sub_range）或畸形段数（>2）。
    // 注意 "bytes=,1" 不在此列：util::split 会丢弃首尾分隔符，前导逗号不产生空元素，
    // 它被宽松地解析成合法区间 1..end，不属于崩溃触发点。
    std::vector<std::string> const bad { "bytes=,",     "bytes=,,",  "bytes=1,,",    "bytes=5-10-20",
                                         "bytes=0-1,,", "bytes=,,,", "bytes=1-2-3-4" };

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-range-bad",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                for (auto const& range : bad)
                {
                    auto range_headers = httplib::headers();
                    range_headers.set(httplib::http::field::range, range);

                    httplib::client::request req(httplib::http::method::get, "/file-range-bad", range_headers);
                    auto resp = UNWRAP(co_await client.async_send_request(req));
                    INFO("Range: " << range);
                    REQUIRE(resp.result() == httplib::http::status::range_not_satisfiable);
                }
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Range request out of bounds returns 416", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range_oob.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "01234";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-range-oob",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=10-20");

                httplib::client::request req(httplib::http::method::get, "/file-range-oob", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::range_not_satisfiable);
                REQUIRE(resp.base().has(httplib::http::field::content_range));
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: If-None-Match returns 304 for matching ETag", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_etag.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "etag-content";
    }

    std::string etag;
    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-etag",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                auto resp1 = UNWRAP(co_await client.async_get("/file-etag"));
                REQUIRE(resp1.result() == httplib::http::status::ok);
                REQUIRE(resp1.base().has(httplib::http::field::etag));
                etag = std::string(resp1[httplib::http::field::etag]);

                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::if_none_match, etag);
                httplib::client::request req(httplib::http::method::get, "/file-etag", hdrs);
                auto resp2 = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp2.result() == httplib::http::status::not_modified);
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: If-Modified-Since returns 304 for unmodified", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_ims.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "ims-content";
    }

    std::string last_mod;
    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-ims",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [&](auto& client) -> net::awaitable<void>
            {
                auto resp1 = UNWRAP(co_await client.async_get("/file-ims"));
                REQUIRE(resp1.result() == httplib::http::status::ok);
                REQUIRE(resp1.base().has(httplib::http::field::last_modified));
                last_mod = std::string(resp1[httplib::http::field::last_modified]);

                auto hdrs = httplib::headers();
                hdrs.set(httplib::http::field::if_modified_since, last_mod);
                httplib::client::request req(httplib::http::method::get, "/file-ims", hdrs);
                auto resp2 = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp2.result() == httplib::http::status::not_modified);
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Accept-Ranges header present on full response", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_ar.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "test";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-ar",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto resp = UNWRAP(co_await client.async_get("/file-ar"));
                REQUIRE(resp.result() == httplib::http::status::ok);
                REQUIRE(resp.base().has(httplib::http::field::accept_ranges));
                REQUIRE(std::string(resp[httplib::http::field::accept_ranges]) == "bytes");
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: Multi-range request returns multipart/byteranges", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_multi_range.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "0123456789";
    }

    {
        run(
            [&](auto& server)
            {
                server.router().template set_http_handler<httplib::http::method::get>(
                    "/file-multi-range",
                    [&](httplib::server::request& req, httplib::server::response& resp)
                    { resp.set_file_content(tmp_path, req.base()); });
            },
            [](auto& client) -> net::awaitable<void>
            {
                auto range_headers = httplib::headers();
                range_headers.set(httplib::http::field::range, "bytes=0-2,5-7");

                httplib::client::request req(httplib::http::method::get, "/file-multi-range", range_headers);
                auto resp = UNWRAP(co_await client.async_send_request(req));
                REQUIRE(resp.result() == httplib::http::status::partial_content);
                auto ct = std::string(resp[httplib::http::field::content_type]);
                REQUIRE(ct.starts_with("multipart/byteranges"));
                REQUIRE_FALSE(ct.find("boundary=") == std::string::npos);
                co_return;
            });
    }

    std::filesystem::remove(tmp_path);
}

TEST_CASE("Response: custom response headers", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/custom-headers",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set("X-Custom-One", "value1");
                    resp.set("X-Custom-Two", "value2");
                    set_text(resp, "ok");
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/custom-headers"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp["X-Custom-One"] == "value1");
            REQUIRE(resp["X-Custom-Two"] == "value2");
            co_return;
        });
}

// 回归：HTTP/1 keep-alive 复用响应槽位时不清 fields，上一响应的处理器字段（X-Stale、
// ETag、Content-Type 等）会整批泄漏进下一响应；既有测试全走 Connection: close，
// 每次都是新槽位，所以从未暴露。修复后 restart 只保留 Server/Date 两个默认条目，
// 其余原地丢弃（保留条目的值缓冲容量复用，稳态零分配）。
TEST_CASE("response: keep-alive reuse does not leak the previous response's headers", "[response]")
{
    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/leaky",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            resp.set("X-Stale", "1");
            resp.set(httplib::http::field::etag, "W/\"stale\"");
            resp.set_string_content("first"sv, "application/json"sv);
        });
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/fresh",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("second"sv, "text/plain"sv); });
    sc.start();

    auto [first, second]
        = test_common::raw_keepalive_requests(sc.endpoint,
                                              "GET /leaky HTTP/1.1\r\nHost: x\r\n\r\n",
                                              "GET /fresh HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");

    // 首响应带出全部处理器字段。
    REQUIRE(test_common::raw_header(first, "X-Stale") == "1");
    REQUIRE(test_common::raw_header(first, "ETag") == "W/\"stale\"");
    REQUIRE(test_common::raw_header(first, "Content-Type") == "application/json");

    // 次响应必须干净：无残留字段，默认头仍在，分帧按新 body 重算。
    REQUIRE(test_common::raw_header(second, "X-Stale").empty());
    REQUIRE(test_common::raw_header(second, "ETag").empty());
    REQUIRE(test_common::raw_header(second, "Content-Type") == "text/plain");
    REQUIRE(test_common::raw_header(second, "Content-Length") == "6");
    REQUIRE_FALSE(test_common::raw_header(second, "Server").empty());
    REQUIRE_FALSE(test_common::raw_header(second, "Date").empty());
}

TEST_CASE("Response: redirect 302", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/redirect-302",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_redirect("/target", httplib::http::status::found); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/redirect-302"));
            REQUIRE(resp.result() == httplib::http::status::found);
            REQUIRE(resp[httplib::http::field::location] == "/target");
            co_return;
        });
}

TEST_CASE("Response: redirect 303", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/redirect-303",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_redirect("/target", httplib::http::status::see_other); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/redirect-303"));
            REQUIRE(resp.result() == httplib::http::status::see_other);
            REQUIRE(resp[httplib::http::field::location] == "/target");
            co_return;
        });
}

TEST_CASE("Response: redirect 307", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/redirect-307",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_redirect("/target", httplib::http::status::temporary_redirect); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/redirect-307"));
            REQUIRE(resp.result() == httplib::http::status::temporary_redirect);
            REQUIRE(resp[httplib::http::field::location] == "/target");
            co_return;
        });
}

TEST_CASE("Response: keep-alive close response", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/close-conn",
                [](httplib::server::request&, httplib::server::response& resp)
                {
                    resp.set_string_content(resp.keep_alive() ? std::string_view("before-true")
                                                              : std::string_view("before-false"),
                                            "text/plain"sv);
                    resp.keep_alive(false);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/close-conn"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "before-true");
            REQUIRE(resp[httplib::http::field::connection] == "close");
            co_return;
        });
}

namespace
{
    constexpr std::string_view kGzipPayload
        = "the quick brown fox jumps over the lazy dog and keeps jumping over the lazy hedgehog while the "
          "streaming decompressor keeps up with the pace of the wire";
} // namespace

#ifdef HTTPLIB_ENABLED_COMPRESS
TEST_CASE("Response: read_some_body decodes gzip body", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/gzip-stream",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, kGzipPayload); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "gzip");
            httplib::client::request req(httplib::http::method::get, "/gzip-stream", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp[httplib::http::field::content_encoding] == "gzip");

            std::string decoded;
            std::array<char, 7> buf;
            boost::system::error_code ec;
            while (true)
            {
                auto result = co_await resp.read_some_body(net::buffer(buf), ec);
                if (ec || result == 0)
                {
                    break;
                }
                decoded.append(buf.data(), result);
            }
            REQUIRE(decoded == kGzipPayload);
            co_return;
        });
}

TEST_CASE("Response: read_some_body with single large buffer", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/gzip-big",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, kGzipPayload); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "gzip");
            httplib::client::request req(httplib::http::method::get, "/gzip-big", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp[httplib::http::field::content_encoding] == "gzip");

            std::array<char, 4096> buf;
            boost::system::error_code ec1;
            auto r1 = co_await resp.read_some_body(net::buffer(buf), ec1);
            REQUIRE_FALSE(ec1);
            REQUIRE(r1 == kGzipPayload.size());
            std::string decoded(buf.data(), r1);
            boost::system::error_code ec2;
            auto r2 = co_await resp.read_some_body(net::buffer(buf), ec2);
            REQUIRE_FALSE(ec2);
            REQUIRE(r2 == 0);
            REQUIRE(decoded == kGzipPayload);
            co_return;
        });
}
#endif

TEST_CASE("Response: read_some_body passes through identity body", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/plain",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, kGzipPayload); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "identity");
            httplib::client::request req(httplib::http::method::get, "/plain", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE_FALSE(resp[httplib::http::field::content_encoding] == "gzip");

            std::string decoded;
            std::array<char, 16> buf;
            boost::system::error_code ec;
            while (true)
            {
                auto result = co_await resp.read_some_body(net::buffer(buf), ec);
                if (ec || result == 0)
                {
                    break;
                }
                decoded.append(buf.data(), result);
            }
            REQUIRE(decoded == kGzipPayload);
            co_return;
        });
}

TEST_CASE("Response: drain discards a lazy body without materializing", "[response]")
{
    std::string const body(256 * 1024, 'X');
    run(
        [&](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/drain",
                [&](httplib::server::request&, httplib::server::response& resp) { set_text(resp, body); });
            server.router().template set_http_handler<httplib::http::method::get>(
                "/after-drain",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, "next"sv); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto req = httplib::client::request(httplib::http::method::get, "/drain");
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.type() == httplib::body_type::none);

            boost::system::error_code ec;
            co_await resp.drain(ec);
            REQUIRE_FALSE(ec);
            REQUIRE(resp.is_body_done());
            REQUIRE(resp.type() == httplib::body_type::none);

            auto next = UNWRAP(co_await client.async_get("/after-drain"));
            REQUIRE(next.result() == httplib::http::status::ok);
            REQUIRE(next.as_string() == "next");
            co_return;
        });
}

TEST_CASE("Response: unsupported request content-encoding is dropped", "[response]")
{
    bool saw_encoding = false;
    std::string got_body;
    run(
        [&](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/enc",
                [&](httplib::server::request& req, httplib::server::response& resp)
                {
                    saw_encoding = !req[httplib::http::field::content_encoding].empty();
                    got_body = req.as_string();
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::content_encoding, "unsupported-encoding-xyz");
            auto req = httplib::client::request(httplib::http::method::post, "/enc", headers);
            req.set_body(std::string("plain hello body"), "text/plain"sv);
            auto resp = UNWRAP(co_await client.async_send_request(req));
            REQUIRE(resp.result() == httplib::http::status::ok);
            co_return;
        });
    REQUIRE_FALSE(saw_encoding);
    REQUIRE(got_body == "plain hello body");
}

#ifdef HTTPLIB_ENABLED_COMPRESS
TEST_CASE("Response: is_body_done reflects decompressed pending overflow", "[response]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/gzip-done",
                [](httplib::server::request&, httplib::server::response& resp) { set_text(resp, kGzipPayload); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::accept_encoding, "gzip");
            httplib::client::request req(httplib::http::method::get, "/gzip-done", headers);
            auto resp = UNWRAP(co_await client.async_send_request(req, httplib::client::http_client::body_mode::lazy));
            REQUIRE_FALSE(resp.is_body_done());

            std::array<char, 5> buf;
            std::size_t total = 0;
            boost::system::error_code ec;
            for (;;)
            {
                auto r = co_await resp.read_some_body(net::buffer(buf), ec);
                if (ec || r == 0)
                {
                    break;
                }
                total += r;
            }
            REQUIRE(total == kGzipPayload.size());
            REQUIRE(resp.is_body_done());
            co_return;
        });
}

TEST_CASE("Response: decompressed body limit rejects compression bomb", "[response]")
{
    std::string big_original(10240, 'X');
    bool handler_called = false;

    test_common::run(
        [&](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::post>(
                "/bomb",
                [&](httplib::server::request&, httplib::server::response& resp)
                {
                    handler_called = true;
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
            server.set_body_limit(1024);
        },
        [&](auto& client) -> net::awaitable<void>
        {
            httplib::headers headers;
            headers.set(httplib::http::field::content_encoding, "gzip");
            auto req = httplib::client::request(httplib::http::method::post, "/bomb", headers);
            req.set_body(big_original, "text/plain"sv);
            auto resp = co_await client.async_send_request(req);
            REQUIRE_FALSE(resp.has_value());
            REQUIRE_FALSE(handler_called);
            co_return;
        });
}

TEST_CASE("Response: malformed gzip request body errors cleanly, no exception", "[response]")
{
    std::string compressed;
    {
        auto& factory = httplib::compress::compressor_factory::instance();
        auto encoder = factory.create("gzip");
        REQUIRE(encoder);
        boost::system::error_code ec;
        encoder->init(httplib::compress::compressor::mode::encode, ec);
        REQUIRE_FALSE(ec);
        encoder->write(net::buffer(std::string(4096, 'X')), false, ec);
        REQUIRE_FALSE(ec);
        auto buf = encoder->buffer();
        compressed.assign(static_cast<char const*>(buf.data()), buf.size());
    }
    std::string truncated(compressed.data(), compressed.size() / 2);
    REQUIRE(!truncated.empty());
    REQUIRE(truncated.size() < compressed.size());

    bool handler_called = false;
    net::thread_pool pool { 2 };
    std::exception_ptr err;
    net::co_spawn(
        pool.get_executor(),
        [&]() -> net::awaitable<void>
        {
            httplib::server::http_server server;
            test_common::setup_logger(server);
            server.router().template set_http_handler<httplib::http::method::post>(
                "/bomb",
                [&](httplib::server::request&, httplib::server::response& resp)
                {
                    handler_called = true;
                    resp.set_string_content("ok"sv, "text/plain"sv);
                });
            server.listen("127.0.0.1", 0);
            auto ep = server.local_endpoint();
            server.run();

            try
            {
                // 直接用原始 socket 发送截断的 gzip 请求体，绕过客户端 writer。
                net::ip::tcp::socket sock(pool.get_executor());
                boost::system::error_code ec;
                co_await sock.async_connect(ep, net::redirect_error(net::use_awaitable, ec));
                REQUIRE_FALSE(ec);

                std::string raw = "POST /bomb HTTP/1.1\r\n"
                                  "Host: 127.0.0.1\r\n"
                                  "Content-Encoding: gzip\r\n"
                                  "Content-Length: "
                                  + std::to_string(truncated.size()) + "\r\n\r\n" + truncated;
                co_await net::async_write(sock, net::buffer(raw), net::redirect_error(net::use_awaitable, ec));
                REQUIRE_FALSE(ec);

                // 服务端在解压失败后应直接断开连接，而不是抛异常回 500。
                std::array<char, 512> buf {};
                std::string received;
                boost::system::error_code re;
                while (!re)
                {
                    auto n
                        = co_await sock.async_read_some(net::buffer(buf), net::redirect_error(net::use_awaitable, re));
                    received.append(buf.data(), n);
                }
                sock.close();
                server.stop();

                REQUIRE_FALSE(handler_called);
                REQUIRE(received.empty());
            }
            catch (...)
            {
                server.stop();
                throw;
            }
        },
        [&](std::exception_ptr e) { err = e; });
    pool.join();
    if (err)
    {
        std::rethrow_exception(err);
    }
}
#endif

// 回归：声明了 Content-Encoding 的空 body，线上不许多出任何字节。
// 协商压缩时只看 Accept-Encoding 与 content-type，不看 body 是否为空（session.cpp），
// 所以空 body 也会带上 Content-Encoding: gzip。prepare_payload() 对长度 0 的 source 记的是
// CL:0 + chunked(false)，可写路径却照样冲刷了编码器，把一个 20 字节的空载荷 gzip 流
// （1f 8b ... 03 00 + CRC 0 + ISIZE 0）写在 CL:0 之下——对端按 CL:0 读 0 字节，剩下的流字节
// 被当成下一个响应的开头，这条 keep-alive 连接直接废掉（客户端报 beast.http:14 bad version）。
// 这里按字节断言：头之后必须正好是 0 字节。
TEST_CASE("response: empty encoded body writes no bytes past Content-Length: 0", "[response][compression]")
{
    SKIP_WITHOUT_COMPRESS();
    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/empty-encoded",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(std::string {}, "text/plain"); });
    sc.start();

    auto raw = test_common::raw_request(sc.endpoint,
                                        "GET /empty-encoded HTTP/1.1\r\nHost: x\r\n"
                                        "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    auto header_end = raw.find("\r\n\r\n") + 4;
    REQUIRE(header_end == raw.size());
    REQUIRE(test_common::raw_header(raw, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(raw, "Content-Length") == "0");
    // 非空同源 body 仍要正常压缩，别被这个修复顺带改掉。2000 字节命中压缩小
    // 响应快路径：改设 Content-Length 分帧，产物可解出原文。
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/nonempty-encoded",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(std::string(2000, 'a'), "text/plain"sv); });
    auto full = test_common::raw_request(sc.endpoint,
                                         "GET /nonempty-encoded HTTP/1.1\r\nHost: x\r\n"
                                         "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_header(full, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(full, "Transfer-Encoding").empty());
    REQUIRE_FALSE(test_common::raw_header(full, "Content-Length").empty());
    auto const full_body = std::string_view(full).substr(full.find("\r\n\r\n") + 4);
    auto decoded_full = httplib::detail::decode(full_body, "gzip");
    REQUIRE(decoded_full.has_value());
    REQUIRE(*decoded_full == std::string(2000, 'a'));

    // "空"的另一种形态：只设 Content-Type、不设任何 body —— source_ 是 discard_body() 之后的
    // 空指针（有意状态，HEAD 靠它保住显式 Content-Length），压根没有 content_length() 可问。
    // 漏判这一支同样会写出 20 字节，所以单独覆盖。
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/no-body-encoded",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set(httplib::http::field::content_type, "text/plain"); });
    auto nobody = test_common::raw_request(sc.endpoint,
                                           "GET /no-body-encoded HTTP/1.1\r\nHost: x\r\n"
                                           "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_header(nobody, "Content-Length") == "0");
    REQUIRE(nobody.find("\r\n\r\n") + 4 == nobody.size());
}

// 回归：压缩 body 的分帧必须交给 prepare_payload()/快路径按版本决定。小 body 命中
// 压缩快路径后改设 Content-Length（1.0 没有 chunked，Content-Length 是唯一合法的
// 长度定界）；大 body 回退通用路径时 1.1 用 chunked、1.0 只能靠关连接定界——
// 1.0 响应无论如何都不得出现 Transfer-Encoding: chunked。
// 这条路径 httplib::client 覆盖不到：client 把版本写死成 1.1，发不出 1.0 请求。
TEST_CASE("response: compressed HTTP/1.0 response is not chunked", "[response][compression]")
{
    SKIP_WITHOUT_COMPRESS();
    test_common::test_scaffold sc;
    auto handler = [](httplib::server::request&, httplib::server::response& resp)
    { resp.set_string_content(std::string(2000, 'a'), "text/plain"sv); };
    sc.server.router().set_http_handler<httplib::http::method::get>("/text", handler);
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/bigtext",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(std::string(200000, 'b'), "text/plain"sv); });
    sc.start();

    // HTTP/1.0 + gzip 小 body：Content-Length 分帧，压缩产物可解出原文。
    auto resp10 = test_common::raw_request(sc.endpoint, "GET /text HTTP/1.0\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_version(resp10) == 10);
    REQUIRE(test_common::raw_header(resp10, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(resp10, "Transfer-Encoding").empty());
    REQUIRE_FALSE(test_common::raw_header(resp10, "Content-Length").empty());
    auto const body10 = std::string_view(resp10).substr(resp10.find("\r\n\r\n") + 4);
    auto decoded10 = httplib::detail::decode(body10, "gzip");
    REQUIRE(decoded10.has_value());
    REQUIRE(*decoded10 == std::string(2000, 'a'));

    // HTTP/1.1 + gzip 小 body：同样 Content-Length 分帧，不再 chunked。
    auto resp11 = test_common::raw_request(sc.endpoint,
                                           "GET /text HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                           "Accept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_version(resp11) == 11);
    REQUIRE(test_common::raw_header(resp11, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(resp11, "Transfer-Encoding").empty());
    REQUIRE_FALSE(test_common::raw_header(resp11, "Content-Length").empty());

    // 大 body 压缩超过合并阈值：1.0 不得出现 chunked，只能靠关连接定界；
    // 1.1 走 chunked。
    auto big10 = test_common::raw_request(sc.endpoint, "GET /bigtext HTTP/1.0\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_version(big10) == 10);
    REQUIRE(test_common::raw_header(big10, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(big10, "Transfer-Encoding").empty());
    REQUIRE(test_common::raw_header(big10, "Content-Length").empty());
    // 1.0 靠关连接定界，所以 body 一定完整送达。
    REQUIRE(big10.size() > big10.find("\r\n\r\n") + 4);

    auto big11 = test_common::raw_request(sc.endpoint,
                                          "GET /bigtext HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                          "Accept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_version(big11) == 11);
    REQUIRE(test_common::raw_header(big11, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(big11, "Transfer-Encoding") == "chunked");
    REQUIRE(test_common::raw_header(big11, "Content-Length").empty());

    // 不压缩的 HTTP/1.0 仍然走明文 Content-Length 分帧。
    auto plain10 = test_common::raw_request(sc.endpoint, "GET /text HTTP/1.0\r\n\r\n");
    REQUIRE(test_common::raw_version(plain10) == 10);
    REQUIRE(test_common::raw_header(plain10, "Content-Encoding").empty());
    REQUIRE(test_common::raw_header(plain10, "Content-Length") == "2000");
    REQUIRE(test_common::raw_header(plain10, "Transfer-Encoding").empty());
    // 明文体应原样送达，未被分帧改写。
    auto plain10_body = plain10.substr(plain10.find("\r\n\r\n") + 4);
    REQUIRE(plain10_body == std::string(2000, 'a'));
}

// 回归：HTTP/1.0 没有 chunked，未知长度 body（如 set_json_content）只能靠关闭连接定界。
// 调用方显式 keep_alive(true) 时也不能绕过这个约束，否则对端（例如默认用 HTTP/1.0
// 访问后端的 nginx）无法判断 body 边界，只能拿到响应头。
TEST_CASE("response: HTTP/1.0 unknown-length body forces connection close", "[response]")
{
    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/json",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            resp.keep_alive(true);
            resp.set_json_content(boost::json::object {
                { "code",    -1 },
                {  "msg", "bad" }
            });
        });
    sc.start();

    auto raw = test_common::raw_request(sc.endpoint,
                                        "GET /json HTTP/1.0\r\nHost: x\r\n"
                                        "Connection: keep-alive\r\n\r\n");
    REQUIRE(test_common::raw_version(raw) == 10);
    REQUIRE(test_common::raw_header(raw, "Content-Length").empty());
    REQUIRE(test_common::raw_header(raw, "Transfer-Encoding").empty());
    // HTTP/1.0 默认关闭连接时不要求显式带 Connection: close，但不能是 keep-alive。
    REQUIRE(test_common::raw_header(raw, "Connection") != "keep-alive");
    auto body = raw.substr(raw.find("\r\n\r\n") + 4);
    REQUIRE(body == R"({"code":-1,"msg":"bad"})");
}

// 小 JSON 响应：json_source 长度未知但一次能完整序列化，应改设 Content-Length 走
// 同步合并写；超过单块容量的 JSON 回退 chunked，且预取的首块不得丢失。
TEST_CASE("response: small JSON response is sent with Content-Length", "[response]")
{
    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/json-small",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            resp.set_json_content(boost::json::object {
                { "msg", "hi" }
            });
        });
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/json-large",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            boost::json::array items;
            for (int i = 0; i < 2000; ++i)
            {
                items.push_back(boost::json::value(std::string(32, 'x')));
            }
            resp.set_json_content(boost::json::object {
                { "items", std::move(items) }
            });
        });
    sc.start();

    // 不带 Accept-Encoding：无压缩，小 JSON 预序列化后改设 Content-Length 合并写。
    auto small = test_common::raw_request(sc.endpoint,
                                          "GET /json-small HTTP/1.1\r\nHost: x\r\n"
                                          "Connection: close\r\n\r\n");
    REQUIRE(small.compare(9, 3, "200") == 0);
    REQUIRE(test_common::raw_header(small, "Content-Length") == "12");
    REQUIRE(test_common::raw_header(small, "Transfer-Encoding").empty());
    REQUIRE(small.substr(small.find("\r\n\r\n") + 4) == R"({"msg":"hi"})");

    // 超过单块容量：回退 chunked，预取的首块与后续块都不得丢失。
    auto large = test_common::raw_request(sc.endpoint,
                                          "GET /json-large HTTP/1.1\r\nHost: x\r\n"
                                          "Connection: close\r\n\r\n");
    REQUIRE(large.compare(9, 3, "200") == 0);
    REQUIRE(test_common::raw_header(large, "Content-Length").empty());
    REQUIRE(test_common::raw_header(large, "Transfer-Encoding") == "chunked");

    std::string decoded;
    auto const raw_body = std::string_view(large).substr(large.find("\r\n\r\n") + 4);
    std::size_t pos = 0;
    for (;;)
    {
        auto const eol = raw_body.find("\r\n", pos);
        REQUIRE(eol != std::string_view::npos);
        std::size_t chunk_size = 0;
        for (auto c : raw_body.substr(pos, eol - pos))
        {
            chunk_size = chunk_size * 16 + static_cast<std::size_t>(c >= 'a' ? c - 'a' + 10 : c - '0');
        }
        pos = eol + 2;
        if (chunk_size == 0)
        {
            break;
        }
        decoded.append(raw_body.substr(pos, chunk_size));
        pos += chunk_size + 2;
    }
    auto parsed = boost::json::parse(decoded);
    REQUIRE(parsed.at("items").as_array().size() == 2000);

    // 带压缩协商时小 body 同步压缩后仍改设 Content-Length 合并写；gzip 产物可解出原文。
    auto compressed = test_common::raw_request(sc.endpoint,
                                               "GET /json-small HTTP/1.1\r\nHost: x\r\n"
                                               "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_header(compressed, "Content-Encoding") == "gzip");
    REQUIRE_FALSE(test_common::raw_header(compressed, "Content-Length").empty());
    REQUIRE(test_common::raw_header(compressed, "Transfer-Encoding").empty());
    auto const compressed_body = std::string_view(compressed).substr(compressed.find("\r\n\r\n") + 4);
    auto decoded_body = httplib::detail::decode(compressed_body, "gzip");
    REQUIRE(decoded_body.has_value());
    REQUIRE(*decoded_body == R"({"msg":"hi"})");

    // 超过单块容量的大 body 压缩时退回 chunked，多块喂入不丢字节。
    auto compressed_large = test_common::raw_request(sc.endpoint,
                                                     "GET /json-large HTTP/1.1\r\nHost: x\r\n"
                                                     "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(test_common::raw_header(compressed_large, "Content-Encoding") == "gzip");
    REQUIRE(test_common::raw_header(compressed_large, "Transfer-Encoding") == "chunked");
    auto const large_body = std::string_view(compressed_large).substr(compressed_large.find("\r\n\r\n") + 4);
    std::string large_wire;
    std::size_t lpos = 0;
    for (;;)
    {
        auto const eol = large_body.find("\r\n", lpos);
        REQUIRE(eol != std::string_view::npos);
        std::size_t chunk_size = 0;
        for (auto c : large_body.substr(lpos, eol - lpos))
        {
            chunk_size = chunk_size * 16 + static_cast<std::size_t>(c >= 'a' ? c - 'a' + 10 : c - '0');
        }
        lpos = eol + 2;
        if (chunk_size == 0)
        {
            break;
        }
        large_wire.append(large_body.substr(lpos, chunk_size));
        lpos += chunk_size + 2;
    }
    auto decoded_large = httplib::detail::decode(large_wire, "gzip");
    REQUIRE(decoded_large.has_value());
    auto parsed_large = boost::json::parse(*decoded_large);
    REQUIRE(parsed_large.at("items").as_array().size() == 2000);
}

// 已知长度的小 body（字符串）配置压缩时同样同步压缩成 Content-Length 单块合并写。
TEST_CASE("response: compressed small string body is sent with Content-Length", "[response][compression]")
{
    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/text-small",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(std::string(512, 'a'), "text/plain"); });
    sc.start();

    auto compressed = test_common::raw_request(sc.endpoint,
                                               "GET /text-small HTTP/1.1\r\nHost: x\r\n"
                                               "Connection: close\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(compressed.compare(9, 3, "200") == 0);
    REQUIRE(test_common::raw_header(compressed, "Content-Encoding") == "gzip");
    REQUIRE_FALSE(test_common::raw_header(compressed, "Content-Length").empty());
    REQUIRE(test_common::raw_header(compressed, "Transfer-Encoding").empty());
    auto const body = std::string_view(compressed).substr(compressed.find("\r\n\r\n") + 4);
    auto decoded = httplib::detail::decode(body, "gzip");
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == std::string(512, 'a'));
}

// 回归：Range 响应不得压缩。206 的 body 就是原始文件的字节区间，Content-Range 描述的
// 正是这些原始字节；一旦按 Accept-Encoding 压缩，传输字节与 Content-Range 不再对应，
// 客户端按区间缓存/拼接会拿到损坏数据。
TEST_CASE("response: range response is not compressed", "[response][compression]")
{
    SKIP_WITHOUT_COMPRESS();
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_range_gzip.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "abcdefghij";
    }

    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/range-gzip",
        [&](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_file_content(tmp_path, req.base()); });
    sc.start();

    auto raw = test_common::raw_request(sc.endpoint,
                                        "GET /range-gzip HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                        "Range: bytes=2-5\r\nAccept-Encoding: gzip\r\n\r\n");
    REQUIRE(raw.compare(9, 3, "206") == 0);
    REQUIRE_FALSE(test_common::raw_header(raw, "Content-Range").empty());
    // 关键断言：有 Content-Range 的响应不得带 Content-Encoding。
    REQUIRE(test_common::raw_header(raw, "Content-Encoding").empty());
    // 且 body 必须是未压缩的原始区间字节。
    auto body = raw.substr(raw.find("\r\n\r\n") + 4);
    REQUIRE(body == "cdef");

    // 完整响应（无 Range）仍要正常压缩，别被这个修复顺带改掉。
    auto full = test_common::raw_request(sc.endpoint,
                                         "GET /range-gzip HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                         "Accept-Encoding: gzip\r\n\r\n");
    REQUIRE(full.compare(9, 3, "200") == 0);
    REQUIRE(test_common::raw_header(full, "Content-Encoding") == "gzip");

    // 脏响应：状态写成 200 却仍带 Content-Range，也要按 Range 响应处理（不压缩）。
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/dirty-range",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            resp.set(httplib::http::field::content_range, "bytes 0-3/100");
            resp.set_string_content(std::string(2000, 'a'), "text/plain");
        });
    auto dirty = test_common::raw_request(sc.endpoint,
                                          "GET /dirty-range HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                                          "Accept-Encoding: gzip\r\n\r\n");
    REQUIRE(dirty.compare(9, 3, "200") == 0);
    REQUIRE_FALSE(test_common::raw_header(dirty, "Content-Range").empty());
    REQUIRE(test_common::raw_header(dirty, "Content-Encoding").empty());

    std::filesystem::remove(tmp_path);
}

// 回归：HEAD 的头必须与同一 URL 的 GET 逐字相同，且头之后不得有任何 body 字节。
//
// 旧实现把 HEAD 当作"先 discard_body() 再走整消息写"，于是分帧被算了两遍：
//   1) 配了 Content-Encoding 时 prepare_payload() 先抹掉 Content-Length 转 chunked，
//      discard_body() 丢掉 source 后它再跑一遍，"无 source"分支把分帧覆盖成 CL:0——
//      谎报资源为空，而 GET 实际返回 1234 字节；
//   2) 就算分帧保住了，走完收尾写还会给 chunked 响应补上 "0\r\n\r\n" 终止块——
//      那 5 字节就是 body，HEAD 不能有。
//
// 现在改为只写头：body 留在 source_ 里不消费，分帧仍按真实 source 算出，于是与 GET 一致。
// 小 body 命中压缩快路径时 GET 与 HEAD 都改设 Content-Length 分帧，HEAD 的长度取
// 压缩后的真实长度——分帧依旧与 GET 逐字一致。
#ifdef HTTPLIB_ENABLED_COMPRESS
TEST_CASE("response: HEAD headers match GET exactly, with no body", "[response]")
{
    test_common::test_scaffold sc;
    auto handler = [](httplib::server::request&, httplib::server::response& resp)
    { resp.set_string_content(std::string(1234, 'a'), "text/plain"sv); };
    sc.server.router().set_http_handler<httplib::http::method::get>("/gzip-head", handler);
    sc.server.router().set_http_handler<httplib::http::method::head>("/gzip-head", handler);
    sc.start();

    auto head = test_common::raw_request(sc.endpoint,
                                         "HEAD /gzip-head HTTP/1.1\r\nHost: x\r\n"
                                         "Accept-Encoding: gzip\r\nConnection: close\r\n\r\n");
    auto get = test_common::raw_request(sc.endpoint,
                                        "GET /gzip-head HTTP/1.1\r\nHost: x\r\n"
                                        "Accept-Encoding: gzip\r\nConnection: close\r\n\r\n");

    // 命中压缩：text/* 默认可压缩；1234 字节小 body 走 Content-Length 分帧。
    REQUIRE(test_common::raw_header(head, "Content-Encoding") == "gzip");
    auto const get_cl = test_common::raw_header(get, "Content-Length");
    REQUIRE_FALSE(get_cl.empty());
    // 关键断言：HEAD 的分帧必须与 GET 一致（同为压缩后的 Content-Length，无 chunked）。
    REQUIRE(test_common::raw_header(head, "Content-Length") == get_cl);
    REQUIRE(test_common::raw_header(head, "Transfer-Encoding").empty());
    REQUIRE(test_common::raw_header(get, "Transfer-Encoding").empty());

    // HEAD 不得发 body：头之后必须再无字节——连 chunked 的 "0\r\n\r\n" 终止块也不能有。
    REQUIRE(head.size() == head.find("\r\n\r\n") + 4);
    // GET 的 body 字节数与 Content-Length 一致，解压后是 1234 个 'a'。
    auto const get_body = std::string_view(get).substr(get.find("\r\n\r\n") + 4);
    REQUIRE(get_body.size() == std::stoul(std::string(get_cl)));
    auto decoded_get = httplib::detail::decode(get_body, "gzip");
    REQUIRE(decoded_get.has_value());
    REQUIRE(*decoded_get == std::string(1234, 'a'));

    // HTTP/1.0 没有 chunked 可退，GET 与 HEAD 同为 Content-Length 分帧，
    // HEAD 回显同一压缩长度且头后无字节。
    auto get10 = test_common::raw_request(sc.endpoint,
                                          "GET /gzip-head HTTP/1.0\r\nHost: x\r\n"
                                          "Accept-Encoding: gzip\r\n\r\n");
    auto h10 = test_common::raw_request(sc.endpoint,
                                        "HEAD /gzip-head HTTP/1.0\r\nHost: x\r\n"
                                        "Accept-Encoding: gzip\r\n\r\n");
    auto const get10_cl = test_common::raw_header(get10, "Content-Length");
    REQUIRE_FALSE(get10_cl.empty());
    REQUIRE(test_common::raw_header(h10, "Content-Length") == get10_cl);
    REQUIRE(h10.size() == h10.find("\r\n\r\n") + 4);
}
#endif

TEST_CASE("response: Accept-Encoding fast path and q-value fallback", "[response]")
{
    SKIP_WITHOUT_COMPRESS();

    test_common::test_scaffold sc;
    sc.server.router().set_http_handler<httplib::http::method::get>(
        "/enc",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content(std::string(64, 'a'), "text/plain"); });
    sc.start();

    auto encoding_for = [&](std::string_view accept)
    {
        auto raw = test_common::raw_request(sc.endpoint,
                                            std::string("GET /enc HTTP/1.1\r\nHost: x\r\nAccept-Encoding: ")
                                                + std::string(accept) + "\r\nConnection: close\r\n\r\n");
        return test_common::raw_header(raw, "Content-Encoding");
    };

    // 无 q 参数快路径：按声明顺序选首个支持的编码，跳过 identity 与未知编码。
    REQUIRE(encoding_for("identity, deflate, gzip") == "deflate");
    REQUIRE(encoding_for("br, gzip") == "br");
    // 含 q 参数回退完整解析：按 q 值择优，q=0 排除。
    REQUIRE(encoding_for("gzip;q=0.1, deflate;q=0.9") == "deflate");
    REQUIRE(encoding_for("gzip;q=0, deflate;q=0.5") == "deflate");
    REQUIRE(encoding_for("identity").empty());
}

// 回归：HEAD + multipart/byteranges。file_source 在多段 Range 时报不出长度（帧开销未计入），
// 于是旧实现落进 prepare_payload() 的"无 body"兜底写成 Content-Length: 0 —— 而 GET 实际
// 返回的是一份 multipart 文档，报 0 等于断言资源为空。HEAD 只写头后不再丢 source，
// 分帧与 GET 一致（chunked），头之后也没有终止块。
TEST_CASE("response: HEAD headers match GET when the body length is unknown", "[response]")
{
    auto tmp_path = std::filesystem::temp_directory_path() / "httplib_test_head_mr.txt";
    {
        std::ofstream f(tmp_path, std::ios::binary);
        f << "0123456789";
    }

    {
        test_common::test_scaffold sc;
        auto handler = [&](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_file_content(tmp_path, req.base()); };
        sc.server.router().set_http_handler<httplib::http::method::get>("/head-mr", handler);
        sc.server.router().set_http_handler<httplib::http::method::head>("/head-mr", handler);
        sc.start();

        auto head = test_common::raw_request(sc.endpoint,
                                             "HEAD /head-mr HTTP/1.1\r\nHost: x\r\n"
                                             "Range: bytes=0-2,5-7\r\nConnection: close\r\n\r\n");
        auto get = test_common::raw_request(sc.endpoint,
                                            "GET /head-mr HTTP/1.1\r\nHost: x\r\n"
                                            "Range: bytes=0-2,5-7\r\nConnection: close\r\n\r\n");

        // 关键断言：不得谎报 Content-Length: 0。
        REQUIRE(test_common::raw_header(head, "Content-Length").empty());
        // 长度未知时与 GET 同分帧。
        REQUIRE(test_common::raw_header(head, "Transfer-Encoding") == "chunked");
        REQUIRE(test_common::raw_header(get, "Transfer-Encoding") == "chunked");
        // 头之后零字节：这次连终止块都没有，长度未知不再是代价。
        REQUIRE(head.size() == head.find("\r\n\r\n") + 4);
        // 同一个 GET 必须真的带出 multipart 文档，证明那个 0 确实是谎报。
        REQUIRE(get.size() > get.find("\r\n\r\n") + 4);
        REQUIRE(test_common::raw_header(get, "Content-Type").starts_with("multipart/byteranges"));
    }
    // server 已停止，file_source 释放后再删文件；否则 Windows 会因文件仍被占用抛异常。
    std::filesystem::remove(tmp_path);
}

// 回归：HEAD 应回显 GET 会发的 Content-Length，只是不发 body。
// 旧实现 HEAD 走 writer.reset()，而 reset() 会丢掉"由本对象替上一个 body 算出的"
// Content-Length，于是 HEAD 退化成 Content-Length: 0 —— 相当于断言资源为空，
// 与 GET 实际返回的长度矛盾。改用 discard_body()：只丢 body，保留头。
TEST_CASE("response: HEAD echoes the Content-Length GET would send", "[response]")
{
    test_common::test_scaffold sc;
    auto handler = [](httplib::server::request&, httplib::server::response& resp)
    { resp.set_string_content(std::string(1234, 'a'), "application/octet-stream"sv); };
    sc.server.router().set_http_handler<httplib::http::method::get>("/echo-len", handler);
    sc.server.router().set_http_handler<httplib::http::method::head>("/echo-len", handler);
    sc.start();

    auto get = test_common::raw_request(sc.endpoint, "GET /echo-len HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    auto head
        = test_common::raw_request(sc.endpoint, "HEAD /echo-len HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");

    REQUIRE(test_common::raw_header(get, "Content-Length") == "1234");
    // 关键断言：HEAD 与 GET 的 Content-Length 必须一致（旧实现是 "0"）。
    REQUIRE(test_common::raw_header(head, "Content-Length") == "1234");

    // HEAD 不得发 body：头之后必须再无字节。
    REQUIRE(head.size() == head.find("\r\n\r\n") + 4);
    // GET 的 body 必须完整：恰好 1234 字节。
    REQUIRE(get.size() == get.find("\r\n\r\n") + 4 + 1234);
}

// 回归：显式空 body（HEAD / 204）的类型化访问器应返回空值，而不是抛 std::bad_variant_access。
// 空 body 的 state 是 empty_tag（不是 std::string），旧实现直接 std::get<std::string> 必抛，
// 于是"检查 HEAD 没有 body"这种最自然的写法反而炸掉。
TEST_CASE("response: bodyless response accessors return empty instead of throwing", "[response][bodyless]")
{
    run(
        [](auto& server)
        {
            auto handler = [](httplib::server::request&, httplib::server::response& resp)
            { resp.set_string_content(std::string(8, 'a'), "application/octet-stream"sv); };
            server.router().template set_http_handler<httplib::http::method::get>("/bodyless", handler);
            server.router().template set_http_handler<httplib::http::method::head>("/bodyless", handler);
            server.router().template set_http_handler<httplib::http::method::get>(
                "/no-content",
                [](httplib::server::request&, httplib::server::response& resp)
                { resp.set_empty_content(httplib::http::status::no_content); });
        },
        [](auto& client) -> net::awaitable<void>
        {
            // HEAD：无 body。
            auto head = UNWRAP(co_await client.async_head("/bodyless"));
            REQUIRE(head.type() == httplib::body_type::empty);
            REQUIRE(head.as_string().empty());
            REQUIRE(head.as_json().is_null());

            // 204 同理。
            auto nc = UNWRAP(co_await client.async_get("/no-content"));
            REQUIRE(nc.type() == httplib::body_type::empty);
            REQUIRE(nc.as_string().empty());
            REQUIRE(nc.as_form_urlencoded().empty());
        });
}

// 同一缺陷在 server 侧：无 body 的 GET 请求 state 也是 empty_tag，
// req.as_string() 旧实现抛异常（在 handler 里抛 → 500）。
TEST_CASE("request: as_string on a bodyless request returns empty instead of throwing", "[request][bodyless]")
{
    run(
        [](auto& server)
        {
            server.router().template set_http_handler<httplib::http::method::get>(
                "/no-body",
                [](httplib::server::request& req, httplib::server::response& resp)
                {
                    // 不抛才算走到这里；抛出的话整个请求会 500，下面的断言自然失败。
                    resp.set_string_content(std::string_view(req.as_string().empty() ? "empty" : "nonempty"),
                                            "application/octet-stream"sv);
                });
        },
        [](auto& client) -> net::awaitable<void>
        {
            auto resp = UNWRAP(co_await client.async_get("/no-body"));
            REQUIRE(resp.result() == httplib::http::status::ok);
            REQUIRE(resp.as_string() == "empty");
        });
}

// 回归：空的（未绑定底层流的）response 读取时必须返回模块错误码，
// 而不是借用 errc::bad_file_descriptor —— 后者描述的是坏文件描述符，语义不符。
TEST_CASE("response: empty response reports not_initialized", "[response]")
{
    httplib::client::response resp; // impl_ 为空：没有任何底层流
    boost::system::error_code ec;
    std::array<char, 8> buf {};

    net::io_context ioc;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto n = co_await resp.read_some_body(net::buffer(buf), ec);
            REQUIRE(n == 0);
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE(ec == httplib::client::make_error_code(httplib::client::error::not_initialized));
}

// 回归：默认构造/移出的 client::response 是显式空状态（impl_ 为空），
// 所有查询成员必须有定义行为，不能解引用空 impl_。
TEST_CASE("response: default-constructed response has defined behaviour", "[response]")
{
    httplib::client::response resp;

    REQUIRE_FALSE(resp.valid());
    CHECK(resp.result() == httplib::http::status::unknown);
    CHECK(resp.result_int() == 0u);
    CHECK(resp["X-Test"].empty());
    CHECK(resp[httplib::http::field::content_type].empty());
    CHECK_FALSE(resp.has("X-Test"));
    CHECK_FALSE(resp.has(httplib::http::field::content_type));
    CHECK(resp.count("X-Test") == 0);
    CHECK(resp.headers().empty());
    CHECK(resp.base().empty());
    CHECK_FALSE(resp.content_length().has_value());
    CHECK(resp.type() == httplib::body_type::none);
    CHECK(resp.is_body_done());

    REQUIRE_THROWS_AS(resp.at("X-Test"), std::out_of_range);
    REQUIRE_THROWS_AS(resp.as_string(), boost::system::system_error);
    REQUIRE_THROWS_AS(resp.as_json(), boost::system::system_error);
    REQUIRE_THROWS_AS(resp.as_form_data(), boost::system::system_error);
    REQUIRE_THROWS_AS(resp.as_form_urlencoded(), boost::system::system_error);
    REQUIRE_THROWS_AS(resp.create_sse_reader(), boost::system::system_error);
    REQUIRE_THROWS_AS(resp.create_ndjson_reader(), boost::system::system_error);

    // 移出后同样不得解引用空 impl_（源与目标都是空状态）。
    auto moved = std::move(resp);
    REQUIRE_FALSE(moved.valid());
    REQUIRE_FALSE(resp.valid());
    CHECK(moved.result() == httplib::http::status::unknown);
    CHECK(resp.result() == httplib::http::status::unknown);
    CHECK(resp.headers().empty());
    CHECK(resp.is_body_done());
}

// 空响应的异步读取入口统一以 not_initialized 收口，而不是崩在空 impl_ 上。
TEST_CASE("response: empty response async readers report not_initialized", "[response]")
{
    httplib::client::response resp;
    auto const expected = httplib::client::make_error_code(httplib::client::error::not_initialized);

    net::io_context ioc;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            boost::system::error_code body_ec;
            co_await resp.read_body(body_ec);
            CHECK(body_ec == expected);

            boost::system::error_code file_ec;
            co_await resp.read_to_file("empty-response-should-not-exist.txt", file_ec);
            CHECK(file_ec == expected);

            boost::system::error_code text_ec;
            co_await resp.read_string(text_ec);
            CHECK(text_ec == expected);

            boost::system::error_code json_ec;
            co_await resp.read_json(json_ec);
            CHECK(json_ec == expected);
        },
        net::use_future);
    ioc.run();
    fut.get();
}
