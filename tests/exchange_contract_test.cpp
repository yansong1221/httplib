#include "common.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/stream_writer.hpp"
#include "server/core/dispatcher.hpp"
#include "server/core/exchange.hpp"
#include "server/core/server_context.hpp"
#include "server/request_impl.hpp"
#include "server/response_impl.hpp"
#include "server/router_impl.h"
#include <algorithm>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cstring>
#include <memory_resource>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace net = httplib::net;
using httplib::http::field;
using httplib::http::method;
using httplib::http::status;

namespace
{
    /// 协议无关的假异步交换：每个语义读写操作都通过 post 真实挂起一次，
    /// 模拟 HTTP/2、HTTP/3 等纯异步协议前端。
    class fake_exchange : public httplib::server::http_exchange
    {
      public:
        struct head_record
        {
            status result;
            unsigned version;
            bool headers_only;
            bool keep_alive;
            bool chunked;
            std::string content_type;
            std::string content_length;
        };

        struct body_record
        {
            std::string data;
            bool more;
        };

        explicit fake_exchange(net::any_io_executor ex) : executor_(std::move(ex)) {}

        net::any_io_executor
        executor() const noexcept override
        {
            return executor_;
        }

        httplib::server::trusted_proxies const*
        get_trusted_proxies() const override
        {
            return nullptr;
        }

        httplib::http::request_message&
        request_message() override
        {
            return request_msg_;
        }

        httplib::http::request_message const&
        request_message() const override
        {
            return request_msg_;
        }

        std::optional<std::uint64_t>
        request_content_length() const override
        {
            return request_content_length_;
        }

        bool
        request_body_done() const override
        {
            return body_pos_ >= request_body_.size();
        }

        net::awaitable<std::size_t>
        read_request_body(net::mutable_buffer buf, boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++read_calls;
            events.push_back("read");
            if (read_error)
            {
                ec = read_error;
                co_return 0;
            }
            auto const remaining = request_body_.size() - body_pos_;
            if (remaining == 0)
            {
                ec.clear();
                co_return 0;
            }
            auto const limit = max_read_chunk == 0 ? remaining : max_read_chunk;
            auto const n = std::min({ buf.size(), remaining, limit });
            if (n != 0)
            {
                std::memcpy(buf.data(), request_body_.data() + body_pos_, n);
            }
            body_pos_ += n;
            ec.clear();
            co_return n;
        }

        net::awaitable<void>
        write_response_head(httplib::http::response_message& msg,
                            bool headers_only,
                            boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            events.push_back("head");
            if (head_error)
            {
                ec = head_error;
                co_return;
            }
            heads.push_back(head_record {
                msg.result(),
                msg.version(),
                headers_only,
                msg.keep_alive(),
                msg.chunked(),
                std::string(msg[field::content_type]),
                std::string(msg[field::content_length]),
            });
            ec.clear();
        }

        net::awaitable<void>
        write_response_body(net::const_buffer data, bool more, boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            events.push_back("body");
            if (body_error)
            {
                ec = body_error;
                co_return;
            }
            body_record record;
            if (data.size() != 0)
            {
                record.data.assign(static_cast<char const*>(data.data()), data.size());
            }
            record.more = more;
            bodies.push_back(std::move(record));
            ec.clear();
        }

        // http_exchange 只暴露语义异步读写，不存在同步写钩子。

        httplib::http::request_message request_msg_;
        std::string request_body_;
        std::size_t body_pos_ = 0;
        std::optional<std::uint64_t> request_content_length_;
        std::size_t max_read_chunk = 0;
        boost::system::error_code read_error;
        boost::system::error_code head_error;
        boost::system::error_code body_error;
        std::size_t read_calls = 0;
        std::vector<head_record> heads;
        std::vector<body_record> bodies;
        std::vector<std::string> events;

      private:
        net::any_io_executor executor_;
    };

    template <typename Fn>
    void
    run_coro(Fn&& fn)
    {
        net::io_context ioc;
        auto fut = net::co_spawn(ioc.get_executor(), std::forward<Fn>(fn), net::use_future);
        ioc.run();
        fut.get();
    }

