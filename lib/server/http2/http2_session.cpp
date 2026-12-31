#include "http2_session.hpp"
#include "http/accept_content.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "server/core/debug_timer.hpp"
#include "server/core/dispatcher.hpp"
#include "server/core/exchange.hpp"
#include "server/request_impl.hpp"
#include "server/response_impl.hpp"
#include "server/server_impl.h"
#include "util/logging.hpp"
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/this_coro.hpp>
#include <cassert>
#include <exception>

namespace httplib::server
{
    namespace
    {
        /// 与 http1_exchange 一致：Range 响应不得压缩。名字加 http2_ 前缀，避免
        /// unity 构建把本文件与 http1_exchange.cpp 合并进同一 TU 时冲突。
        inline bool
        http2_is_range_response(response const& resp)
        {
            return resp.result() == httplib::http::status::partial_content
                   || !resp[httplib::http::field::content_range].empty();
        }

#ifdef HTTPLIB_ENABLED_COMPRESS
        /// 内容协商：命中可压缩类型时设置 Content-Encoding，由 body_writer 负责压缩 body。
        inline void
        http2_apply_content_negotiation(request const& req,
                                        response& resp,
                                        http_server::compress_predicate const& compress)
        {
            if (http2_is_range_response(resp))
            {
                return;
            }
            if (auto accept_encoding = req[httplib::http::field::accept_encoding]; !accept_encoding.empty())
            {
                if (auto encoding = httplib::http::encoding_content::select_encoding(accept_encoding);
                    !encoding.empty())
                {
                    if (auto content_type = resp[httplib::http::field::content_type]; compress(content_type))
                    {
                        resp.set(httplib::http::field::content_encoding, encoding);
                    }
                }
            }
        }
#endif
    } // namespace

    http2_session::http2_session(httplib::detail::http_stream stream,
                                 std::shared_ptr<http_server::impl> server_impl,
                                 std::size_t core_index,
                                 std::string prebuffer)
        : server_connection(core_index)
        , server_impl_(std::move(server_impl))
        , stream_(std::move(stream))
        , bridge_(std::make_unique<http2_bridge>(static_cast<http2_bridge::host&>(*this)))
        , flush_event_(server_impl_->workers_.core(core_index).executor)
        , shutdown_event_(server_impl_->workers_.core(core_index).executor)
        , prebuffer_(std::move(prebuffer))
        , last_activity_(std::chrono::steady_clock::now())
        , write_timeout_entry_(server_impl_->scheduler_for(core_index))
    {
        is_ssl_ = stream_.is_ssl();
        boost::system::error_code ec;
        local_endpoint_ = stream_.socket().local_endpoint(ec);
        remote_endpoint_ = stream_.socket().remote_endpoint(ec);
    }

    http2_session::~http2_session() = default;

    net::any_io_executor
    http2_session::executor() const noexcept
    {
        return server_impl_->workers_.core(core_index_).executor;
    }

    timeout_scheduler&
    http2_session::scheduler() const noexcept
    {
        return server_impl_->scheduler_for(core_index_);
    }

    std::chrono::steady_clock::duration
    http2_session::read_timeout() const noexcept
    {
        return server_impl_->read_timeout();
    }

    std::chrono::steady_clock::duration
    http2_session::write_timeout() const noexcept
    {
        return server_impl_->write_timeout();
    }

    trusted_proxies const*
    http2_session::get_trusted_proxies() const noexcept
    {
        return server_impl_->get_trusted_proxies();
    }

    void
    http2_session::wake_writer() noexcept
    {
        (void)flush_event_.notify_one();
    }

