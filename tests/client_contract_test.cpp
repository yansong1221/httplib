#include "client/core/config.hpp"
#include "client/core/frontend.hpp"
#include "client/core/retry.hpp"
#include "client/lazy_request_impl.hpp"
#include "client/request_impl.h"
#include "client/response_impl.h"
#include "common.hpp"
#include "httplib/client/error.hpp"
#include "httplib/url/url.hpp"
#include <algorithm>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/error_code.hpp>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace net = httplib::net;
using httplib::http::field;
using httplib::http::method;
using httplib::http::status;

namespace
{
    class fake_frontend;

    /// 协议无关的假异步交换：每个语义操作都真实异步挂起一次，模拟
    /// HTTP/2、HTTP/3 等纯异步前端，不依赖真实 socket / parser / serializer。
    class fake_exchange : public httplib::client::client_exchange
    {
      public:
        struct head_record
        {
            method m;
            std::string target;
            unsigned version;
            bool headers_only;
            bool chunked;
            bool keep_alive;
            std::string host;
        };

        struct body_record
        {
            std::string data;
            bool more;
        };

        explicit fake_exchange(net::any_io_executor ex) : executor_(std::move(ex)) {}

        void
        bind_frontend(std::weak_ptr<fake_frontend> frontend)
        {
            frontend_ = std::move(frontend);
        }

        void
        set_write_token(void const* token)
        {
            write_token_ = token;
        }

        void
        set_response(std::string body, std::optional<std::uint64_t> content_length, status result = status::ok)
        {
            response_ = httplib::http::response_message {};
            response_.result(result);
            if (content_length)
            {
                response_.content_length(*content_length);
            }
            response_content_length_ = content_length;
            response_body_ = std::move(body);
            response_pos_ = 0;
            response_done_ = response_body_.empty();
        }

        net::any_io_executor
        executor() const noexcept override
        {
            return executor_;
        }

        net::awaitable<void>
        write_request_head(httplib::http::request_message& msg,
                           bool headers_only,
                           boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++write_head_calls;
            events.push_back("write_head");
            if (head_failures_remaining > 0)
            {
                --head_failures_remaining;
                ec = head_failure;
                co_return;
            }
            ec.clear();
            request_heads.push_back(head_record {
                msg.method(),
                std::string(msg.target()),
                msg.version(),
                headers_only,
                msg.chunked(),
                msg.keep_alive(),
                std::string(msg[field::host]),
            });
        }

        net::awaitable<void>
        write_request_body(net::const_buffer data, bool more, boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++write_body_calls;
            events.push_back("write_body");
            if (body_failures_remaining > 0)
            {
                --body_failures_remaining;
                ec = body_failure;
                co_return;
            }
            ec.clear();
            body_record record;
            if (data.size() != 0)
            {
                record.data.assign(static_cast<char const*>(data.data()), data.size());
            }
            record.more = more;
            request_bodies.push_back(std::move(record));
        }

        void
        reset_request_writer() noexcept override
        {
            ++reset_request_writer_calls;
        }

        net::awaitable<void>
        read_response_head(method /*method*/, boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++read_head_calls;
            events.push_back("read_head");
            if (read_head_error)
            {
                ec = read_head_error;
                co_return;
            }
            ec.clear();
        }

        httplib::http::response_message&
        response_message() override
        {
            return response_;
        }

        httplib::http::response_message const&
        response_message() const override
        {
            return response_;
        }

        std::optional<std::uint64_t>
        response_content_length() const override
        {
            return response_content_length_;
        }

        bool
        response_body_done() const override
        {
            return response_done_;
        }

        net::awaitable<std::size_t>
        read_response_body(net::mutable_buffer buf, boost::system::error_code& ec) override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++read_body_calls;
            if (read_body_error)
            {
                ec = read_body_error;
                co_return 0;
            }
            ec.clear();
            if (response_pos_ >= response_body_.size())
            {
                response_done_ = true;
                co_return 0;
            }
            auto const remaining = response_body_.size() - response_pos_;
            auto const limit = max_read_chunk == 0 ? remaining : max_read_chunk;
            auto const n = (std::min)({ buf.size(), remaining, limit });
            if (n != 0)
            {
                std::memcpy(buf.data(), response_body_.data() + response_pos_, n);
            }
            response_pos_ += n;
            if (response_pos_ == response_body_.size())
            {
                response_done_ = true;
            }
            co_return n;
        }

