#include "http1_exchange.hpp"
#include "http/accept_content.hpp"
#include "http/error.h"
#include "http/request_parser.h"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "response_impl.hpp"
#include "server/core/dispatcher.hpp"
#include "server/core/exchange.hpp"
#include "server_impl.h"
#include "session.hpp"
#include "util/logging.hpp"
#include <algorithm>
#include <boost/asio/this_coro.hpp>
#include <cassert>
#include <cstring>

namespace httplib::server
{
    namespace
    {
        /// Range 响应不得压缩：206 的 body 就是原始文件的字节区间，Content-Range 描述的
        /// 正是这些原始字节；压缩会改写传输字节，使二者不再对应（Express/nginx/Apache
        /// 同此处理）。判据取状态码 206，再补一条 Content-Range 头存在性，以覆盖状态被写成
        /// 200 却仍带区间的脏响应。
        inline bool
        is_range_response(response const& resp)
        {
            return resp.result() == http::status::partial_content || !resp[http::field::content_range].empty();
        }

#ifdef HTTPLIB_ENABLED_COMPRESS
        /// 内容协商：命中可压缩类型时设置 Content-Encoding，body_writer 写 body 时自动压缩。
        /// Range 响应必须跳过，否则传输字节与 Content-Range 不再对应。
        inline void
        apply_content_negotiation(request const& req, response& resp, http_server::compress_predicate const& compress)
        {
            if (is_range_response(resp))
            {
                return;
            }
            if (auto accept_encoding = req[http::field::accept_encoding]; !accept_encoding.empty())
            {
                if (auto encoding = httplib::http::encoding_content::select_encoding(accept_encoding);
                    !encoding.empty())
                {
                    if (auto content_type = resp[http::field::content_type]; compress(content_type))
                    {
                        resp.set(http::field::content_encoding, encoding);
                    }
                }
            }
        }
#endif
    } // namespace

