#include "http2_exchange.hpp"
#include "client/http2/http2_bridge.hpp"
#include "http/error.h"
#include "http/http2_util.hpp"
#include "http2_frontend.hpp"
#include "httplib/client/error.hpp"
#include "httplib/util/string_util.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <algorithm>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cstring>
#include <string_view>

namespace httplib::client
{
    namespace
    {
        boost::system::error_code
        protocol_error() noexcept
        {
            return make_error_code(boost::system::errc::protocol_error);
        }

        boost::system::error_code
        rst_to_error(std::uint32_t code) noexcept
        {
            switch (code)
            {
                case http2_bridge::cancel:
                    return net::error::make_error_code(net::error::operation_aborted);
                case http2_bridge::refused_stream:
                    return net::error::make_error_code(net::error::connection_refused);
                case http2_bridge::enhance_your_calm:
                    return net::error::make_error_code(net::error::timed_out);
                default:
                    return net::error::make_error_code(net::error::connection_reset);
            }
        }
    } // namespace

    http2_exchange::http2_exchange(std::shared_ptr<http2_frontend> frontend,
                                   std::shared_ptr<client_config> config,
                                   net::any_io_executor executor) noexcept
        : frontend_(std::move(frontend))
        , config_(std::move(config))
        , executor_(std::move(executor))
        , started_at_(std::chrono::steady_clock::now())
        , state_event_(executor_)
    {
    }

    http2_exchange::~http2_exchange() { release_accounting(); }

    net::any_io_executor
    http2_exchange::executor() const noexcept
    {
        return executor_;
    }

    net::awaitable<void>
    http2_exchange::write_request_head(httplib::http::request_message& msg,
                                       bool headers_only,
                                       boost::system::error_code& ec)
    {
        co_await net::dispatch(executor_, net::use_awaitable);
        co_await write_request_head_on_strand(msg, headers_only, ec);
    }