        net::awaitable<void>
        reset_for_retry() override
        {
            co_await net::post(executor_, net::use_awaitable);
            ++reset_for_retry_calls;
        }

        void cancel() noexcept override;

        void release_request() noexcept override;

        void attach_response(std::shared_ptr<void> response_token) override;

        void finish_response() noexcept override;

        std::string response_body_;
        std::size_t response_pos_ = 0;
        bool response_done_ = true;
        std::optional<std::uint64_t> response_content_length_;
        std::size_t max_read_chunk = 0;
        boost::system::error_code read_head_error;
        boost::system::error_code read_body_error;

        int head_failures_remaining = 0;
        int body_failures_remaining = 0;
        boost::system::error_code head_failure;
        boost::system::error_code body_failure;

        std::size_t write_head_calls = 0;
        std::size_t write_body_calls = 0;
        std::size_t read_head_calls = 0;
        std::size_t read_body_calls = 0;
        std::size_t reset_request_writer_calls = 0;
        std::size_t reset_for_retry_calls = 0;
        std::size_t cancel_calls = 0;
        std::size_t release_request_calls = 0;
        std::size_t attach_response_calls = 0;
        std::size_t finish_response_calls = 0;

        std::vector<head_record> request_heads;
        std::vector<body_record> request_bodies;
        std::vector<std::string> events;