    http1_exchange::http1_exchange(session& connection) noexcept : connection_(connection) {}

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
        return connection_.server_impl_->get_trusted_proxies();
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
        auto* st = std::get_if<session::http_state>(&connection.state_);
        if (!st || !parser_)
        {
            ec = net::error::operation_aborted;
            co_return 0;
        }
        auto& parser = *parser_;
        // 读空闲超时交由本核扫描器；本作用域仅标记「正在等待读」。
        struct read_wait_scope
        {
            session* self;
            explicit read_wait_scope(session* s) noexcept : self(s) { self->awaiting_read_ = true; }
            ~read_wait_scope() noexcept { self->awaiting_read_ = false; }
        } guard(&connection);
        auto& stream = st->stream;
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
            if (connection.read_buffer_.size() != 0 && parser.body_remaining() != 0)
            {
                auto const n = static_cast<std::size_t>(std::min<std::uint64_t>(
                    parser.body_remaining(),
                    static_cast<std::uint64_t>(std::min<std::size_t>(connection.read_buffer_.size(), cap))));
                if (n != 0)
                {
                    auto const data = connection.read_buffer_.data();
                    std::memcpy(out, data.data(), n);
                    connection.read_buffer_.consume(n);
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
            auto const n = co_await stream.async_read_some(net::buffer(out, want), util::net_awaitable[ec]);
            if (!ec)
            {
                if (n == 0)
                {
                    ec = make_error_code(httplib::http::error::end_of_stream);
                    co_return 0;
                }
                connection.last_activity_ = std::chrono::steady_clock::now();
                parser.consume_content_body(n);
                co_return n;
            }
            co_return 0;
        }

        if (parser.kind() == http::request_parser::body_mode::chunked)
        {
            parser.resume_chunked();
            std::size_t written = 0;
            while (written < cap && !parser.is_done())
            {
                if (connection.read_buffer_.size() != 0)
                {
                    auto const feed_cap = cap - written;
                    auto const feed_len = std::min(connection.read_buffer_.size(), feed_cap);
                    auto const data = connection.read_buffer_.data();
                    auto const r = parser.feed_chunked(static_cast<char const*>(data.data()),
                                                       feed_len,
                                                       out + written,
                                                       feed_cap,
                                                       ec);
                    connection.read_buffer_.consume(r.consumed);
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

                auto mb = connection.read_buffer_.prepare(connection.read_buffer_.max_size()
                                                          - connection.read_buffer_.size());
                auto const n = co_await stream.async_read_some(mb, util::net_awaitable[ec]);
                if (ec)
                {
                    break;
                }
                if (n == 0)
                {
                    ec = make_error_code(httplib::http::error::end_of_stream);
                    break;
                }
                connection.last_activity_ = std::chrono::steady_clock::now();
                connection.read_buffer_.commit(n);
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
        auto const* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st || st->stream.is_ssl())
        {
            return sync_write_status::fallback;
        }
#ifdef HTTPLIB_ENABLED_COMPRESS
        apply_content_negotiation(req, resp, connection_.server_impl_->get_compress_predicate());
#endif
        using prepared_write = httplib::detail::body_writer<false, http_exchange>::prepared_write;
        auto prepared = impl.writer().try_prepare_coalesced_write(req.method() == http::method::head, ec);
        switch (prepared.result())
        {
            case prepared_write::state::fallback:
                return sync_write_status::fallback;
            case prepared_write::state::failed:
                LOG_TRACE(connection_.server_impl_->get_logger(), "write http body failed: {}", ec.message());
                return sync_write_status::done;
            case prepared_write::state::ready:
                break;
        }
        if (!try_write_prepared_sync(prepared.message(), ec))
        {
            prepared.mark_partial();
            return sync_write_status::resume;
        }
        if (ec)
        {
            prepared.complete_error();
            LOG_TRACE(connection_.server_impl_->get_logger(), "write http body failed: {}", ec.message());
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
        auto ec = co_await get_impl(resp).writer().resume_coalesced_write([this]()
                                                                          { return resume_response_serializer(); });
        if (ec)
        {
            LOG_TRACE(connection_.server_impl_->get_logger(), "write http body failed: {}", ec.message());
        }
        co_return ec;
    }

    net::awaitable<bool>
    http1_exchange::async_write(request const& req, response& resp)
    {
        auto& impl = get_impl(resp);
        if (get_impl(resp).stream_incomplete())
        {
            resp.keep_alive(false);
        }

        if (impl.header_sent())
        {
            co_return true;
        }

#ifdef HTTPLIB_ENABLED_COMPRESS
        apply_content_negotiation(req, resp, connection_.server_impl_->get_compress_predicate());
#endif
        auto& writer = get_impl(resp).writer();

        // HEAD 只写头，一个 body 字节都不写。body 仍留在 source_ 里不消费——这样
        // prepare_payload 照样按真实 source 算出分帧，HEAD 的头与同一 URL 的 GET 逐字相同
        // （RFC 9112 §6.3）。不要改成"先 discard_body() 再整消息写"：丢了 source 之后分帧
        // 无从重算，配了 Content-Encoding 时会落成 Content-Length: 0（谎报资源为空）；而走完
        // 收尾写又会给 chunked 响应补上 "0\r\n\r\n" 终止块，那几字节就是 body。
        auto ec = co_await writer.write_message_coalesced(req.method() == http::method::head);
        if (ec)
        {
            LOG_TRACE(connection_.server_impl_->get_logger(), "write http body failed: {}", ec.message());
            co_return false;
        }
        co_return true;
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

    bool
    http1_exchange::try_write_prepared_sync(httplib::http::response_message& msg, boost::system::error_code& ec)
    {
        auto* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            return true;
        }
        auto& stream = st->stream;
        auto& sr = ensure_response_serializer(msg);
        ec.clear();
        auto& sock = stream.socket();
        for (;;)
        {
            if (sr.is_done())
            {
                return true;
            }
            sr.prepare(ec);
            if (ec)
            {
                return true;
            }
            if (sr.is_done())
            {
                return true;
            }
            auto const bufs = sr.buffers();
            if (bufs.empty())
            {
                return true;
            }
            auto const n = sock.write_some(bufs, ec);
            if (ec)
            {
                if (ec == net::error::would_block || ec == net::error::try_again)
                {
                    ec.clear();
                    return false;
                }
                return true;
            }
            sr.consume(n);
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
        auto* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        auto& sr = ensure_response_serializer(msg);
        session::timeout_scope guard(connection_.write_timeout_entry_,
                                     connection_.write_timeout_token_,
                                     connection_.write_timeout());
        co_await httplib::http::async_write_response_header(st->stream, sr, ec);
    }

    net::awaitable<void>
    http1_exchange::write_response_body(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_body must run on the connection's core executor");
#endif
        auto* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st)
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
        session::timeout_scope guard(connection_.write_timeout_entry_,
                                     connection_.write_timeout_token_,
                                     connection_.write_timeout());
        co_await httplib::http::async_write_response(st->stream, sr, ec);
        if (ec == httplib::http::error::need_buffer)
        {
            ec = {};
        }
    }

    net::awaitable<void>
    http1_exchange::write_response_message(httplib::http::response_message& msg,
                                           bool headers_only,
                                           boost::system::error_code& ec)
    {
        if (headers_only)
        {
            co_await write_response_head(msg, true, ec);
            co_return;
        }
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http1_exchange::write_response_message must run on the connection's core executor");
#endif
        auto* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        auto& sr = ensure_response_serializer(msg);
        session::timeout_scope guard(connection_.write_timeout_entry_,
                                     connection_.write_timeout_token_,
                                     connection_.write_timeout());
        co_await httplib::http::async_write_response(st->stream, sr, ec);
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
        auto* st = std::get_if<session::http_state>(&connection_.state_);
        if (!st || !response_serializer_)
        {
            boost::system::error_code ec = net::error::operation_aborted;
            co_return ec;
        }
        session::timeout_scope guard(connection_.write_timeout_entry_,
                                     connection_.write_timeout_token_,
                                     connection_.write_timeout());
        boost::system::error_code ec;
        co_await httplib::http::async_write_response(st->stream, *response_serializer_, ec);
        co_return ec;
    }
} // namespace httplib::server