    net::awaitable<void>
    http2_exchange::write_request_head_on_strand(httplib::http::request_message& msg,
                                                 bool headers_only,
                                                 boost::system::error_code& ec)
    {
        ec.clear();
        if (finished_ || stream_error_set_)
        {
            ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (stream_id_.load() != 0)
        {
            ec = make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        request_method_ = msg.method();
        co_await frontend_->ensure_session(ec);
        if (ec)
        {
            co_return;
        }

        auto rv = frontend_->submit_request(*this, msg, headers_only, ec);
        if (ec)
        {
            co_return;
        }
        if (rv <= 0)
        {
            ec = protocol_error();
            co_return;
        }
        stream_id_.store(rv);
        if (headers_only)
        {
            request_eof_ = true;
            request_eof_delivered_ = true;
        }
    }

    net::awaitable<void>
    http2_exchange::write_request_body(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
        co_await net::dispatch(executor_, net::use_awaitable);
        co_await write_request_body_on_strand(data, more, ec);
    }

    net::awaitable<void>
    http2_exchange::write_request_body_on_strand(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
        ec.clear();
        if (finished_ || stream_error_set_)
        {
            ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (stream_id_.load() == 0)
        {
            ec = make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        if (more && data.size() == 0)
        {
            co_return;
        }

        if (data.size() > 0)
        {
            if (request_body_head_ > 0)
            {
                request_body_.erase(0, request_body_head_);
                request_body_head_ = 0;
            }
            auto const bytes = static_cast<char const*>(data.data());
            request_body_.append(bytes, data.size());
            request_bytes_queued_ += data.size();
        }
        if (!more)
        {
            request_eof_ = true;
        }
        if (data.size() > 0 || !more)
        {
            if (provider_deferred_)
            {
                provider_deferred_ = false;
                frontend_->resume_stream_data(stream_id_.load());
            }
            frontend_->wake_writer();
        }

        for (;;)
        {
            if (stream_error_set_)
            {
                ec = stream_error_;
                co_return;
            }
            if (finished_)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            bool const need_consume = request_bytes_consumed_ < request_bytes_queued_;
            bool const need_eof = request_eof_ && !request_eof_delivered_;
            if (!need_consume && !need_eof)
            {
                co_return;
            }
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
        }
    }

    void
    http2_exchange::reset_request_writer() noexcept
    {
    }

    net::awaitable<void>
    http2_exchange::read_response_head(httplib::http::method method, boost::system::error_code& ec)
    {
        co_await net::dispatch(executor_, net::use_awaitable);
        co_await read_response_head_on_strand(method, ec);
    }

    net::awaitable<void>
    http2_exchange::read_response_head_on_strand(httplib::http::method method, boost::system::error_code& ec)
    {
        ec.clear();
        request_method_ = method;
        while (!headers_received_ && !stream_error_set_ && !finished_)
        {
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                break;
            }
        }
        if (stream_error_set_)
        {
            ec = stream_error_;
            co_return;
        }
        if (!headers_received_ || finished_)
        {
            ec = make_error_code(http::error::end_of_stream);
            co_return;
        }
    }

    httplib::http::response_message&
    http2_exchange::response_message()
    {
        return response_msg_;
    }

    httplib::http::response_message const&
    http2_exchange::response_message() const
    {
        return response_msg_;
    }

    std::optional<std::uint64_t>
    http2_exchange::response_content_length() const
    {
        if (!has_content_length_.load())
        {
            return std::nullopt;
        }
        return content_length_.load();
    }

    bool
    http2_exchange::response_body_done() const
    {
        return response_body_done_.load();
    }

    net::awaitable<std::size_t>
    http2_exchange::read_response_body(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        co_await net::dispatch(executor_, net::use_awaitable);
        co_return co_await read_response_body_on_strand(buf, ec);
    }

    net::awaitable<std::size_t>
    http2_exchange::read_response_body_on_strand(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        ec.clear();
        if (buf.size() == 0)
        {
            co_return 0;
        }
        for (;;)
        {
            auto const available = response_body_.size() - response_body_head_;
            if (available > 0)
            {
                auto const n = (std::min)(available, buf.size());
                std::memcpy(buf.data(), response_body_.data() + response_body_head_, n);
                response_body_head_ += n;
                if (response_body_head_ == response_body_.size())
                {
                    response_body_.clear();
                    response_body_head_ = 0;
                }
                if (frontend_)
                {
                    frontend_->consume_response_data(stream_id_.load(), n, stream_closed_);
                }
                if (response_eof_ && response_body_.empty())
                {
                    response_body_done_.store(true);
                    finish_response_on_strand();
                }
                state_event_.notify_all();
                co_return n;
            }
            if (response_eof_)
            {
                response_body_done_.store(true);
                finish_response_on_strand();
                co_return 0;
            }
            if (stream_error_set_)
            {
                ec = stream_error_;
                co_return 0;
            }
            if (finished_)
            {
                co_return 0;
            }
            if (!headers_received_)
            {
                ec = make_error_code(error::not_initialized);
                co_return 0;
            }
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                if (stream_error_set_)
                {
                    ec = stream_error_;
                }
                else
                {
                    ec = net::error::make_error_code(net::error::operation_aborted);
                }
                co_return 0;
            }
        }
    }

    net::awaitable<void>
    http2_exchange::reset_for_retry()
    {
        co_await net::dispatch(executor_, net::use_awaitable);
        if (frontend_)
        {
            co_await frontend_->reset_session_for_retry();
        }
        if (stream_id_.load() != 0 && frontend_)
        {
            frontend_->unregister_exchange(this, stream_id_.load());
        }
        stream_id_.store(0);
        request_body_.clear();
        request_body_head_ = 0;
        request_bytes_queued_ = 0;
        request_bytes_consumed_ = 0;
        request_eof_ = false;
        request_eof_delivered_ = false;
        provider_deferred_ = false;
        response_body_.clear();
        response_body_head_ = 0;
        response_body_received_ = 0;
        pending_headers_.clear();
        pending_status_ = 0;
        pending_has_status_ = false;
        header_bytes_ = 0;
        response_msg_.clear();
        headers_received_ = false;
        response_eof_ = false;
        ignore_body_ = false;
        stream_closed_ = false;
        connection_closed_ = false;
        aborted_ = false;
        finished_ = false;
        stream_error_.clear();
        stream_error_set_ = false;
        response_body_done_.store(false);
        has_content_length_.store(false);
        content_length_.store(0);
        state_event_.reset();
    }

    void
    http2_exchange::cancel() noexcept
    {
        post_to_strand(&http2_exchange::cancel_on_strand);
    }

    void
    http2_exchange::release_request() noexcept
    {
        post_to_strand(&http2_exchange::release_request_on_strand);
    }

    void
    http2_exchange::attach_response(std::shared_ptr<void> /*response_token*/)
    {
        if (response_body_done_.load())
        {
            post_to_strand(&http2_exchange::finish_response_on_strand);
        }
    }

    void
    http2_exchange::finish_response() noexcept
    {
        post_to_strand(&http2_exchange::finish_response_on_strand);
    }

    net::awaitable<httplib::util::async_event::wait_result>
    http2_exchange::wait_event()
    {
        auto const policy = config_->timeout_policy.load();
        auto const duration = config_->timeout.load();
        if (policy == http_client::timeout_policy::never || duration <= std::chrono::steady_clock::duration::zero())
        {
            co_return co_await state_event_.wait();
        }
        if (policy == http_client::timeout_policy::overall)
        {
            auto const deadline = started_at_ + duration;
            auto const now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                co_return httplib::util::async_event::wait_result::timed_out;
            }
            co_return co_await state_event_.wait_for(deadline - now);
        }
        co_return co_await state_event_.wait_for(duration);
    }

    void
    http2_exchange::handle_wait_result(httplib::util::async_event::wait_result result)
    {
        if (result == httplib::util::async_event::wait_result::timed_out)
        {
            set_error_abort(net::error::make_error_code(net::error::timed_out), http2_bridge::cancel);
        }
        else if (!stream_error_set_)
        {
            set_error_abort(net::error::make_error_code(net::error::operation_aborted), http2_bridge::cancel);
        }
    }

    void
    http2_exchange::set_error_abort(boost::system::error_code ec, std::uint32_t rst_code) noexcept
    {
        if (!stream_error_set_)
        {
            stream_error_ = ec;
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != 0 && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, rst_code);
        }
        state_event_.notify_all();
    }

