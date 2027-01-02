#include "http1_exchange.hpp"
#include "client/core/retry.hpp"
#include "http/error.h"
#include "http1_frontend.hpp"
#include "httplib/client/error.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/error.hpp>
#include <cassert>

namespace httplib::client
{
    http1_exchange::http1_exchange(std::shared_ptr<http1_frontend> frontend) noexcept : frontend_(std::move(frontend))
    {
    }

    http1_exchange::~http1_exchange() = default;

    net::any_io_executor
    http1_exchange::executor() const noexcept
    {
        return frontend_->executor();
    }

    httplib::http::request_serializer&
    http1_exchange::ensure_request_serializer(httplib::http::request_message& msg)
    {
        if (!request_serializer_ || request_serializer_msg_ != &msg)
        {
            request_serializer_.emplace(msg);
            request_serializer_msg_ = &msg;
            head_deferred_ = false;
            request_started_ = false;
            request_retried_ = false;
        }
        return *request_serializer_;
    }

    net::awaitable<void>
    http1_exchange::write_request_head(httplib::http::request_message& msg,
                                       bool headers_only,
                                       boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this(), &msg, headers_only, &ec]() -> net::awaitable<void>
            { co_await self->write_request_head_on_strand(msg, headers_only, ec); },
            net::use_awaitable);
    }

    net::awaitable<void>
    http1_exchange::write_request_head_on_strand(httplib::http::request_message& msg,
                                                 bool /*headers_only*/,
                                                 boost::system::error_code& ec)
    {
        ec.clear();
        auto& serializer = ensure_request_serializer(msg);
        if (!serializer.is_header_done())
        {
            co_await frontend_->co_connect(ec);
            if (ec)
            {
                co_return;
            }
        }

        serializer.split(true);
        head_deferred_ = false;
        request_started_ = false;
        request_retried_ = false;
        while (!serializer.is_header_done())
        {
            co_await write_some_on_strand(serializer, ec);
            if (ec)
            {
                co_return;
            }
        }
    }

    net::awaitable<void>
    http1_exchange::write_request_head_deferred(httplib::http::request_message& msg, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this(), &msg, &ec]() -> net::awaitable<void>
            { co_await self->write_request_head_deferred_on_strand(msg, ec); },
            net::use_awaitable);
    }

    net::awaitable<void>
    http1_exchange::write_request_head_deferred_on_strand(httplib::http::request_message& msg,
                                                          boost::system::error_code& ec)
    {
        ec.clear();
        auto& serializer = ensure_request_serializer(msg);
        if (!serializer.is_header_done())
        {
            co_await frontend_->co_connect(ec);
            if (ec)
            {
                co_return;
            }
        }
        // 只绑定并保留 serializer；头部字节推迟到首个 body 批次，由序列化器把
        // 头、chunk 前缀与 body 段组成同一个 scatter-gather 批次一次写出。
        serializer.split(false);
        head_deferred_ = true;
        request_started_ = false;
        request_retried_ = false;
    }

    net::awaitable<void>
    http1_exchange::write_request_body(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
        httplib::http::body_segment segment { data, {} };
        co_await write_request_body_batch(std::span<httplib::http::body_segment const>(&segment, 1), more, ec);
    }

    net::awaitable<void>
    http1_exchange::write_request_body_batch(std::span<httplib::http::body_segment const> segments,
                                             bool more,
                                             boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this(), segments, more, &ec]() -> net::awaitable<void>
            { co_await self->write_request_body_batch_on_strand(segments, more, ec); },
            net::use_awaitable);
    }

    net::awaitable<void>
    http1_exchange::write_request_body_batch_on_strand(std::span<httplib::http::body_segment const> segments,
                                                       bool more,
                                                       boost::system::error_code& ec)
    {
        ec.clear();
        if (!request_serializer_ || !request_serializer_msg_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        if (segments.size() > httplib::http::body_parts_binding::max_parts)
        {
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                co_await write_request_body_on_strand(segments[i].data, more || i + 1 < segments.size(), ec);
                if (ec)
                {
                    co_return;
                }
            }
            co_return;
        }

        auto& serializer = *request_serializer_;
        httplib::http::body_parts_binding binding(serializer.get().body(), segments, more);
        serializer.split(false);

        while (!serializer.is_done())
        {
            ec.clear();
            co_await write_some_on_strand(serializer, ec);
            if (ec)
            {
                if (ec == httplib::http::error::need_buffer)
                {
                    ec.clear();
                    break;
                }
                // 头仍延迟且本次请求尚无任何字节上线：多半是复用的空闲连接已被
                // 对端关闭。失败的写出未消费 serializer，重连后原样重发同一批缓冲。
                if (head_deferred_ && !request_started_ && !request_retried_ && detail::is_retryable(ec))
                {
                    request_retried_ = true;
                    ec.clear();
                    co_await frontend_->co_connect(ec);
                    if (ec)
                    {
                        co_return;
                    }
                    continue;
                }
                break;
            }
        }
    }

    net::awaitable<void>
    http1_exchange::write_request_body_on_strand(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
        httplib::http::body_segment segment { data, {} };
        co_await write_request_body_batch_on_strand(std::span<httplib::http::body_segment const>(&segment, 1),
                                                    more,
                                                    ec);
    }

    net::awaitable<std::size_t>
    http1_exchange::write_some_on_strand(httplib::http::request_serializer& serializer, boost::system::error_code& ec)
    {
        auto s = frontend_->stream();
        if (!s)
        {
            ec = net::error::make_error_code(net::error::not_connected);
            co_return 0;
        }

        frontend_->begin_io();
        auto const n = co_await httplib::http::async_write_request_some(*s, serializer, ec);
        if (ec)
        {
            if (ec != httplib::http::error::need_buffer)
            {
                co_await frontend_->async_close();
            }
        }
        else if (n > 0)
        {
            request_started_ = true;
        }
        frontend_->end_io();
        co_return n;
    }

    void
    http1_exchange::reset_request_writer() noexcept
    {
        request_serializer_.reset();
        request_serializer_msg_ = nullptr;
        head_deferred_ = false;
        request_started_ = false;
        request_retried_ = false;
    }

    net::awaitable<void>
    http1_exchange::read_response_head(httplib::http::method method, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this(), method, &ec]() -> net::awaitable<void>
            { co_await self->read_response_head_on_strand(method, ec); },
            net::use_awaitable);
    }

    net::awaitable<void>
    http1_exchange::read_response_head_on_strand(httplib::http::method method, boost::system::error_code& ec)
    {
        ec.clear();
        if (!parser_)
        {
            parser_ = std::make_unique<httplib::http::response_parser>();
        }
        parser_->skip(method == httplib::http::method::head);
        parser_->header_limit(frontend_->config_->header_limit.load());
        parser_->body_limit(frontend_->config_->body_limit.load());
        frontend_->buffer_.clear();

        auto s = frontend_->stream();
        if (!s)
        {
            ec = net::error::make_error_code(net::error::not_connected);
            co_return;
        }

        frontend_->begin_io();
        for (;;)
        {
            while (frontend_->buffer_.size() > 0 && !parser_->is_header_done())
            {
                auto const data = static_cast<char const*>(frontend_->buffer_.data().data());
                auto const avail = frontend_->buffer_.size();
                auto const n = parser_->feed_head(data, avail, ec);
                frontend_->buffer_.consume(n);
                if (ec)
                {
                    break;
                }
                if (parser_->is_header_done())
                {
                    break;
                }
                if (n == 0)
                {
                    ec = make_error_code(httplib::http::error::bad_line_ending);
                    break;
                }
            }
            if (ec || parser_->is_header_done())
            {
                break;
            }

            auto mb = frontend_->buffer_.prepare(httplib::detail::fixed_read_buffer::capacity_value);
            if (mb.size() == 0)
            {
                ec = make_error_code(httplib::http::error::buffer_overflow);
                break;
            }
            boost::system::error_code rd_ec;
            auto const n = co_await s->async_read_some(mb, util::net_awaitable[rd_ec]);
            if (rd_ec)
            {
                if (rd_ec == net::error::eof)
                {
                    ec.clear();
                    parser_->finish_eof(ec);
                }
                else
                {
                    ec = rd_ec;
                }
                break;
            }
            if (n == 0)
            {
                ec = make_error_code(httplib::http::error::end_of_stream);
                break;
            }
            frontend_->buffer_.commit(n);
        }

        if (ec)
        {
            if (ec != httplib::http::error::need_buffer)
            {
                co_await frontend_->async_close();
            }
        }
        frontend_->end_io();
        if (parser_->is_done())
        {
            frontend_->finish_io();
            if (!parser_->keep_alive())
            {
                co_await frontend_->async_close();
            }
        }
    }

    httplib::http::response_message&
    http1_exchange::response_message()
    {
        assert(parser_ && "response_message() requires a parsed response head");
        return parser_->get();
    }

    httplib::http::response_message const&
    http1_exchange::response_message() const
    {
        assert(parser_ && "response_message() requires a parsed response head");
        return parser_->get();
    }

    std::optional<std::uint64_t>
    http1_exchange::response_content_length() const
    {
        return parser_ ? parser_->content_length() : std::nullopt;
    }

    bool
    http1_exchange::response_body_done() const
    {
        return !parser_ || parser_->is_done();
    }

    net::awaitable<std::size_t>
    http1_exchange::read_response_body(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this(), buf, &ec]() -> net::awaitable<std::size_t>
            { co_return co_await self->read_response_body_on_strand(buf, ec); },
            net::use_awaitable);
    }

    net::awaitable<std::size_t>
    http1_exchange::read_response_body_on_strand(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        ec.clear();
        if (!parser_)
        {
            ec = make_error_code(error::not_initialized);
            co_return 0;
        }
        if (parser_->is_done())
        {
            co_return 0;
        }
        auto const cap = buf.size();
        if (cap == 0)
        {
            co_return 0;
        }

        auto s = frontend_->stream();
        if (!s)
        {
            ec = net::error::make_error_code(net::error::not_connected);
            co_return 0;
        }

        auto& body = parser_->get().body();
        body.data = buf.data();
        body.size = buf.size();
        body.more = false;

        frontend_->begin_io();
        for (;;)
        {
            while (frontend_->buffer_.size() > 0 && !parser_->is_done() && body.size > 0)
            {
                auto const data = static_cast<char const*>(frontend_->buffer_.data().data());
                auto const avail = frontend_->buffer_.size();
                auto const n = parser_->feed_body(data, avail, ec);
                frontend_->buffer_.consume(n);
                if (ec)
                {
                    break;
                }
                if (n == 0)
                {
                    if (!parser_->is_done())
                    {
                        ec = make_error_code(httplib::http::error::need_buffer);
                    }
                    break;
                }
            }

            auto const produced = cap - body.size;
            if (ec)
            {
                if (ec == httplib::http::error::need_buffer)
                {
                    ec.clear();
                    if (produced > 0)
                    {
                        break;
                    }
                }
                break;
            }
            if (produced > 0 || parser_->is_done())
            {
                break;
            }

            auto mb = frontend_->buffer_.prepare(httplib::detail::fixed_read_buffer::capacity_value);
            if (mb.size() == 0)
            {
                ec = make_error_code(httplib::http::error::buffer_overflow);
                break;
            }
            boost::system::error_code rd_ec;
            auto const n = co_await s->async_read_some(mb, util::net_awaitable[rd_ec]);
            if (rd_ec)
            {
                if (rd_ec == net::error::eof)
                {
                    ec.clear();
                    parser_->finish_eof(ec);
                }
                else
                {
                    ec = rd_ec;
                }
                break;
            }
            if (n == 0)
            {
                ec = make_error_code(httplib::http::error::end_of_stream);
                break;
            }
            frontend_->buffer_.commit(n);
        }

        auto const produced = cap - body.size;
        if (ec && ec != httplib::http::error::need_buffer)
        {
            co_await frontend_->async_close();
        }
        frontend_->end_io();
        if (!ec && parser_->is_done())
        {
            frontend_->finish_io();
            if (!parser_->keep_alive())
            {
                co_await frontend_->async_close();
            }
            finish_response();
        }
        if (ec)
        {
            co_return 0;
        }
        co_return produced;
    }

    net::awaitable<void>
    http1_exchange::reset_for_retry()
    {
        co_return co_await net::co_spawn(
            frontend_->strand(),
            [self = shared_from_this()]() -> net::awaitable<void> { co_await self->frontend_->async_close(); },
            net::use_awaitable);
    }

    void
    http1_exchange::cancel() noexcept
    {
        if (!frontend_)
        {
            return;
        }
        auto const write_token = write_token_.exchange(nullptr);
        auto const read_token = read_token_.exchange(nullptr);
        if (write_token || read_token)
        {
            frontend_->cancel_exchange(write_token, read_token);
        }
    }

    void
    http1_exchange::release_request() noexcept
    {
        auto const write_token = write_token_.exchange(nullptr);
        if (write_token && frontend_)
        {
            frontend_->release_write_slot(write_token);
        }
    }

    void
    http1_exchange::attach_response(std::shared_ptr<void> response_token)
    {
        auto const write_token = write_token_.exchange(nullptr);
        auto const* read_token = response_token.get();
        frontend_->attach_response_slot(write_token, response_token);
        read_token_.store(read_token);
        if (response_body_done())
        {
            finish_response();
        }
    }

    void
    http1_exchange::finish_response() noexcept
    {
        auto const read_token = read_token_.exchange(nullptr);
        if (read_token && frontend_)
        {
            frontend_->release_read_slot(read_token);
        }
    }
} // namespace httplib::client