    std::shared_ptr<fake_exchange>
    make_fake(net::any_io_executor ex, method m, std::string target, std::string body = {})
    {
        auto fake = std::make_shared<fake_exchange>(std::move(ex));
        fake->request_msg_.method(m);
        fake->request_msg_.target(target);
        fake->request_msg_.version(11);
        if (!body.empty())
        {
            fake->request_msg_.set(field::content_length, std::to_string(body.size()));
            fake->request_content_length_ = body.size();
            fake->request_body_ = std::move(body);
        }
        return fake;
    }

    httplib::tcp::endpoint
    loopback_endpoint()
    {
        return httplib::tcp::endpoint { net::ip::make_address("127.0.0.1"), 12345 };
    }

    std::unique_ptr<httplib::server::server_context>
    make_context(std::shared_ptr<httplib::server::router_impl> router)
    {
        auto ctx = std::make_unique<httplib::server::server_context>(std::move(router));
        ctx->set_logger(
            std::make_shared<spdlog::logger>("exchange-contract", std::make_shared<spdlog::sinks::null_sink_mt>()));
        return ctx;
    }

    /// 模拟协议前端在 dispatcher 之外收口响应：HTTP/1 的 session、HTTP/2/3 流各自
    /// 以自己的方式把 response 编码上线；这里只验证业务侧的语义写入契约。
    net::awaitable<boost::system::error_code>
    write_response(httplib::server::request const& req, httplib::server::response& resp)
    {
        auto& impl = get_impl(resp);
        if (impl.stream_incomplete())
        {
            resp.keep_alive(false);
        }
        if (impl.header_sent())
        {
            co_return boost::system::error_code {};
        }
        co_return co_await impl.writer().write_message_coalesced(req.method() == method::head);
    }

    std::size_t
    event_index(fake_exchange const& fake, std::string_view event)
    {
        auto iter = std::find(fake.events.begin(), fake.events.end(), event);
        return static_cast<std::size_t>(std::distance(fake.events.begin(), iter));
    }
} // namespace

TEST_CASE("Exchange contract: non-lazy body materializes before handler and async response writes", "[exchange]")
{
    run_coro(
        [&]() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            auto fake = make_fake(ex, method::post, "/echo", "hello-body");
            fake->request_msg_.set(field::content_type, "text/plain");
            fake->max_read_chunk = 4; // 强制多次语义读取

            auto router = std::make_shared<httplib::server::router_impl>();
            std::string seen_body;
            httplib::body_type seen_type = httplib::body_type::none;
            bool handler_called = false;
            router->set_http_handler_impl(
                method::post,
                "/echo",
                [&](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    handler_called = true;
                    fake->events.push_back("handler");
                    seen_type = req.type();
                    seen_body = req.as_string();
                    resp.set_string_content(std::string("ok-reply"), "text/plain");
                    co_return;
                },
                false);

            auto ctx = make_context(router);
            httplib::server::dispatcher dispatcher(*ctx);
            std::pmr::monotonic_buffer_resource arena;
            auto ep = loopback_endpoint();
            auto req = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
            auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

            auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
            REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
            REQUIRE(dispatch_result.executed);
            REQUIRE(handler_called);
            REQUIRE(seen_type == httplib::body_type::string);
            REQUIRE(seen_body == "hello-body");
            REQUIRE(fake->body_pos_ == fake->request_body_.size());
            REQUIRE(fake->read_calls > 1);

            // 体读取必须发生在 handler 之前，而响应尚未写出。
            REQUIRE(fake->events.front() == "read");
            REQUIRE(event_index(*fake, "read") < event_index(*fake, "handler"));
            REQUIRE(fake->heads.empty());
            REQUIRE(fake->bodies.empty());

            // 假异步前端没有同步写概念；写响应完全经由语义异步接口。
            auto write_ec = co_await write_response(req, resp);
            REQUIRE_FALSE(write_ec);
            REQUIRE(fake->heads.size() == 1);
            REQUIRE(fake->heads[0].result == status::ok);
            REQUIRE(fake->heads[0].version == 11);
            REQUIRE_FALSE(fake->heads[0].headers_only);
            REQUIRE(fake->heads[0].keep_alive);
            REQUIRE(fake->heads[0].content_type == "text/plain");
            REQUIRE(fake->heads[0].content_length == "8");
            REQUIRE(fake->bodies.size() == 1);
            REQUIRE(fake->bodies[0].data == "ok-reply");
            REQUIRE_FALSE(fake->bodies[0].more);
            REQUIRE(get_impl(resp).header_sent());
            REQUIRE(get_impl(resp).body_done());
            REQUIRE(resp.keep_alive());

            co_return;
        });
}