    bool
    http2_session::submit_response(std::int32_t stream_id,
                                   httplib::http::response_message const& msg,
                                   bool end_stream_with_headers) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return false;
        }
        auto const ok = bridge_->submit_response(stream_id, msg, end_stream_with_headers);
        if (ok)
        {
            wake_writer();
        }
        return ok;
    }

    bool
    http2_session::submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return false;
        }
        auto const ok = bridge_->submit_informational(stream_id, msg);
        if (ok)
        {
            wake_writer();
        }
        return ok;
    }

    bool
    http2_session::resume_response_data(std::int32_t stream_id) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return false;
        }
        auto const ok = bridge_->resume_data(stream_id);
        if (ok)
        {
            wake_writer();
        }
        return ok;
    }

    void
    http2_session::consume_request_data(std::int32_t stream_id, std::size_t n) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return;
        }
        (void)bridge_->consume_data(stream_id, n);
        wake_writer();
    }

    void
    http2_session::reset_stream(std::int32_t stream_id, std::uint32_t error_code) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return;
        }
        (void)bridge_->submit_rst(stream_id, error_code);
        wake_writer();
    }

    void
    http2_session::cancel_stream(std::int32_t stream_id) noexcept
    {
        reset_stream(stream_id, http2_bridge::cancel);
    }

    void
    http2_session::on_headers_begin(std::int32_t stream_id, bool trailers)
    {
        if (transport_closed_)
        {
            return;
        }
        if (trailers)
        {
            if (auto* ex = find_stream(stream_id))
            {
                ex->begin_headers(true);
            }
            return;
        }
        auto exchange = std::make_shared<http2_exchange>(*this,
                                                         stream_id,
                                                         server_impl_->header_limit(),
                                                         server_impl_->body_limit());
        exchange->begin_headers(false);
        streams_.emplace(stream_id, std::move(exchange));
    }

    void
    http2_session::on_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers)
    {
        auto* ex = find_stream(stream_id);
        if (!ex || ex->is_closed())
        {
            return;
        }
        ex->on_header(name, value, trailers);
    }

    void
    http2_session::on_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream)
    {
        auto* ex = find_stream(stream_id);
        if (!ex || ex->is_closed())
        {
            return;
        }
        ex->finish_headers(trailers, end_stream);
        if (trailers)
        {
            return;
        }
        if (ex->header_too_large())
        {
            reject_stream(stream_id, 431);
            return;
        }
        if (ex->body_too_large())
        {
            reject_stream(stream_id, 413);
            return;
        }
        if (ex->malformed())
        {
            reject_stream(stream_id, 400);
            return;
        }
        auto it = streams_.find(stream_id);
        if (it == streams_.end())
        {
            return;
        }
        start_stream(it->second);
    }

    void
    http2_session::on_data(std::int32_t stream_id, unsigned char const* data, std::size_t len)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end() || !it->second || it->second->is_closed())
        {
            // 流已关闭/被拒绝：丢弃数据但仍归还连接级窗口，避免挤占其他流。
            if (bridge_ && !transport_closed_)
            {
                (void)bridge_->consume_connection_data(len);
            }
            return;
        }
        it->second->on_data(data, len);
    }

    void
    http2_session::on_end_stream(std::int32_t stream_id)
    {
        auto* ex = find_stream(stream_id);
        if (ex && !ex->is_closed())
        {
            ex->on_end_stream();
        }
    }

    void
    http2_session::on_stream_close(std::int32_t stream_id, std::uint32_t error_code)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end())
        {
            return;
        }
        auto exchange = it->second;
        streams_.erase(it);
        if (exchange)
        {
            if (auto const pending = exchange->pending_request_bytes(); pending != 0)
            {
                exchange->clear_pending_request_bytes();
                if (bridge_ && !transport_closed_)
                {
                    (void)bridge_->consume_connection_data(pending);
                }
            }
            exchange->on_stream_closed(error_code);
        }
    }

    std::ptrdiff_t
    http2_session::on_read_response_data(std::int32_t stream_id,
                                         unsigned char* buf,
                                         std::size_t length,
                                         std::uint32_t* flags)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end() || !it->second)
        {
            *flags |= http2_bridge::data_flag_eof;
            return 0;
        }
        return it->second->on_read_response_data(buf, length, flags);
    }

    http2_exchange*
    http2_session::find_stream(std::int32_t stream_id) noexcept
    {
        auto it = streams_.find(stream_id);
        return it == streams_.end() ? nullptr : it->second.get();
    }

    void
    http2_session::reject_stream(std::int32_t stream_id, unsigned int status_code) noexcept
    {
        // 只回一条仅含 :status 的 END_STREAM 响应，不紧跟 RST_STREAM：后者会在发送时
        // 关闭流并丢弃尚未序列化的响应 HEADERS，客户端就看不到 4xx 状态。请求方向若
        // 还有未发完的 body，后续 DATA 由 on_data 丢弃并归还连接窗口。
        auto it = streams_.find(stream_id);
        if (it != streams_.end())
        {
            auto exchange = it->second;
            if (exchange)
            {
                if (auto const pending = exchange->pending_request_bytes(); pending != 0)
                {
                    exchange->clear_pending_request_bytes();
                    if (bridge_ && !transport_closed_)
                    {
                        (void)bridge_->consume_connection_data(pending);
                    }
                }
                exchange->on_stream_closed(0);
            }
            streams_.erase(it);
        }
        if (bridge_ && !transport_closed_)
        {
            (void)bridge_->submit_status_only(stream_id, status_code);
            wake_writer();
        }
    }

    void
    http2_session::start_stream(std::shared_ptr<http2_exchange> exchange)
    {
        auto self = shared_from_this();
        ++pending_handlers_;
        net::co_spawn(
            executor(),
            run_stream(exchange),
            [self, exchange](std::exception_ptr e)
            {
                if (e)
                {
                    try
                    {
                        std::rethrow_exception(e);
                    }
                    catch (std::exception const& ex)
                    {
                        LOG_ERROR(self->server_impl_->get_logger(), "http2 stream handler exception: {}", ex.what());
                    }
                    catch (...)
                    {
                        LOG_ERROR(self->server_impl_->get_logger(), "http2 stream handler unknown exception");
                    }
                    if (exchange && !exchange->is_closed())
                    {
                        exchange->abort_stream(http2_bridge::internal_error);
                    }
                }
                if (self->pending_handlers_ > 0)
                {
                    --self->pending_handlers_;
                }
                (void)self->shutdown_event_.notify_all();
            });
    }

    net::awaitable<void>
    http2_session::run_stream(std::shared_ptr<http2_exchange> exchange)
    {
        auto exchange_ref = std::static_pointer_cast<http_exchange>(exchange);
        request req = request::impl::make_request(exchange_ref,
                                                  local_endpoint_,
                                                  remote_endpoint_,
                                                  is_ssl_,
                                                  exchange->arena_resource(),
                                                  server_impl_->body_limit(),
                                                  server_impl_->get_form_data_params());
        response resp = response::impl::create(20, true, exchange_ref, exchange->arena_resource());

        dispatcher request_dispatcher(*server_impl_);
        auto const dispatch_result = co_await request_dispatcher.dispatch(std::move(exchange_ref), req, resp, {});
        if (dispatch_result.state == dispatcher::status::transport_failed)
        {
            exchange->abort_stream(http2_bridge::internal_error);
            co_return;
        }

        auto& resp_impl = get_impl(resp);
        if (resp_impl.header_sent())
        {
            if (resp_impl.stream_incomplete())
            {
                exchange->abort_stream(http2_bridge::cancel);
                co_return;
            }
        }
        else
        {
#ifdef HTTPLIB_ENABLED_COMPRESS
            http2_apply_content_negotiation(req, resp, server_impl_->get_compress_predicate());
#endif
            auto const write_ec
                = co_await resp_impl.writer().write_message_coalesced(req.method() == httplib::http::method::head);
            if (write_ec)
            {
                if (!exchange->is_closed())
                {
                    LOG_TRACE(server_impl_->get_logger(), "http2 write response failed: {}", write_ec.message());
                    exchange->abort_stream(http2_bridge::internal_error);
                }
                co_return;
            }
        }

        // 响应已 END_STREAM；若请求方向尚未结束，按 RFC 9113 §8.1 发 RST_STREAM(NO_ERROR)
        // 请对端停止发送剩余请求体，避免未读 body 一直占用连接资源。
        if (!exchange->request_ended() && !exchange->is_closed())
        {
            reset_stream(exchange->stream_id(), http2_bridge::no_error);
        }
        co_return;
    }

    void
    http2_session::on_connection_write_timeout(void* owner, std::uint64_t token)
    {
        static_cast<http2_session*>(owner)->handle_connection_write_timeout(token);
    }

    void
    http2_session::handle_connection_write_timeout(std::uint64_t token)
    {
        if (token != write_timeout_token_)
        {
            return;
        }
        ++write_timeout_token_;
        write_timeout_expired_ = true;
        boost::system::error_code ec;
        stream_.close(ec);
    }

    net::awaitable<void>
    http2_session::read_loop()
    {
        boost::system::error_code ec;
        if (!prebuffer_.empty())
        {
            if (!bridge_->receive(net::buffer(prebuffer_)))
            {
                close_transport();
                co_return;
            }
            prebuffer_.clear();
            wake_writer();
        }
        std::array<char, 16 * 1024> buffer;
        for (;;)
        {
            if (transport_closed_)
            {
                break;
            }
#ifndef NDEBUG
            auto const current_executor = co_await net::this_coro::executor;
            assert(current_executor == net::any_io_executor(executor())
                   && "http2_session::read_loop must run on the connection's core executor");
#endif
            awaiting_read_ = true;
            ec.clear();
            auto const n = co_await stream_.async_read_some(net::buffer(buffer), util::net_awaitable[ec]);
            awaiting_read_ = false;
            if (ec || n == 0)
            {
                break;
            }
            last_activity_ = std::chrono::steady_clock::now();
            if (!bridge_->receive(net::buffer(buffer.data(), n)) || bridge_->dead())
            {
                break;
            }
            wake_writer();
        }
        close_transport();
        co_return;
    }

    net::awaitable<void>
    http2_session::write_loop()
    {
        for (;;)
        {
            if (transport_closed_)
            {
                break;
            }
            outgoing_.clear();
            auto const added = bridge_ ? bridge_->serialize(outgoing_) : std::size_t { 0 };
            if (bridge_ && bridge_->dead())
            {
                break;
            }
            if (added != 0)
            {
                auto const timeout = aborting_ ? std::chrono::milliseconds(200) : server_impl_->write_timeout();
                write_timeout_expired_ = false;
                ++write_timeout_token_;
                write_timeout_entry_.schedule_after(timeout, write_timeout_token_);
                boost::system::error_code ec;
                std::size_t offset = 0;
                while (offset < outgoing_.size())
                {
                    auto const n = co_await stream_.async_write_some(
                        net::buffer(outgoing_.data() + offset, outgoing_.size() - offset),
                        util::net_awaitable[ec]);
                    if (ec)
                    {
                        break;
                    }
                    offset += n;
                }
                ++write_timeout_token_;
                write_timeout_entry_.cancel();
                if (ec || write_timeout_expired_)
                {
                    break;
                }
                continue;
            }
            if (aborting_)
            {
                boost::system::error_code ec;
                stream_.close(ec);
                break;
            }
            auto const result = co_await flush_event_.wait();
            if (result == httplib::util::async_event::wait_result::closed || transport_closed_)
            {
                break;
            }
        }
        close_transport();
        co_return;
    }

    void
    http2_session::on_writer_done() noexcept
    {
        writer_done_ = true;
        (void)shutdown_event_.notify_all();
    }

    void
    http2_session::close_transport() noexcept
    {
        if (transport_closed_)
        {
            return;
        }
        transport_closed_ = true;
        awaiting_read_ = false;
        for (auto& entry : streams_)
        {
            if (entry.second)
            {
                entry.second->on_connection_closed();
            }
        }
        streams_.clear();
        boost::system::error_code close_ec;
        stream_.close(close_ec);
        (void)flush_event_.close();
        (void)shutdown_event_.notify_all();
    }

    net::awaitable<void>
    http2_session::run()
    {
        write_timeout_entry_.bind(weak_from_this(), &http2_session::on_connection_write_timeout);
        auto self = shared_from_this();
        net::co_spawn(executor(), write_loop(), [self](std::exception_ptr) { self->on_writer_done(); });
        co_await read_loop();
        for (;;)
        {
            if (pending_handlers_ == 0 && writer_done_)
            {
                break;
            }
            (void)co_await shutdown_event_.wait();
        }
        co_return;
    }

    void
    http2_session::abort()
    {
        if (aborting_ || transport_closed_)
        {
            return;
        }
        aborting_ = true;
        if (bridge_ && !bridge_->dead())
        {
            (void)bridge_->submit_goaway();
        }
        wake_writer();
    }

    void
    http2_session::check_read_idle(std::chrono::steady_clock::time_point now) noexcept
    {
        if (transport_closed_ || aborting_ || !awaiting_read_)
        {
            return;
        }
        if (!streams_.empty() || pending_handlers_ != 0)
        {
            return;
        }
        auto const timeout_ns
            = server_impl_->workers_.core(core_index_).idle_timeout_ns.load(std::memory_order_relaxed);
        if (timeout_ns <= 0 || now - last_activity_ < std::chrono::nanoseconds(timeout_ns))
        {
            return;
        }
        boost::system::error_code ec;
        stream_.close(ec);
    }
} // namespace httplib::server