      private:
        net::any_io_executor executor_;
        std::weak_ptr<fake_frontend> frontend_;
        httplib::http::response_message response_;
        void const* write_token_ = nullptr;
        void const* read_token_ = nullptr;
    };

    /// 协议无关的假前端：只维护单飞槽位与 writer 存活计数，用于验证业务层
    /// （request / response / lazy_request）与协议前端之间的契约。
    class fake_frontend
        : public httplib::client::client_frontend
        , public std::enable_shared_from_this<fake_frontend>
    {
      public:
        fake_frontend(net::any_io_executor ex,
                      std::string host = "example.test",
                      uint16_t port = 80,
                      httplib::url::scheme s = httplib::url::scheme::plain)
            : ex_(std::move(ex))
            , config_(std::make_shared<httplib::client::client_config>())
            , host_(std::move(host))
            , host_value_(httplib::url::make_host_value(host_, port, s))
            , port_(port)
            , scheme_(s)
        {
            config_->set_logger(
                std::make_shared<spdlog::logger>("client-contract", std::make_shared<spdlog::sinks::null_sink_mt>()));
        }

        net::any_io_executor
        executor() const noexcept override
        {
            return ex_;
        }

        std::shared_ptr<httplib::client::client_config> const&
        config() const noexcept override
        {
            return config_;
        }

        std::string_view
        host() const noexcept override
        {
            return host_;
        }

        std::string_view
        host_value() const noexcept override
        {
            return host_value_;
        }

        uint16_t
        port() const noexcept override
        {
            return port_;
        }

        httplib::url::scheme
        scheme() const noexcept override
        {
            return scheme_;
        }

        bool
        is_open() const override
        {
            return open_;
        }

        bool
        has_active_session() const override
        {
            return live_writers != 0 || !write_slot_.expired() || !read_slot_.expired();
        }

        net::awaitable<bool>
        async_is_alive() const override
        {
            co_return open_;
        }

        net::awaitable<void>
        async_close() override
        {
            open_ = false;
            co_return;
        }

        std::future<void>
        close() override
        {
            open_ = false;
            std::promise<void> p;
            p.set_value();
            return p.get_future();
        }

        void
        apply_rate_limits() const override
        {
        }

        void
        add_writer() noexcept override
        {
            ++live_writers;
        }

        void
        remove_writer() noexcept override
        {
            --live_writers;
        }

        net::awaitable<std::shared_ptr<httplib::client::client_exchange>>
        begin_exchange(std::shared_ptr<void> writer_token, boost::system::error_code& ec) override
        {
            ec.clear();
            if (!write_slot_.expired() || !read_slot_.expired())
            {
                ec = httplib::client::make_error_code(httplib::client::error::already_in_use);
                co_return nullptr;
            }

            auto exchange = std::make_shared<fake_exchange>(ex_);
            exchange->bind_frontend(shared_from_this());
            if (configure_exchange)
            {
                configure_exchange(*exchange);
            }
            auto token = writer_token ? std::move(writer_token) : std::static_pointer_cast<void>(exchange);
            exchange->set_write_token(token.get());
            write_slot_ = token;
            write_token_ptr_ = token.get();
            last_exchange = exchange;
            co_return exchange;
        }

        void
        on_attach(void const* write_token, std::shared_ptr<void> const& response_token)
        {
            if (write_token && write_token == write_token_ptr_)
            {
                write_slot_.reset();
                write_token_ptr_ = nullptr;
            }
            read_slot_ = response_token;
            read_token_ptr_ = response_token.get();
        }

        void
        on_release_write(void const* write_token)
        {
            if (write_token && write_token == write_token_ptr_)
            {
                write_slot_.reset();
                write_token_ptr_ = nullptr;
            }
        }

        void
        on_release_read(void const* read_token)
        {
            if (read_token && read_token == read_token_ptr_)
            {
                read_slot_.reset();
                read_token_ptr_ = nullptr;
            }
        }

        void
        on_cancel(void const* write_token, void const* read_token)
        {
            on_release_write(write_token);
            on_release_read(read_token);
        }

        std::size_t live_writers = 0;
        bool open_ = true;
        std::function<void(fake_exchange&)> configure_exchange;
        std::weak_ptr<fake_exchange> last_exchange;

      private:
        net::any_io_executor ex_;
        std::shared_ptr<httplib::client::client_config> config_;
        std::string const host_;
        std::string const host_value_;
        uint16_t const port_;
        httplib::url::scheme const scheme_;
        std::weak_ptr<void> write_slot_;
        std::weak_ptr<void> read_slot_;
        void const* write_token_ptr_ = nullptr;
        void const* read_token_ptr_ = nullptr;
    };

    void
    fake_exchange::cancel() noexcept
    {
        if (auto f = frontend_.lock(); f)
        {
            f->on_cancel(write_token_, read_token_);
        }
        write_token_ = nullptr;
        read_token_ = nullptr;
        ++cancel_calls;
    }

    void
    fake_exchange::release_request() noexcept
    {
        if (write_token_)
        {
            if (auto f = frontend_.lock(); f)
            {
                f->on_release_write(write_token_);
            }
            write_token_ = nullptr;
        }
        ++release_request_calls;
    }

    void
    fake_exchange::attach_response(std::shared_ptr<void> response_token)
    {
        if (auto f = frontend_.lock(); f)
        {
            f->on_attach(write_token_, response_token);
        }
        write_token_ = nullptr;
        read_token_ = response_token.get();
        ++attach_response_calls;
        if (response_body_done())
        {
            finish_response();
        }
    }

    void
    fake_exchange::finish_response() noexcept
    {
        if (read_token_)
        {
            if (auto f = frontend_.lock(); f)
            {
                f->on_release_read(read_token_);
            }
            read_token_ = nullptr;
        }
        ++finish_response_calls;
    }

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
    make_exchange(net::any_io_executor ex, std::string body = {}, std::optional<std::uint64_t> content_length = {})
    {
        auto exchange = std::make_shared<fake_exchange>(std::move(ex));
        exchange->set_response(std::move(body), content_length);
        return exchange;
    }
} // namespace

TEST_CASE("Client contract: semantic request writer sends head then body", "[client][exchange]")
{
    run_coro(
        []() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;

            auto post = make_exchange(ex);
            auto req = std::make_shared<httplib::client::request::impl>(method::post, "/submit");
            req->set_string("hello-body", "text/plain");
            req->attach_exchange(post);
            req->prepare_for_send();

            auto ec = co_await req->write_message();
            REQUIRE_FALSE(ec);
            REQUIRE(post->request_heads.size() == 1);
            CHECK(post->request_heads[0].m == method::post);
            CHECK(post->request_heads[0].target == "/submit");
            CHECK_FALSE(post->request_heads[0].headers_only);
            REQUIRE(post->request_bodies.size() == 1);
            CHECK(post->request_bodies[0].data == "hello-body");
            CHECK_FALSE(post->request_bodies[0].more);
            CHECK(post->events == std::vector<std::string> { "write_head", "write_body" });

            auto head_only = make_exchange(ex);
            auto head_req = std::make_shared<httplib::client::request::impl>(method::post, "/head");
            head_req->set_string("not-written", "text/plain");
            head_req->attach_exchange(head_only);
            head_req->prepare_for_send();
            ec = co_await head_req->write_message(true);
            REQUIRE_FALSE(ec);
            REQUIRE(head_only->request_heads.size() == 1);
            CHECK(head_only->request_heads[0].headers_only);
            CHECK(head_only->request_bodies.empty());
            CHECK(head_req->header_done());
            CHECK_FALSE(head_req->body_done());
        });
}