    void
    http2_exchange::cancel_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        if (!stream_error_set_)
        {
            stream_error_ = net::error::make_error_code(net::error::operation_aborted);
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != 0 && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, http2_bridge::cancel);
        }
        discard_buffered_response();
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    void
    http2_exchange::release_request_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        if (!stream_error_set_)
        {
            stream_error_ = net::error::make_error_code(net::error::operation_aborted);
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != 0 && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, http2_bridge::cancel);
        }
        discard_buffered_response();
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    void
    http2_exchange::finish_response_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        response_body_done_.store(true);
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    void
    http2_exchange::unregister_from_frontend() noexcept
    {
        if (frontend_)
        {
            frontend_->unregister_exchange(this, stream_id_.load());
        }
    }

    void
    http2_exchange::release_accounting() noexcept
    {
        if (accounted_.exchange(false) && frontend_)
        {
            frontend_->release_exchange_accounting();
        }
    }

    void
    http2_exchange::discard_buffered_response() noexcept
    {
        auto const unread = response_body_.size() - response_body_head_;
        response_body_.clear();
        response_body_head_ = 0;
        if (unread > 0 && frontend_)
        {
            frontend_->consume_connection_data(unread);
        }
    }

    void
    http2_exchange::update_body_done() noexcept
    {
        if (headers_received_ && response_eof_ && response_body_.size() == response_body_head_)
        {
            response_body_done_.store(true);
        }
    }

    void
    http2_exchange::post_to_strand(void (http2_exchange::*fn)() noexcept) noexcept
    {
        try
        {
            auto self = shared_from_this();
            net::post(executor_, [self, fn]() noexcept { (self.get()->*fn)(); });
        }
        catch (...)
        {
        }
    }

    // =============================================================================
    // frontend callbacks (strand only)
    // =============================================================================

    void
    http2_exchange::on_response_headers_begin() noexcept
    {
        pending_headers_.clear();
        pending_status_ = 0;
        pending_has_status_ = false;
    }

    void
    http2_exchange::on_response_header(std::string_view name, std::string_view value)
    {
        if (stream_error_set_)
        {
            return;
        }
        header_bytes_ += name.size() + value.size() + 32;
        if (header_bytes_ > config_->header_limit.load())
        {
            set_error_abort(make_error_code(http::error::header_limit), http2_bridge::cancel);
            return;
        }
        if (!name.empty() && name.front() == ':')
        {
            if (name == ":status")
            {
                int status = 0;
                if (!http::parse_status(value, status))
                {
                    set_error_abort(make_error_code(http::error::bad_status), http2_bridge::cancel);
                    return;
                }
                pending_status_ = status;
                pending_has_status_ = true;
                return;
            }
            set_error_abort(protocol_error(), http2_bridge::cancel);
            return;
        }
        if (headers_received_)
        {
            return;
        }
        pending_headers_.emplace_back(std::string(name), std::string(value));
    }

    void
    http2_exchange::on_response_headers_complete(bool end_stream)
    {
        if (stream_error_set_)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            return;
        }
        if (!pending_has_status_)
        {
            if (headers_received_)
            {
                pending_headers_.clear();
                if (end_stream)
                {
                    on_response_end_stream();
                }
                return;
            }
            pending_headers_.clear();
            set_error_abort(make_error_code(http::error::bad_status), http2_bridge::cancel);
            return;
        }
        int const status = pending_status_;

        if (status >= 100 && status < 200)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            if (status == 101 || end_stream)
            {
                set_error_abort(protocol_error(), http2_bridge::cancel);
            }
            return;
        }
        if (headers_received_)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            if (end_stream)
            {
                on_response_end_stream();
            }
            return;
        }
        if (status < 200 || status > 999)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            set_error_abort(make_error_code(http::error::bad_status), http2_bridge::cancel);
            return;
        }

        response_msg_.clear();
        response_msg_.version(11);
        response_msg_.result(static_cast<http::status>(status));
        auto const reason = http::status_reason(static_cast<http::status>(status));
        if (reason != "<unknown-status>")
        {
            response_msg_.reason(reason);
        }

        std::optional<std::uint64_t> parsed_content_length;
        bool malformed = false;
        for (auto const& header : pending_headers_)
        {
            if (httplib::util::iequals(header.first, "content-length"))
            {
                auto const value = http::parse_content_length(header.second);
                if (!value || (parsed_content_length && *parsed_content_length != *value))
                {
                    malformed = true;
                    break;
                }
                parsed_content_length = value;
            }
            response_msg_.insert(header.first, header.second);
        }
        pending_headers_.clear();
        pending_status_ = 0;
        pending_has_status_ = false;
        if (malformed)
        {
            set_error_abort(make_error_code(http::error::bad_content_length), http2_bridge::cancel);
            return;
        }
        if (parsed_content_length)
        {
            has_content_length_.store(true);
            content_length_.store(*parsed_content_length);
        }
        headers_received_ = true;
        ignore_body_ = request_method_ == http::method::head || status == 204 || status == 304;
        if (ignore_body_)
        {
            response_eof_ = true;
            response_body_done_.store(true);
        }
        else if (end_stream)
        {
            response_eof_ = true;
            update_body_done();
        }
        state_event_.notify_all();
    }

    void
    http2_exchange::on_response_data(unsigned char const* data, std::size_t len)
    {
        if (len == 0)
        {
            return;
        }
        auto const id = stream_id_.load();
        if (stream_error_set_ || aborted_)
        {
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        if (!headers_received_)
        {
            set_error_abort(protocol_error(), http2_bridge::cancel);
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        if (ignore_body_)
        {
            if (frontend_)
            {
                frontend_->consume_response_data(id, len, stream_closed_);
            }
            return;
        }
        if (response_body_received_ + len > config_->body_limit.load())
        {
            set_error_abort(make_error_code(http::error::body_limit), http2_bridge::cancel);
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        response_body_received_ += len;
        response_body_.append(reinterpret_cast<char const*>(data), len);
        state_event_.notify_all();
    }

    void
    http2_exchange::on_response_end_stream() noexcept
    {
        response_eof_ = true;
        update_body_done();
        state_event_.notify_all();
    }

    void
    http2_exchange::on_stream_closed(std::uint32_t error_code) noexcept
    {
        stream_closed_ = true;
        boost::system::error_code err;
        if (error_code != 0)
        {
            err = rst_to_error(error_code);
        }
        else if (!response_eof_)
        {
            err = make_error_code(http::error::end_of_stream);
        }
        else if (!request_eof_delivered_)
        {
            err = net::error::make_error_code(net::error::operation_aborted);
        }
        if (err && !stream_error_set_)
        {
            stream_error_ = err;
            stream_error_set_ = true;
        }
        update_body_done();
        state_event_.notify_all();
    }

    void
    http2_exchange::on_connection_closed(boost::system::error_code ec) noexcept
    {
        connection_closed_ = true;
        stream_closed_ = true;
        if (!stream_error_set_)
        {
            if (!response_eof_)
            {
                stream_error_ = ec ? ec : make_error_code(http::error::end_of_stream);
                stream_error_set_ = true;
            }
            else if (!request_eof_delivered_)
            {
                stream_error_ = net::error::make_error_code(net::error::operation_aborted);
                stream_error_set_ = true;
            }
        }
        update_body_done();
        state_event_.notify_all();
    }

    std::ptrdiff_t
    http2_exchange::on_read_request_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept
    {
        provider_deferred_ = false;
        if (finished_ || stream_error_set_ || aborted_)
        {
            *flags |= http2_bridge::data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        auto const available = request_body_.size() - request_body_head_;
        if (available > 0)
        {
            auto const n = (std::min)(available, length);
            std::memcpy(buf, request_body_.data() + request_body_head_, n);
            request_body_head_ += n;
            request_bytes_consumed_ += n;
            if (request_body_head_ == request_body_.size())
            {
                request_body_.clear();
                request_body_head_ = 0;
            }
            if (request_eof_ && request_body_.empty())
            {
                *flags |= http2_bridge::data_flag_eof;
                request_eof_delivered_ = true;
            }
            state_event_.notify_all();
            return static_cast<std::ptrdiff_t>(n);
        }
        if (request_eof_)
        {
            *flags |= http2_bridge::data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        provider_deferred_ = true;
        return http2_bridge::data_deferred;
    }
} // namespace httplib::client
