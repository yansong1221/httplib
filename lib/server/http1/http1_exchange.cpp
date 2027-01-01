#include "http1_exchange.hpp"
#include "http/error.h"
#include "http/request_parser.h"
#include "http1_session.hpp"
#include "httplib/server/response.hpp"
#include "server/core/exchange.hpp"
#include "server/response_impl.hpp"
#include <algorithm>
#include <boost/asio/this_coro.hpp>
#include <cassert>
#include <cstring>

namespace httplib::server
{
    http1_exchange::http1_exchange(http1_session& connection) noexcept : connection_(connection) {}

    http1_exchange::~http1_exchange() = default;

    void
    http1_exchange::begin_request(std::pmr::memory_resource* arena,
                                  std::uint64_t header_limit,
                                  std::uint64_t body_limit)
    {
        if (!parser_)
        {
            parser_ = std::make_unique<http::request_parser>(arena, header_limit, body_limit);
        }
        else
        {
            parser_->restart(arena, header_limit, body_limit);
        }
    }

    void
    http1_exchange::shutdown() noexcept
    {
        parser_.reset();
        response_serializer_.reset();
        response_serializer_msg_ = nullptr;
    }

    net::any_io_executor
    http1_exchange::executor() const noexcept
    {
        return connection_.executor();
    }

    trusted_proxies const*
    http1_exchange::get_trusted_proxies() const
    {
        return connection_.get_trusted_proxies();
    }

    httplib::http::request_message&
    http1_exchange::request_message()
    {
        assert(parser_ && "request_message() requires an active HTTP/1 request");
        return parser_->get();
    }

    httplib::http::request_message const&
    http1_exchange::request_message() const
    {
        assert(parser_ && "request_message() requires an active HTTP/1 request");
        return parser_->get();
    }

    std::optional<std::uint64_t>
    http1_exchange::request_content_length() const
    {
        return parser_ ? parser_->content_length() : std::nullopt;
    }

    bool
    http1_exchange::request_body_done() const
    {
        return !parser_ || parser_->is_done();
    }

    net::awaitable<std::size_t>
    http1_exchange::read_request_body(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        auto& connection = connection_;
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection.executor())
               && "http1_exchange::read_request_body must run on the connection's core executor");