TEST_CASE("Client contract: shared retry helper retries only before header is sent", "[client][exchange]")
{
    run_coro(
        []() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;

            // 头尚未写出 + 可重试错误：经 exchange reset_for_retry 重发一次。
            auto retryable = make_exchange(ex);
            retryable->head_failures_remaining = 1;
            retryable->head_failure = net::error::connection_reset;
            auto req = std::make_shared<httplib::client::request::impl>(method::get, "/retry");
            req->attach_exchange(retryable);
            req->prepare_for_send();
            auto ec = co_await httplib::client::detail::write_request_with_retry(*retryable, *req);
            REQUIRE_FALSE(ec);
            CHECK(retryable->write_head_calls == 2);
            CHECK(retryable->reset_for_retry_calls == 1);
            CHECK(retryable->reset_request_writer_calls >= 1);
            CHECK(retryable->request_heads.size() == 1);
            CHECK(retryable->write_body_calls == 1);
            CHECK(retryable->events == std::vector<std::string> { "write_head", "write_head", "write_body" });

            // 非可重试错误：不重置、不重发。
            auto non_retryable = make_exchange(ex);
            non_retryable->head_failures_remaining = 1;
            non_retryable->head_failure = net::error::not_connected;
            auto req2 = std::make_shared<httplib::client::request::impl>(method::get, "/no-retry");
            req2->attach_exchange(non_retryable);
            req2->prepare_for_send();
            ec = co_await httplib::client::detail::write_request_with_retry(*non_retryable, *req2);
            REQUIRE(ec == net::error::not_connected);
            CHECK(non_retryable->write_head_calls == 1);
            CHECK(non_retryable->reset_for_retry_calls == 0);
            CHECK(non_retryable->events == std::vector<std::string> { "write_head" });

            // 头已写出后 body 才遇到可重试错误：不允许重试（避免重放已上线请求）。
            auto after_header = make_exchange(ex);
            after_header->body_failures_remaining = 1;
            after_header->body_failure = net::error::connection_reset;
            auto req3 = std::make_shared<httplib::client::request::impl>(method::post, "/post-retry");
            req3->set_string("payload", "text/plain");
            req3->attach_exchange(after_header);
            req3->prepare_for_send();
            ec = co_await httplib::client::detail::write_request_with_retry(*after_header, *req3);
            REQUIRE(ec == net::error::connection_reset);
            CHECK(req3->header_done());
            CHECK(after_header->write_head_calls == 1);
            CHECK(after_header->write_body_calls == 1);
            CHECK(after_header->reset_for_retry_calls == 0);
            CHECK(after_header->events == std::vector<std::string> { "write_head", "write_body" });
        });
}

TEST_CASE("Client contract: semantic response reader consumes chunks and finishes slot", "[client][exchange]")
{
    run_coro(
        []() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;

            auto exchange = make_exchange(ex, "hello world", 11);
            exchange->max_read_chunk = 4;
            auto result = co_await httplib::client::response::impl::read(exchange, method::get, 1024);
            REQUIRE(result.has_value());
            CHECK(exchange->read_head_calls == 1);
            CHECK(exchange->attach_response_calls == 1);
            CHECK(exchange->finish_response_calls == 0);
            CHECK_FALSE(result->is_body_done());

            boost::system::error_code ec;
            auto text = co_await result->read_string(ec);
            REQUIRE_FALSE(ec);
            CHECK(text == "hello world");
            CHECK(result->is_body_done());
            CHECK(exchange->attach_response_calls == 1);
            CHECK(exchange->finish_response_calls >= 1);
            CHECK(exchange->cancel_calls == 0);

            // 未读完响应体即销毁响应：取消交换并释放读槽位。
            auto abandoned = make_exchange(ex, "abcdef", 6);
            abandoned->max_read_chunk = 2;
            auto abandoned_result = co_await httplib::client::response::impl::read(abandoned, method::get, 1024);
            REQUIRE(abandoned_result.has_value());
            {
                auto resp = std::move(*abandoned_result);
                char buf[2];
                auto const n = co_await resp.read_some_body(net::buffer(buf), ec);
                REQUIRE_FALSE(ec);
                REQUIRE(n == 2);
                CHECK(std::string_view(buf, n) == "ab");
                CHECK_FALSE(resp.is_body_done());
            }
            CHECK(abandoned->cancel_calls == 1);
        });
}