TEST_CASE("Exchange contract: lazy partial body disables keep-alive, full body keeps it", "[exchange]")
{
    SECTION("partial body read")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::post, "/lazy", "abcdef");
                fake->request_msg_.set(field::content_type, "text/plain");
                fake->max_read_chunk = 2;

                auto router = std::make_shared<httplib::server::router_impl>();
                std::string seen;
                router->set_http_handler_impl(
                    method::post,
                    "/lazy",
                    [&](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        char buf[2] = {};
                        boost::system::error_code ec;
                        auto const n = co_await req.read_some_body(net::buffer(buf), ec);
                        REQUIRE_FALSE(ec);
                        REQUIRE(n == 2);
                        seen.assign(buf, n);
                        resp.set_string_content(std::string("partial"), "text/plain");
                        co_return;
                    },
                    true);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(dispatch_result.executed);
                REQUIRE(seen == "ab");
                REQUIRE(fake->read_calls == 1);
                REQUIRE_FALSE(req.is_body_done());
                REQUIRE_FALSE(resp.keep_alive());

                auto write_ec = co_await write_response(req, resp);
                REQUIRE_FALSE(write_ec);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE_FALSE(fake->heads[0].keep_alive);
                co_return;
            });
    }

    SECTION("body consumed to end")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::post, "/lazy-full", "abcdef");
                fake->request_msg_.set(field::content_type, "text/plain");
                fake->max_read_chunk = 2;

                auto router = std::make_shared<httplib::server::router_impl>();
                std::string seen;
                router->set_http_handler_impl(
                    method::post,
                    "/lazy-full",
                    [&](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        char buf[4] = {};
                        for (;;)
                        {
                            boost::system::error_code ec;
                            auto const n = co_await req.read_some_body(net::buffer(buf), ec);
                            REQUIRE_FALSE(ec);
                            if (n == 0)
                            {
                                break;
                            }
                            seen.append(buf, n);
                        }
                        resp.set_string_content(std::string("full"), "text/plain");
                        co_return;
                    },
                    true);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(seen == "abcdef");
                REQUIRE(req.is_body_done());
                REQUIRE(resp.keep_alive());

                auto write_ec = co_await write_response(req, resp);
                REQUIRE_FALSE(write_ec);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->heads[0].keep_alive);
                co_return;
            });
    }
}

TEST_CASE("Exchange contract: streaming response writes header and chunks through semantic interface", "[exchange]")
{
    SECTION("complete stream")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::get, "/stream");

                auto router = std::make_shared<httplib::server::router_impl>();
                router->set_http_handler_impl(
                    method::get,
                    "/stream",
                    [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        auto writer = resp.create_stream_writer();
                        httplib::headers headers;
                        headers.set(field::content_type, "text/event-stream");
                        boost::system::error_code ec;
                        co_await writer->write_header(status::ok, headers, ec);
                        REQUIRE_FALSE(ec);
                        co_await writer->write_body(net::buffer("chunk-1", 7), true, ec);
                        REQUIRE_FALSE(ec);
                        co_await writer->write_body(net::buffer("chunk-2", 7), false, ec);
                        REQUIRE_FALSE(ec);
                        co_return;
                    },
                    false);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(dispatch_result.executed);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->heads[0].result == status::ok);
                REQUIRE_FALSE(fake->heads[0].headers_only);
                REQUIRE(fake->heads[0].chunked);
                REQUIRE(fake->heads[0].content_type == "text/event-stream");
                REQUIRE(fake->bodies.size() == 2);
                REQUIRE(fake->bodies[0].data == "chunk-1");
                REQUIRE(fake->bodies[0].more);
                REQUIRE(fake->bodies[1].data == "chunk-2");
                REQUIRE_FALSE(fake->bodies[1].more);
                REQUIRE_FALSE(get_impl(resp).stream_incomplete());

                auto write_ec = co_await write_response(req, resp);
                REQUIRE_FALSE(write_ec);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->bodies.size() == 2);
                REQUIRE(resp.keep_alive());
                co_return;
            });
    }

    SECTION("incomplete stream closes keep-alive without extra writes")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::get, "/stream-open");

                auto router = std::make_shared<httplib::server::router_impl>();
                router->set_http_handler_impl(
                    method::get,
                    "/stream-open",
                    [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        auto writer = resp.create_stream_writer();
                        boost::system::error_code ec;
                        co_await writer->write_header(status::ok, {}, ec);
                        REQUIRE_FALSE(ec);
                        co_await writer->write_body(net::buffer("open", 4), true, ec);
                        REQUIRE_FALSE(ec);
                        co_return;
                    },
                    false);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(get_impl(resp).stream_incomplete());
                REQUIRE(fake->bodies.size() == 1);
                REQUIRE(fake->bodies[0].more);

                auto write_ec = co_await write_response(req, resp);
                REQUIRE_FALSE(write_ec);
                REQUIRE_FALSE(resp.keep_alive());
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->bodies.size() == 1);
                co_return;
            });
    }
}

