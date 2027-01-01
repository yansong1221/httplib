#include "http3_session.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "quic_listener.hpp"
#include "server/core/content_negotiation.hpp"
#include "server/core/dispatcher.hpp"
#include "server/core/exchange.hpp"
#include "server/request_impl.hpp"
#include "server/response_impl.hpp"
#include "server/server_impl.h"
#include "util/logging.hpp"
#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/this_coro.hpp>
#include <cassert>
#include <exception>

namespace httplib::server
{
    http3_session::http3_session(std::shared_ptr<http_server::impl> server_impl,
                                 std::size_t core_index,
                                 std::shared_ptr<quic_listener> listener,
                                 std::vector<unsigned char> initial_packet,
                                 std::vector<unsigned char> retry_odcid,
                                 net::ip::udp::endpoint local_endpoint,
                                 net::ip::udp::endpoint remote_endpoint)
        : server_connection(core_index)
        , server_impl_(std::move(server_impl))
        , listener_(std::move(listener))
        , bridge_(std::make_unique<httplib::http::http3_bridge>(httplib::http::http3_bridge::role::server,
                                                                static_cast<httplib::http::http3_bridge::host&>(*this)))
        , initial_packet_(std::move(initial_packet))
        , local_udp_endpoint_(std::move(local_endpoint))
        , remote_udp_endpoint_(std::move(remote_endpoint))
        , local_endpoint_(local_udp_endpoint_.address(), local_udp_endpoint_.port())
        , remote_endpoint_(remote_udp_endpoint_.address(), remote_udp_endpoint_.port())
        , expiry_timer_(server_impl_->workers_.core(core_index).executor)
    {
        auto* ssl_ctx = server_impl_->quic_ssl_ctx();
        if (!ssl_ctx || !bridge_ || initial_packet_.empty())
        {
            return;
        }
        (void)bridge_->init_server(ssl_ctx,
                                   initial_packet_.data(),
                                   initial_packet_.size(),
                                   local_udp_endpoint_.data(),
                                   local_udp_endpoint_.size(),
                                   remote_udp_endpoint_.data(),
                                   remote_udp_endpoint_.size(),
                                   retry_odcid.empty() ? nullptr : retry_odcid.data(),
                                   retry_odcid.size());
    }

    http3_session::~http3_session() = default;

    bool
    http3_session::initialized() const noexcept
    {
        return bridge_ && bridge_->initialized();
    }

    bool
    http3_session::start()
    {
        if (!bridge_ || !bridge_->initialized())
        {
            return false;
        }
        register_cids();
        read_idle_.touch();
        read_idle_.awaiting_read = true;
        if (!initial_packet_.empty())
        {
            auto packet = std::move(initial_packet_);
            initial_packet_.clear();
            receive_packet(packet.data(), packet.size());
        }
        return !closed_;
    }

    net::any_io_executor
    http3_session::executor() const noexcept
    {
        return server_impl_->workers_.core(core_index_).executor;
    }

    timeout_scheduler&
    http3_session::scheduler() const noexcept
    {
        return server_impl_->scheduler_for(core_index_);
    }

    std::chrono::steady_clock::duration
    http3_session::read_timeout() const noexcept
    {
        return server_impl_->read_timeout();
    }

    std::chrono::steady_clock::duration
    http3_session::write_timeout() const noexcept
    {
        return server_impl_->write_timeout();
    }

    trusted_proxies const*
    http3_session::get_trusted_proxies() const noexcept
    {
        return server_impl_->get_trusted_proxies();
    }

    void
    http3_session::wake_run() noexcept
    {
        (void)expiry_timer_.cancel();
    }

    void
    http3_session::wake_writer() noexcept
    {
        flush_requested_ = true;
        wake_run();
    }

