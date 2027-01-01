#include "http2_frontend.hpp"
#include "client/http2/http2_bridge.hpp"
#include "http/error.h"
#include "http2_exchange.hpp"
#include "httplib/client/error.hpp"
#include "httplib/url/scheme.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "stream/http_stream.hpp"
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <chrono>
#include <cstdint>
#include <span>
#include <spdlog/spdlog.h>
#include <vector>

namespace httplib::client
{
    http2_frontend::http2_frontend(std::shared_ptr<client_connection> connection)
        : client_frontend_base(std::move(connection))
        , flush_event_(connection_->executor())
        , loops_done_event_(connection_->executor())
    {
        output_queue_.set_on_data_consumed([this](std::int32_t stream_id, std::size_t payload_len) noexcept
                                           { on_output_data_frame_consumed(stream_id, payload_len); });
    }

    http2_frontend::~http2_frontend() = default;

    bool
    http2_frontend::is_open() const
    {
        return session_active_ && connection_->is_open();
    }

    bool
    http2_frontend::has_active_session() const
    {
        return live_writers_.load() != 0 || active_exchanges_.load() != 0;
    }

    net::awaitable<void>
    http2_frontend::async_close()
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        close_session(net::error::make_error_code(net::error::operation_aborted));
        co_await wait_loops_idle();
    }

    net::awaitable<std::shared_ptr<client_exchange>>
    http2_frontend::begin_exchange(std::shared_ptr<void> /*writer_token*/, boost::system::error_code& ec)
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        ec.clear();
        co_await ensure_session(ec);
        if (ec)
        {
            co_return nullptr;
        }
        auto exchange = std::make_shared<http2_exchange>(shared_from_this(), config_, connection_->executor());
        exchanges_[exchange.get()] = exchange;
        ++active_exchanges_;
        co_return exchange;
    }

    net::awaitable<void>
    http2_frontend::ensure_session(boost::system::error_code& ec)
    {
        ec.clear();
        if (session_active_)
        {
            co_return;
        }
        if (auto attempt = connecting_)
        {
            (void)co_await attempt->done.wait();
            ec = attempt->ec;
            co_return;
        }
        auto attempt = std::make_shared<connect_attempt>(connection_->executor());
        connecting_ = attempt;
        co_await start_session(attempt->ec);
        if (connecting_ == attempt)
        {
            connecting_.reset();
        }
        auto const err = attempt->ec;
        (void)attempt->done.notify_all();
        ec = err;
    }

    net::awaitable<void>
    http2_frontend::wait_loops_idle()
    {
        while (loop_count_ > 0)
        {
            auto const result = co_await loops_done_event_.wait();
            if (result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                break;
            }
        }
    }

    net::awaitable<void>
    http2_frontend::start_session(boost::system::error_code& ec)
    {
        ec.clear();
        co_await wait_loops_idle();

        std::array<std::string_view, 1> alpn_buf { "h2" };
        std::span<std::string_view const> alpn;
        bool const is_tls = connection_->scheme() == url::scheme::tls;
        if (is_tls)
        {
            alpn = alpn_buf;
        }
        co_await connection_->co_connect(ec, alpn);
        if (ec)
        {
            co_return;
        }
        // 连接建立阶段的计时器到此结束，HTTP/2 每流独立计时。
        connection_->finish_io();

        if (is_tls)
        {
            auto s = connection_->stream();
            auto const selected = s ? s->alpn_selected() : std::string_view {};
            if (selected != "h2")
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported);
                connection_->close_on_strand();
                co_return;
            }
        }

        auto bridge = std::make_unique<http2_bridge>(static_cast<http2_bridge::host&>(*this));
        if (!bridge->initialized())
        {
            ec = make_error_code(boost::system::errc::protocol_error);
            connection_->close_on_strand();
            co_return;
        }
        bridge_ = std::move(bridge);

        ++generation_;
        session_active_ = true;
        loop_count_ = 2;
        flush_event_.reset();

        auto self = shared_from_this();
        auto const gen = generation_;
        net::co_spawn(
            connection_->executor(),
            [self, gen]() -> net::awaitable<void> { co_await self->run_loop(gen, true); },
            net::detached);
        net::co_spawn(
            connection_->executor(),
            [self, gen]() -> net::awaitable<void> { co_await self->run_loop(gen, false); },
            net::detached);
        wake_writer();
    }

    net::awaitable<void>
    http2_frontend::run_loop(std::uint64_t generation, bool is_read)
    {
        boost::system::error_code ec;
        try
        {
            if (is_read)
            {
                ec = co_await read_loop_body(generation);
            }
            else
            {
                ec = co_await write_loop_body(generation);
            }
        }
        catch (std::exception const& ex)
        {
            config_->get_logger()->warn("http2 {} loop exception: {}", is_read ? "read" : "write", ex.what());
            ec = net::error::make_error_code(net::error::operation_aborted);
        }
        catch (...)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
        }
        finish_loop(generation, is_read, ec);
    }

    net::awaitable<boost::system::error_code>
    http2_frontend::read_loop_body(std::uint64_t generation)
    {
        std::array<char, 16 * 1024> buffer;
        for (;;)
        {
            if (!session_active_ || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
            auto s = connection_->stream();
            if (!s)
            {
                co_return net::error::make_error_code(net::error::not_connected);
            }
            boost::system::error_code ec;
            auto const n = co_await s->async_read_some(net::buffer(buffer), util::net_awaitable[ec]);
            if (!session_active_ || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
            if (ec)
            {
                co_return ec;
            }
            if (n == 0)
            {
                co_return net::error::make_error_code(net::error::eof);
            }
            if (!bridge_ || !bridge_->receive(net::buffer(buffer.data(), n)) || bridge_->dead())
            {
                co_return make_error_code(boost::system::errc::protocol_error);
            }
            wake_writer();
        }
    }

    net::awaitable<boost::system::error_code>
    http2_frontend::write_loop_body(std::uint64_t generation)
    {
        for (;;)
        {
            if (!session_active_ || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
            if (!bridge_)
            {
                co_return net::error::make_error_code(net::error::not_connected);
            }
            outgoing_.clear();
            auto const added = bridge_->serialize(outgoing_);
            if (bridge_->dead())
            {
                co_return make_error_code(boost::system::errc::protocol_error);
            }
            if (bridge_->direct_data_enabled())
            {
                if (!output_queue_.empty())
                {
                    auto s = connection_->stream();
                    if (!s)
                    {
                        co_return net::error::make_error_code(net::error::not_connected);
                    }
                    while (!output_queue_.empty())
                    {
                        output_queue_.collect_buffers(write_buffers_);
                        if (write_buffers_.empty())
                        {
                            output_queue_.clear();
                            break;
                        }
                        boost::system::error_code ec;
                        auto const n = co_await s->async_write_some_batch(write_buffers_, ec);
                        if (ec)
                        {
                            co_return ec;
                        }
                        if (n == 0)
                        {
                            co_return net::error::make_error_code(net::error::not_connected);
                        }
                        output_queue_.consume(n);
                    }
                    continue;
                }
            }
            else if (added != 0)
            {
                auto s = connection_->stream();
                if (!s)
                {
                    co_return net::error::make_error_code(net::error::not_connected);
                }
                boost::system::error_code ec;
                std::size_t offset = 0;
                while (offset < outgoing_.size())
                {
                    auto const n = co_await s->async_write_some_batch(
                        net::buffer(outgoing_.data() + offset, outgoing_.size() - offset),
                        ec);
                    if (ec)
                    {
                        break;
                    }
                    offset += n;
                }
                if (ec)
                {
                    co_return ec;
                }
                continue;
            }
            auto const result = co_await flush_event_.wait();
            if (result == httplib::util::async_event::wait_result::closed || !session_active_
                || generation != generation_)
            {
                co_return boost::system::error_code {};
            }
        }
    }

    void
    http2_frontend::finish_loop(std::uint64_t generation, bool /*is_read*/, boost::system::error_code ec)
    {
        if (generation == generation_ && session_active_)
        {
            close_session(ec ? ec : net::error::make_error_code(net::error::operation_aborted));
        }
        if (loop_count_ > 0)
        {
            --loop_count_;
        }
        if (loop_count_ == 0)
        {
            (void)loops_done_event_.notify_all();
        }
    }

    void
    http2_frontend::close_session(boost::system::error_code ec)
    {
        if (!session_active_)
        {
            return;
        }
        session_active_ = false;
        std::vector<std::shared_ptr<http2_exchange>> to_fail;
        to_fail.reserve(exchanges_.size());
        for (auto& entry : exchanges_)
        {
            if (auto exchange = entry.second.lock())
            {
                to_fail.push_back(std::move(exchange));
            }
        }
        exchanges_.clear();
        streams_.clear();

        auto const fail_ec = ec ? ec : net::error::make_error_code(net::error::operation_aborted);
        for (auto& exchange : to_fail)
        {
            exchange->on_connection_closed(fail_ec);
        }
        output_queue_.clear();
        connection_->close_on_strand();
        (void)flush_event_.close();
    }

    net::awaitable<void>
    http2_frontend::reset_session_for_retry()
    {
        co_await net::dispatch(connection_->executor(), net::use_awaitable);
        close_session(net::error::make_error_code(net::error::connection_aborted));
        co_await wait_loops_idle();
    }

    std::int32_t
    http2_frontend::submit_request(http2_exchange& ex,
                                   httplib::http::request_message const& msg,
                                   bool headers_only,
                                   boost::system::error_code& ec)
    {
        ec.clear();
        if (!session_active_ || !bridge_)
        {
            ec = net::error::make_error_code(net::error::not_connected);
            return 0;
        }
        auto const scheme_text
            = connection_->scheme() == url::scheme::tls ? std::string_view("https") : std::string_view("http");
        auto const stream_id = bridge_->submit_request(msg, scheme_text, connection_->host_value(), headers_only);
        if (stream_id <= 0)
        {
            ec = make_error_code(boost::system::errc::protocol_error);
            return 0;
        }
        auto self = ex.shared_from_this();
        streams_[stream_id] = self;
        exchanges_[self.get()] = self;
        wake_writer();
        return stream_id;
    }

    void
    http2_frontend::wake_writer() noexcept
    {
        if (session_active_)
        {
            (void)flush_event_.notify_one();
        }
    }

    void
    http2_frontend::resume_stream_data(std::int32_t stream_id) noexcept
    {
        if (!session_active_ || !bridge_)
        {
            return;
        }
        (void)bridge_->resume_data(stream_id);
        wake_writer();
    }

    void
    http2_frontend::consume_response_data(std::int32_t stream_id, std::size_t n, bool stream_closed) noexcept
    {
        if (!session_active_ || !bridge_ || n == 0)
        {
            return;
        }
        if (stream_closed)
        {
            (void)bridge_->consume_connection_data(n);
        }
        else
        {
            (void)bridge_->consume_data(stream_id, n);
        }
        wake_writer();
    }

    void
    http2_frontend::consume_connection_data(std::size_t n) noexcept
    {
        if (!session_active_ || !bridge_ || n == 0)
        {
            return;
        }
        (void)bridge_->consume_connection_data(n);
        wake_writer();
    }

    void
    http2_frontend::reset_stream(std::int32_t stream_id, std::uint32_t error_code) noexcept
    {
        if (!session_active_ || !bridge_)
        {
            return;
        }
        (void)bridge_->submit_rst(stream_id, error_code);
        wake_writer();
    }

    void
    http2_frontend::unregister_exchange(http2_exchange* ex, std::int32_t stream_id) noexcept
    {
        exchanges_.erase(ex);
        if (stream_id != 0)
        {
            auto it = streams_.find(stream_id);
            if (it != streams_.end())
            {
                auto locked = it->second.lock();
                if (!locked || locked.get() == ex)
                {
                    streams_.erase(it);
                }
            }
        }
    }

    void
    http2_frontend::release_exchange_accounting() noexcept
    {
        std::size_t current = active_exchanges_.load();
        while (current > 0 && !active_exchanges_.compare_exchange_weak(current, current - 1)) {}
    }

    // =============================================================================
    // http2_bridge::host
    // =============================================================================

    std::shared_ptr<http2_exchange>
    http2_frontend::find_stream(std::int32_t stream_id)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end())
        {
            return nullptr;
        }
        auto exchange = it->second.lock();
        if (!exchange)
        {
            streams_.erase(it);
        }
        return exchange;
    }

    void
    http2_frontend::on_headers_begin(std::int32_t stream_id, bool /*trailers*/)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_headers_begin();
        }
    }

    void
    http2_frontend::on_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool /*trailers*/)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_header(name, value);
        }
    }

    void
    http2_frontend::on_headers_complete(std::int32_t stream_id, bool /*trailers*/, bool end_stream)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_headers_complete(end_stream);
        }
    }

    void
    http2_frontend::on_data(std::int32_t stream_id, unsigned char const* data, std::size_t len)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_data(data, len);
        }
        else
        {
            consume_connection_data(len);
        }
    }

    void
    http2_frontend::on_end_stream(std::int32_t stream_id)
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_response_end_stream();
        }
    }

    void
    http2_frontend::on_stream_close(std::int32_t stream_id, std::uint32_t error_code)
    {
        auto it = streams_.find(stream_id);
        std::shared_ptr<http2_exchange> exchange;
        if (it != streams_.end())
        {
            exchange = it->second.lock();
            streams_.erase(it);
        }
        if (exchange)
        {
            exchange->on_stream_closed(error_code);
        }
    }

    std::ptrdiff_t
    http2_frontend::on_read_stream_data(std::int32_t stream_id,
                                        unsigned char* buf,
                                        std::size_t length,
                                        std::uint32_t* flags)
    {
        if (auto exchange = find_stream(stream_id))
        {
            return exchange->on_read_request_data(buf, length, flags);
        }
        *flags |= http2_bridge::data_flag_eof;
        return 0;
    }

    std::ptrdiff_t
    http2_frontend::on_read_stream_data_direct(std::int32_t stream_id,
                                               unsigned char const** data,
                                               std::size_t length,
                                               std::uint32_t* flags,
                                               std::shared_ptr<void>& owner)
    {
        if (auto exchange = find_stream(stream_id))
        {
            return exchange->on_read_request_data_direct(length, data, flags, owner);
        }
        *flags |= http2_bridge::data_flag_eof;
        return 0;
    }

    bool
    http2_frontend::on_queued_control(unsigned char const* data, std::size_t length)
    {
        output_queue_.append_control(data, length);
        return true;
    }

    bool
    http2_frontend::on_queued_data_frame(unsigned char const* header,
                                         unsigned char const* data,
                                         std::size_t length,
                                         std::int32_t stream_id,
                                         bool /*end_stream*/,
                                         std::shared_ptr<void> owner)
    {
        if (header == nullptr || data == nullptr)
        {
            return false;
        }
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_direct_bytes_queued(length);
        }
        output_queue_.append_data_frame(stream_id, header, data, length, std::move(owner));
        return true;
    }

    void
    http2_frontend::on_output_data_frame_consumed(std::int32_t stream_id, std::size_t payload_len) noexcept
    {
        if (auto exchange = find_stream(stream_id))
        {
            exchange->on_direct_bytes_written(payload_len);
        }
    }
} // namespace httplib::client