TEST_CASE("Exchange contract: handler exception yields 500 keep-alive off response", "[exchange]")
{
    run_coro(
        [&]() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            auto fake = make_fake(ex, method::get, "/boom");

            auto router = std::make_shared<httplib::server::router_impl>();
            router->set_http_handler_impl(
                method::get,
                "/boom",
                [](httplib::server::request&, httplib::server::response&) -> net::awaitable<void>
                { throw std::runtime_error("boom"); },
                false);

            auto ctx = make_context(router);
            httplib::server::dispatcher dispatcher(*ctx);
            std::pmr::monotonic_buffer_resource arena;
            auto ep = loopback_endpoint();
            auto req = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
            auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

            auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
            REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
            REQUIRE(resp.result() == status::internal_server_error);
            REQUIRE_FALSE(resp.keep_alive());
            REQUIRE_FALSE(get_impl(resp).header_sent());
            REQUIRE(fake->heads.empty());

            auto write_ec = co_await write_response(req, resp);
            REQUIRE_FALSE(write_ec);
            REQUIRE(fake->heads.size() == 1);
            REQUIRE(fake->heads[0].result == status::internal_server_error);
            REQUIRE_FALSE(fake->heads[0].keep_alive);
            REQUIRE(fake->bodies.size() == 1);
            REQUIRE_FALSE(fake->bodies[0].more);
            REQUIRE(fake->bodies[0].data.find("500") != std::string::npos);
            co_return;
        });
}

TEST_CASE("Exchange contract: transport failures and canceled writes propagate errors", "[exchange]")
{
    SECTION("request body read failure returns transport_failed before handler")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::post, "/echo", "payload");
                fake->read_error = net::error::connection_reset;

                auto router = std::make_shared<httplib::server::router_impl>();
                bool handler_called = false;
                router->set_http_handler_impl(
                    method::post,
                    "/echo",
                    [&](httplib::server::request&, httplib::server::response&) -> net::awaitable<void>
                    {
                        handler_called = true;
                        co_return;
                    },
                    false);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::transport_failed);
                REQUIRE_FALSE(handler_called);
                REQUIRE(fake->heads.empty());
                REQUIRE(fake->bodies.empty());
                co_return;
            });
    }

    SECTION("response body write failure marks keep-alive off")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::get, "/fail-body");

                auto router = std::make_shared<httplib::server::router_impl>();
                router->set_http_handler_impl(
                    method::get,
                    "/fail-body",
                    [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        resp.set_string_content(std::string("reply"), "text/plain");
                        co_return;
                    },
                    false);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(dispatch_result.executed);

                fake->body_error = net::error::operation_aborted;
                auto write_ec = co_await write_response(req, resp);
                REQUIRE(write_ec == net::error::operation_aborted);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->bodies.empty());
                REQUIRE(get_impl(resp).header_sent());
                REQUIRE_FALSE(get_impl(resp).body_done());
                REQUIRE_FALSE(resp.keep_alive());
                co_return;
            });
    }

    SECTION("stream body cancellation is returned to handler and closes keep-alive")
    {
        run_coro(
            [&]() -> net::awaitable<void>
            {
                auto ex = co_await net::this_coro::executor;
                auto fake = make_fake(ex, method::get, "/stream-cancel");
                fake->body_error = net::error::operation_aborted;

                auto router = std::make_shared<httplib::server::router_impl>();
                boost::system::error_code observed_ec;
                router->set_http_handler_impl(
                    method::get,
                    "/stream-cancel",
                    [&](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                    {
                        auto writer = resp.create_stream_writer();
                        boost::system::error_code ec;
                        co_await writer->write_header(status::ok, {}, ec);
                        REQUIRE_FALSE(ec);
                        co_await writer->write_body(net::buffer("x", 1), false, ec);
                        observed_ec = ec;
                        co_return;
                    },
                    false);

                auto ctx = make_context(router);
                httplib::server::dispatcher dispatcher(*ctx);
                std::pmr::monotonic_buffer_resource arena;
                auto ep = loopback_endpoint();
                auto req
                    = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
                auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

                auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
                REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
                REQUIRE(observed_ec == net::error::operation_aborted);
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->bodies.empty());
                REQUIRE(get_impl(resp).stream_incomplete());

                auto write_ec = co_await write_response(req, resp);
                REQUIRE_FALSE(write_ec);
                REQUIRE_FALSE(resp.keep_alive());
                REQUIRE(fake->heads.size() == 1);
                REQUIRE(fake->bodies.empty());
                co_return;
            });
    }
}