#endif
        if (!connection.is_http_transport_active() || !parser_)
        {
            ec = net::error::operation_aborted;
            co_return 0;
        }
        auto& parser = *parser_;
        ec.clear();

        auto* out = static_cast<char*>(buf.data());
        auto const cap = buf.size();

        if (parser.is_done() || cap == 0)
        {
            co_return 0;
        }

        if (parser.kind() == http::request_parser::body_mode::content_length)
        {
            // 先消费头部读取时预取到连接读缓冲里的 body 前缀；只消费 body 剩余
            // 长度范围内的字节，多出的留给管道化的下一请求。
            if (connection.buffered_size() != 0 && parser.body_remaining() != 0)
            {
                auto const n = static_cast<std::size_t>(std::min<std::uint64_t>(
                    parser.body_remaining(),
                    static_cast<std::uint64_t>(std::min<std::size_t>(connection.buffered_size(), cap))));
                if (n != 0)
                {
                    auto const data = connection.buffered_data();
                    std::memcpy(out, data.data(), n);
                    connection.consume_buffered(n);
                    parser.consume_content_body(n);
                    co_return n;
                }
            }

            if (parser.is_done())
            {
                co_return 0;
            }

            // 后续字节直接从 socket 读入调用方目标缓冲（单次拷贝），读取长度
            // 严格不超过 body 剩余长度与目标剩余空间。一次只做一次 socket 读：
            // 读超时按相邻两次有进展的读计算，循环填满目标缓冲会把总时长算进
            // 一次读里。
            auto const want = static_cast<std::size_t>(std::min<std::uint64_t>(parser.body_remaining(), cap));
            auto const n = co_await connection.read_transport(net::buffer(out, want), ec);
            if (ec)
            {
                co_return 0;
            }
            parser.consume_content_body(n);
            co_return n;
        }

        if (parser.kind() == http::request_parser::body_mode::chunked)
        {
            parser.resume_chunked();
            std::size_t written = 0;
            while (written < cap && !parser.is_done())
            {
                if (connection.buffered_size() != 0)
                {
                    auto const feed_cap = cap - written;
                    auto const feed_len = std::min(connection.buffered_size(), feed_cap);
                    auto const data = connection.buffered_data();
                    auto const r = parser.feed_chunked(static_cast<char const*>(data.data()),
                                                       feed_len,
                                                       out + written,
                                                       feed_cap,
                                                       ec);
                    connection.consume_buffered(r.consumed);
                    written += r.produced;
                    if (ec || parser.is_done())
                    {
                        break;
                    }
                    if (written != 0)
                    {
                        break;
                    }
                    if (r.consumed == 0)
                    {
                        ec = make_error_code(httplib::http::error::bad_line_ending);
                        break;
                    }
                    continue;
                }

                auto const n = co_await connection.fill_buffered(ec);
                if (ec)
                {
                    break;
                }
                (void)n;
            }
            co_return written;
        }

        co_return 0;
    }

    http1_exchange::sync_write_status
    http1_exchange::try_write_response(request const& req, response& resp, boost::system::error_code& ec)
    {
        ec.clear();
        auto& impl = get_impl(resp);
        if (impl.stream_incomplete())
        {
            resp.keep_alive(false);
        }
        if (impl.header_sent())
        {
            return sync_write_status::done;
        }
        // 同步合并写只属于 HTTP/1 非 TLS 单连接；其他传输形态一律走通用异步写。
        if (!connection_.can_sync_write())
        {
            return sync_write_status::fallback;
        }
        using prepared_write = httplib::detail::body_writer<false, http_exchange>::prepared_write;
        auto prepared = impl.writer().try_prepare_coalesced_write(req.method() == http::method::head, ec);
        switch (prepared.result())
        {
            case prepared_write::state::fallback:
                return sync_write_status::fallback;
            case prepared_write::state::failed:
                return sync_write_status::done;
            case prepared_write::state::ready:
                break;
        }
        auto& sr = ensure_response_serializer(prepared.message());
        if (!connection_.try_write_transport_sync(sr, ec))
        {
            prepared.mark_partial();
            return sync_write_status::resume;
        }
        if (ec)
        {
            prepared.complete_error();
        }
        else
        {
            prepared.complete_ok();
        }
        return sync_write_status::done;
    }

    net::awaitable<boost::system::error_code>
    http1_exchange::resume_write_after_partial(response& resp)
    {
        co_return co_await get_impl(resp).writer().resume_coalesced_write([this]()
                                                                          { return resume_response_serializer(); });
    }

    net::awaitable<boost::system::error_code>
    http1_exchange::async_write(request const& req, response& resp)
    {
        auto& impl = get_impl(resp);
        if (get_impl(resp).stream_incomplete())
        {
            resp.keep_alive(false);
        }

        if (impl.header_sent())
        {
            co_return boost::system::error_code {};
        }

        auto& writer = get_impl(resp).writer();

        // HEAD 只写头，一个 body 字节都不写。body 仍留在 source_ 里不消费——这样
        // prepare_payload 照样按真实 source 算出分帧，HEAD 的头与同一 URL 的 GET 逐字相同
        // （RFC 9112 §6.3）。不要改成"先 discard_body() 再整消息写"：丢了 source 之后分帧
        // 无从重算，配了 Content-Encoding 时会落成 Content-Length: 0（谎报资源为空）；而走完
        // 收尾写又会给 chunked 响应补上 "0\r\n\r\n" 终止块，那几字节就是 body。
        co_return co_await writer.write_message(req.method() == http::method::head);
    }

    httplib::http::response_serializer&
    http1_exchange::ensure_response_serializer(httplib::http::response_message& msg)
    {
        if (!response_serializer_ || response_serializer_msg_ != &msg)
        {
            response_serializer_.reset();
            response_serializer_.emplace(msg);
            response_serializer_msg_ = &msg;
        }
        return *response_serializer_;
    }

    void
    http1_exchange::reset_response_writer() noexcept
    {
        // 只重置序列化器状态，保留 header_buf_ 容量供连接级复用。若直接销毁
        // optional，下一次响应会重新从 request arena 分配 256 字节头缓冲，
        // 在 512 请求的 arena 周期内逐请求累积，显著抬高长连接内存占用。
        if (response_serializer_)
        {
            response_serializer_->reset();
        }
    }

    net::awaitable<void>
    http1_exchange::write_response_head(httplib::http::response_message& msg,
                                        bool headers_only,
                                        boost::system::error_code& ec)
    {
        (void)headers_only;
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_head must run on the connection's core executor");
#endif
        if (!connection_.is_http_transport_active())
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        auto& sr = ensure_response_serializer(msg);
        co_await connection_.write_transport_header(sr, ec);
    }

    net::awaitable<void>
    http1_exchange::write_response_head_deferred(httplib::http::response_message& msg, boost::system::error_code& ec)
    {
#if !defined(NDEBUG)
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_head_deferred must run on the connection's core executor");
#endif
        ec.clear();
        if (!connection_.is_http_transport_active())
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        // 只绑定并保留 serializer；真正写出推迟到 write_response_body()，由序列化器
        // 把响应头、chunk 前缀和首块 body（或终止块）组成同一个 scatter-gather 批次。
        (void)ensure_response_serializer(msg);
    }

    net::awaitable<void>
    http1_exchange::write_response_body(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_body must run on the connection's core executor");
#endif
        if (!connection_.is_http_transport_active())
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        if (!response_serializer_)
        {
            ec = net::error::operation_not_supported;
            co_return;
        }
        auto& sr = *response_serializer_;
        auto& msg = sr.get();
        msg.body().data = data.size() > 0 ? const_cast<void*>(data.data()) : nullptr;
        msg.body().size = data.size();
        msg.body().more = more;
        co_await connection_.write_transport_response(sr, ec);
        if (ec == httplib::http::error::need_buffer)
        {
            ec = {};
        }
    }

    net::awaitable<void>
    http1_exchange::write_response_body_batch(std::span<httplib::http::body_segment const> segments,
                                              bool more,
                                              boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_body_batch must run on the connection's core executor");
#endif
        if (!connection_.is_http_transport_active())
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        if (!response_serializer_)
        {
            ec = net::error::operation_not_supported;
            co_return;
        }
        if (segments.size() > 8)
        {
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                co_await write_response_body(segments[i].data, more || i + 1 < segments.size(), ec);
                if (ec)
                {
                    co_return;
                }
            }
            co_return;
        }

        std::array<net::const_buffer, 8> parts {};
        std::size_t total = 0;
        for (std::size_t i = 0; i < segments.size(); ++i)
        {
            parts[i] = segments[i].data;
            total += parts[i].size();
        }
        auto& sr = *response_serializer_;
        auto& msg = sr.get();
        msg.body().data = nullptr;
        msg.body().size = total;
        msg.body().more = more;
        msg.body().parts = std::span<net::const_buffer const>(parts.data(), segments.size());
        co_await connection_.write_transport_response(sr, ec);
        msg.body().parts = {};
        msg.body().data = nullptr;
        msg.body().size = 0;
        if (ec == httplib::http::error::need_buffer)
        {
            ec = {};
        }
    }

    net::awaitable<boost::system::error_code>
    http1_exchange::resume_response_serializer()
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::resume_response_serializer must run on the connection's core executor");
#endif
        if (!response_serializer_)
        {
            boost::system::error_code ec = net::error::operation_aborted;
            co_return ec;
        }
        boost::system::error_code ec;
        co_await connection_.write_transport_response(*response_serializer_, ec);
        co_return ec;
    }
} // namespace httplib::server