TEST_CASE("Client contract: lazy request stays exclusive and response outlives writer", "[client][exchange]")
{
    run_coro(
        []() -> net::awaitable<void>
        {
            auto ex = co_await net::this_coro::executor;
            auto frontend = std::make_shared<fake_frontend>(ex);
            frontend->configure_exchange = [](fake_exchange& e) { e.set_response("lazy-body", 9, status::ok); };

            auto writer = std::make_shared<httplib::client::lazy_request_impl>(frontend);
            auto other = std::make_shared<httplib::client::lazy_request_impl>(frontend);
            CHECK(frontend->live_writers == 2);
            CHECK(frontend->has_active_session());

            boost::system::error_code ec;
            co_await writer->write_header(method::post, "/lazy", httplib::headers {}, ec);
            REQUIRE_FALSE(ec);
            auto exchange = frontend->last_exchange.lock();
            REQUIRE(exchange);
            REQUIRE(exchange->request_heads.size() == 1);
            CHECK(exchange->request_heads[0].m == method::post);
            CHECK(exchange->request_heads[0].target == "/lazy");
            CHECK(exchange->request_heads[0].chunked);
            CHECK(exchange->request_heads[0].host == "example.test");

            // 同一前端上另一个 writer 在写槽位占用时被拒绝。
            co_await other->write_header(method::get, "/other", httplib::headers {}, ec);
            CHECK(ec == httplib::client::make_error_code(httplib::client::error::already_in_use));

            co_await writer->write_body(net::buffer("abc", 3), true, ec);
            REQUIRE_FALSE(ec);
            co_await writer->write_body(net::buffer("def", 3), false, ec);
            REQUIRE_FALSE(ec);
            REQUIRE(exchange->request_bodies.size() == 2);
            CHECK(exchange->request_bodies[0].data == "abc");
            CHECK(exchange->request_bodies[0].more);
            CHECK(exchange->request_bodies[1].data == "def");
            CHECK_FALSE(exchange->request_bodies[1].more);

            auto result = co_await writer->read_response_lazy();
            REQUIRE(result.has_value());
            CHECK(exchange->attach_response_calls == 1);

            // 响应体未读完时，写槽位释放但读槽位仍占用，其他 writer 仍被拒绝。
            co_await other->write_header(method::get, "/other", httplib::headers {}, ec);
            CHECK(ec == httplib::client::make_error_code(httplib::client::error::already_in_use));

            // writer 销毁后响应仍持有交换，可继续读取响应体；live writer 计数下降。
            writer.reset();
            CHECK(frontend->live_writers == 1);
            CHECK(frontend->has_active_session());
            boost::system::error_code body_ec;
            auto text = co_await result->read_string(body_ec);
            REQUIRE_FALSE(body_ec);
            CHECK(text == "lazy-body");
            CHECK(result->is_body_done());
            CHECK(exchange->finish_response_calls >= 1);
            CHECK(exchange->cancel_calls == 0);

            // 读槽位释放后同一前端可继续接受新交换。
            co_await other->write_header(method::get, "/other", httplib::headers {}, ec);
            REQUIRE_FALSE(ec);
            auto second = co_await other->read_response_lazy();
            REQUIRE(second.has_value());
            auto second_text = co_await second->read_string(body_ec);
            REQUIRE_FALSE(body_ec);
            CHECK(second_text == "lazy-body");

            other.reset();
            CHECK(frontend->live_writers == 0);
            CHECK_FALSE(frontend->has_active_session());
        });
}