TEST_CASE("Exchange contract: 100-continue is written before body read", "[exchange]")
{
    run_coro(
        [&]() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            auto fake = make_fake(ex, method::post, "/expect", "body-data");
            fake->request_msg_.set(field::content_type, "text/plain");
            fake->request_msg_.set(field::expect, "100-continue");

            auto router = std::make_shared<httplib::server::router_impl>();
            std::string seen;
            router->set_http_handler_impl(
                method::post,
                "/expect",
                [&](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
                {
                    fake->events.push_back("handler");
                    seen = req.as_string();
                    resp.set_string_content(std::string("done"), "text/plain");
                    co_return;
                },
                false);

            auto ctx = make_context(router);
            httplib::server::dispatcher dispatcher(*ctx);
            std::pmr::monotonic_buffer_resource arena;
            auto ep = loopback_endpoint();
            auto req = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
            auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

            auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
            REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
            REQUIRE(dispatch_result.executed);
            REQUIRE(seen == "body-data");
            REQUIRE(fake->heads.size() == 1);
            REQUIRE(fake->heads[0].result == status::continue_);
            REQUIRE_FALSE(fake->heads[0].headers_only);
            REQUIRE(fake->bodies.size() == 1);
            REQUIRE(fake->bodies[0].data.empty());
            REQUIRE_FALSE(fake->bodies[0].more);
            REQUIRE(event_index(*fake, "head") < event_index(*fake, "read"));
            REQUIRE(event_index(*fake, "read") < event_index(*fake, "handler"));

            auto write_ec = co_await write_response(req, resp);
            REQUIRE_FALSE(write_ec);
            REQUIRE(fake->heads.size() == 2);
            REQUIRE(fake->heads[1].result == status::ok);
            REQUIRE(fake->bodies.size() == 2);
            REQUIRE(fake->bodies[1].data == "done");
            REQUIRE_FALSE(fake->bodies[1].more);
            co_return;
        });
}

TEST_CASE("Exchange contract: HEAD writes headers only with GET framing", "[exchange]")
{
    run_coro(
        [&]() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            auto fake = make_fake(ex, method::head, "/head");

            auto router = std::make_shared<httplib::server::router_impl>();
            router->set_http_handler_impl(
                method::head,
                "/head",
                [](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
                {
                    resp.set_string_content(std::string("hello"), "text/plain");
                    co_return;
                },
                false);

            auto ctx = make_context(router);
            httplib::server::dispatcher dispatcher(*ctx);
            std::pmr::monotonic_buffer_resource arena;
            auto ep = loopback_endpoint();
            auto req = httplib::server::request::impl::make_request(fake, ep, ep, false, &arena, 1024 * 1024, nullptr);
            auto resp = httplib::server::response::impl::create(11, true, fake, &arena);

            auto dispatch_result = co_await dispatcher.dispatch(fake, req, resp);
            REQUIRE(dispatch_result.state == httplib::server::dispatcher::status::completed);
            REQUIRE(dispatch_result.executed);

            auto write_ec = co_await write_response(req, resp);
            REQUIRE_FALSE(write_ec);
            REQUIRE(fake->heads.size() == 1);
            REQUIRE(fake->heads[0].result == status::ok);
            REQUIRE(fake->heads[0].headers_only);
            REQUIRE(fake->heads[0].content_type == "text/plain");
            REQUIRE(fake->heads[0].content_length == "5");
            REQUIRE(fake->bodies.empty());
            REQUIRE(get_impl(resp).header_sent());
            REQUIRE(resp.keep_alive());
            co_return;
        });
}