    bool
    http3_session::submit_response(std::int64_t stream_id,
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
    http3_session::submit_informational(std::int64_t stream_id, httplib::http::response_message const& msg) noexcept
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
    http3_session::resume_response_data(std::int64_t stream_id) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return false;
        }
        auto const ok = bridge_->resume_stream(stream_id);
        if (ok)
        {
            wake_writer();
        }
        return ok;
    }

    void
    http3_session::consume_request_data(std::int64_t stream_id, std::size_t n) noexcept
    {
        if (transport_closed_ || !bridge_ || n == 0)
        {
            return;
        }
        (void)bridge_->consume_stream_data(stream_id, n);
        wake_writer();
    }

    void
    http3_session::reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept
    {
        if (transport_closed_ || !bridge_)
        {
            return;
        }
        (void)bridge_->reset_stream(stream_id, error_code);
        wake_writer();
    }

    void
    http3_session::cancel_stream(std::int64_t stream_id) noexcept
    {
        reset_stream(stream_id, httplib::http::http3_bridge::request_cancelled);
    }

    void
    http3_session::receive_packet(unsigned char const* data, std::size_t len) noexcept
    {
        if (transport_closed_ || !bridge_ || bridge_->dead())
        {
            return;
        }
        read_idle_.touch();
        auto const ts = httplib::http::http3_now_ns();
        if (!bridge_->receive(data, len, ts))
        {
            flush_pending_actions();
            wake_run();
            return;
        }
        flush_pending_actions();
        if (!bridge_->dead())
        {
            bridge_->flush(ts);
        }
        wake_run();
    }

    void
    http3_session::flush_pending_actions() noexcept
    {
        if (!bridge_ || bridge_->dead())
        {
            pending_rejects_.clear();
            pending_resets_.clear();
            pending_connection_credit_ = 0;
            return;
        }
        if (pending_connection_credit_ != 0)
        {
            (void)bridge_->consume_connection_data(pending_connection_credit_);
            pending_connection_credit_ = 0;
        }
        for (auto const& entry : pending_rejects_)
        {
            (void)bridge_->submit_status_only(entry.first, entry.second);
        }
        pending_rejects_.clear();
        for (auto const& entry : pending_resets_)
        {
            (void)bridge_->reset_stream(entry.first, entry.second);
        }
        pending_resets_.clear();
    }

    // ---- http3_bridge::host ----

    void
    http3_session::on_send_packet(unsigned char const* data, std::size_t len)
    {
        if (listener_)
        {
            listener_->send_to(remote_udp_endpoint_, data, len);
        }
    }

    void
    http3_session::on_handshake_complete()
    {
    }

    void
    http3_session::on_headers_begin(std::int64_t stream_id, bool trailers)
    {
        stream_headers_begin(stream_id, trailers);
    }

    void
    http3_session::on_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool trailers)
    {
        stream_header(stream_id, name, value, trailers);
    }

    void
    http3_session::on_headers_complete(std::int64_t stream_id, bool trailers, bool end_stream)
    {
        stream_headers_complete(stream_id, trailers, end_stream);
    }

    void
    http3_session::on_data(std::int64_t stream_id, unsigned char const* data, std::size_t len)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end() || !it->second || it->second->is_closed())
        {
            // 流已关闭/被拒绝：丢弃数据但归还连接级窗口，避免挤占其他流。
            pending_connection_credit_ += len;
            return;
        }
        it->second->on_data(data, len);
    }

    void
    http3_session::on_end_stream(std::int64_t stream_id)
    {
        auto* exchange = find_stream(stream_id);
        if (exchange && !exchange->is_closed())
        {
            exchange->on_end_stream();
        }
    }

    void
    http3_session::on_stream_close(std::int64_t stream_id, std::uint64_t error_code)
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
                pending_connection_credit_ += pending;
            }
            exchange->on_stream_closed(error_code);
        }
        wake_run();
    }

    void
    http3_session::on_stream_reset(std::int64_t stream_id, std::uint64_t error_code)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end() || !it->second)
        {
            return;
        }
        it->second->on_stream_closed(error_code);
        pending_resets_.emplace_back(stream_id, httplib::http::http3_bridge::request_cancelled);
        wake_run();
    }

    void
    http3_session::on_stream_stop_sending(std::int64_t stream_id, std::uint64_t error_code)
    {
        auto it = streams_.find(stream_id);
        if (it != streams_.end() && it->second)
        {
            it->second->on_stream_closed(error_code);
        }
        wake_run();
    }

    std::ptrdiff_t
    http3_session::on_read_stream_data_direct(std::int64_t stream_id,
                                              unsigned char const** data,
                                              std::size_t length,
                                              std::uint32_t* flags,
                                              std::shared_ptr<void>& owner)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end() || !it->second)
        {
            *flags |= httplib::http::http3_bridge::data_flag_eof;
            return 0;
        }
        return it->second->on_read_response_data_direct(length, data, flags, owner);
    }

    void
    http3_session::on_direct_bytes_queued(std::int64_t stream_id, std::size_t len)
    {
        auto it = streams_.find(stream_id);
        if (it != streams_.end() && it->second)
        {
            it->second->on_direct_bytes_queued(len);
        }
    }

    void
    http3_session::on_direct_bytes_written(std::int64_t stream_id, std::size_t len)
    {
        if (auto* exchange = find_stream(stream_id))
        {
            exchange->on_direct_bytes_written(len);
        }
    }

    void
    http3_session::on_stream_data_acked(std::int64_t /*stream_id*/, std::size_t /*len*/)
    {
    }

    void
    http3_session::on_add_connection_id(unsigned char const* cid, std::size_t len)
    {
        if (!listener_ || !cid || len == 0)
        {
            return;
        }
        auto const weak = weak_from_this();
        if (weak.expired())
        {
            return;
        }
        std::string key(reinterpret_cast<char const*>(cid), len);
        listener_->bind_cid(key, weak);
        cids_.insert(std::move(key));
    }

    void
    http3_session::on_remove_connection_id(unsigned char const* cid, std::size_t len)
    {
        if (!cid || len == 0)
        {
            return;
        }
        std::string key(reinterpret_cast<char const*>(cid), len);
        if (listener_)
        {
            listener_->unbind_cid(key);
        }
        cids_.erase(key);
    }

    void
    http3_session::on_connection_closed()
    {
        if (closed_)
        {
            return;
        }
        closed_ = true;
        for (auto& entry : streams_)
        {
            if (entry.second)
            {
                entry.second->on_connection_closed();
            }
        }
        streams_.clear();
        pending_rejects_.clear();
        pending_resets_.clear();
        pending_connection_credit_ = 0;
        wake_run();
    }

    http3_exchange*
    http3_session::find_stream(std::int64_t stream_id) noexcept
    {
        auto it = streams_.find(stream_id);
        return it == streams_.end() ? nullptr : it->second.get();
    }

    void
    http3_session::reject_stream(std::int64_t stream_id, unsigned int status_code) noexcept
    {
        // 只回一条仅含 :status 的 END_STREAM 响应，不立即发 RESET_STREAM：后者会
        // 丢弃尚未序列化的响应 HEADERS。请求方向剩余数据由 on_data 丢弃并归还连接窗口。
        auto it = streams_.find(stream_id);
        if (it != streams_.end())
        {
            auto exchange = it->second;
            streams_.erase(it);
            if (exchange)
            {
                if (auto const pending = exchange->pending_request_bytes(); pending != 0)
                {
                    exchange->clear_pending_request_bytes();
                    pending_connection_credit_ += pending;
                }
                exchange->on_stream_closed(0);
            }
        }
        pending_rejects_.emplace_back(stream_id, status_code);
    }

    void
    http3_session::start_stream(std::shared_ptr<http3_exchange> exchange)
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
                        LOG_ERROR(self->server_impl_->get_logger(), "http3 stream handler exception: {}", ex.what());
                    }
                    catch (...)
                    {
                        LOG_ERROR(self->server_impl_->get_logger(), "http3 stream handler unknown exception");
                    }
                    if (exchange && !exchange->is_closed())
                    {
                        exchange->abort_stream(httplib::http::http3_bridge::internal_error);
                    }
                }
                if (self->pending_handlers_ > 0)
                {
                    --self->pending_handlers_;
                }
                self->wake_run();
            });
    }

    net::awaitable<void>
    http3_session::run_stream(std::shared_ptr<http3_exchange> exchange)
    {
        auto exchange_ref = std::static_pointer_cast<http_exchange>(exchange);
        request req = request::impl::make_request(exchange_ref,
                                                  local_endpoint_,
                                                  remote_endpoint_,
                                                  true,
                                                  exchange->arena_resource(),
                                                  server_impl_->body_limit(),
                                                  server_impl_->get_form_data_params());
        response resp = response::impl::create(30, true, exchange_ref, exchange->arena_resource());

        dispatcher request_dispatcher(*server_impl_);
        auto const dispatch_result = co_await request_dispatcher.dispatch(std::move(exchange_ref), req, resp, {});
        if (dispatch_result.state == dispatcher::status::transport_failed)
        {
            exchange->abort_stream(httplib::http::http3_bridge::internal_error);
            co_return;
        }

        auto& resp_impl = get_impl(resp);
        if (resp_impl.header_sent())
        {
            if (resp_impl.stream_incomplete())
            {
                exchange->abort_stream(httplib::http::http3_bridge::request_cancelled);
                co_return;
            }
        }
        else
        {
#ifdef HTTPLIB_ENABLED_COMPRESS
            detail::apply_content_negotiation(req, resp, server_impl_->get_compress_predicate());
#endif
            auto const write_ec
                = co_await resp_impl.writer().write_message(req.method() == httplib::http::method::head);
            if (write_ec)
            {
                if (!exchange->is_closed())
                {
                    LOG_TRACE(server_impl_->get_logger(), "http3 write response failed: {}", write_ec.message());
                    exchange->abort_stream(httplib::http::http3_bridge::internal_error);
                }
                co_return;
            }
        }

        // 响应已结束；若请求方向尚未结束，发 STOP_SENDING(NO_ERROR) 请对端停止发送
        // 剩余请求体，避免未读 body 一直占用流与连接窗口。
        if (!exchange->request_ended() && !exchange->is_closed() && bridge_ && !bridge_->dead() && !transport_closed_)
        {
            (void)bridge_->stop_sending(exchange->stream_id(), httplib::http::http3_bridge::no_error);
            wake_writer();
        }
        co_return;
    }

    void
    http3_session::register_cids()
    {
        if (!listener_ || !bridge_)
        {
            return;
        }
        auto const weak = weak_from_this();
        if (weak.expired())
        {
            return;
        }
        auto const bind = [&](std::string const& cid)
        {
            if (cid.empty())
            {
                return;
            }
            listener_->bind_cid(cid, weak);
            cids_.insert(cid);
        };
        bind(bridge_->client_initial_dcid());
        for (auto const& cid : bridge_->local_cids())
        {
            bind(cid);
        }
    }

    void
    http3_session::unregister_cids() noexcept
    {
        if (listener_)
        {
            for (auto const& cid : cids_)
            {
                listener_->unbind_cid(cid);
            }
        }
        cids_.clear();
    }

    void
    http3_session::close_transport() noexcept
    {
        if (transport_closed_)
        {
            return;
        }
        transport_closed_ = true;
        read_idle_.awaiting_read = false;
        if (!closed_)
        {
            closed_ = true;
            for (auto& entry : streams_)
            {
                if (entry.second)
                {
                    entry.second->on_connection_closed();
                }
            }
            streams_.clear();
        }
        pending_rejects_.clear();
        pending_resets_.clear();
        pending_connection_credit_ = 0;
        unregister_cids();
        wake_run();
    }

    net::awaitable<void>
    http3_session::run()
    {
        auto self = shared_from_this();
        for (;;)
        {
            if (transport_closed_)
            {
                break;
            }
            auto const now = httplib::http::http3_now_ns();
            if (flush_requested_)
            {
                flush_requested_ = false;
                if (bridge_ && !bridge_->dead())
                {
                    flush_pending_actions();
                    bridge_->flush(now);
                }
            }
            if (closed_ && pending_handlers_ == 0)
            {
                break;
            }
            auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::hours(24));
            if (bridge_ && !bridge_->dead())
            {
                auto const expiry = bridge_->next_expiry();
                auto const current = httplib::http::http3_now_ns();
                if (expiry != UINT64_MAX && expiry <= current)
                {
                    if (bridge_->handle_expiry(current))
                    {
                        flush_pending_actions();
                        bridge_->flush(current);
                    }
                    continue;
                }
                if (expiry != UINT64_MAX)
                {
                    delay = (std::min)(std::chrono::nanoseconds(expiry - current), delay);
                }
            }
            expiry_timer_.expires_after(delay);
            boost::system::error_code ec;
            co_await expiry_timer_.async_wait(util::net_awaitable[ec]);
        }
        close_transport();
        co_return;
    }

    void
    http3_session::abort()
    {
        if (aborting_ || transport_closed_)
        {
            return;
        }
        aborting_ = true;
        if (bridge_ && !bridge_->dead())
        {
            bridge_->close_connection(httplib::http::http3_now_ns(), 0);
        }
        else
        {
            on_connection_closed();
        }
        wake_run();
    }

    void
    http3_session::check_read_idle(std::chrono::steady_clock::time_point now) noexcept
    {
        if (transport_closed_ || aborting_ || closed_ || !read_idle_.awaiting_read)
        {
            return;
        }
        if (!streams_.empty() || pending_handlers_ != 0)
        {
            return;
        }
        auto const timeout_ns
            = server_impl_->workers_.core(core_index_).idle_timeout_ns.load(std::memory_order_relaxed);
        if (!read_idle_.expired(now, timeout_ns))
        {
            return;
        }
        abort();
    }
} // namespace httplib::server
