#include "http2_exchange.hpp"
#include "http/error.h"
#include "http2_bridge.hpp"
#include "http2_session.hpp"
#include <algorithm>
#include <boost/asio/this_coro.hpp>
#include <cassert>
#include <charconv>
#include <cstring>

namespace httplib::server
{
    namespace
    {
        bool
        is_forbidden_request_header(std::string_view name) noexcept
        {
            static constexpr std::string_view forbidden[]
                = { "connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "http2-settings" };
            for (auto const f : forbidden)
            {
                if (name.size() == f.size())
                {
                    bool same = true;
                    for (std::size_t i = 0; i < name.size(); ++i)
                    {
                        if (name[i] != f[i])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (same)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool
        has_uppercase(std::string_view s) noexcept
        {
            for (char c : s)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    return true;
                }
            }
            return false;
        }

        std::optional<std::uint64_t>
        parse_content_length(std::string_view s) noexcept
        {
            if (s.empty())
            {
                return std::nullopt;
            }
            std::uint64_t value = 0;
            auto const res = std::from_chars(s.data(), s.data() + s.size(), value);
            if (res.ec != std::errc {} || res.ptr != s.data() + s.size())
            {
                return std::nullopt;
            }
            return value;
        }
    } // namespace

    http2_exchange::http2_exchange(http2_session& connection,
                                   std::int32_t stream_id,
                                   std::uint64_t header_limit,
                                   std::uint64_t body_limit) noexcept
        : connection_(connection)
        , stream_id_(stream_id)
        , header_limit_(header_limit)
        , body_limit_(body_limit)
        , request_msg_(httplib::http::request_message::allocator_type { arena_.resource() })
    {
    }

    http2_exchange::~http2_exchange() = default;

    void
    http2_exchange::begin_headers(bool /*trailers*/) noexcept
    {
    }

    void
    http2_exchange::on_header(std::string_view name, std::string_view value, bool trailers)
    {
        if (trailers)
        {
            if (!name.empty() && name.front() == ':')
            {
                malformed_ = true;
                return;
            }
            request_msg_.insert(name, value);
            return;
        }

        header_bytes_ += name.size() + value.size() + 32;
        if (header_bytes_ > header_limit_)
        {
            header_too_large_ = true;
            return;
        }
        if (has_uppercase(name))
        {
            malformed_ = true;
            return;
        }
        if (!name.empty() && name.front() == ':')
        {
            if (name == ":method")
            {
                request_msg_.method_string(value);
                has_method_ = true;
            }
            else if (name == ":path")
            {
                request_msg_.target(value);
                has_path_ = true;
            }
            else if (name == ":scheme")
            {
                has_scheme_ = true;
            }
            else if (name == ":authority")
            {
                has_authority_ = true;
                request_msg_.set(httplib::http::field::host, value);
            }
            else
            {
                malformed_ = true;
            }
            return;
        }
        if (is_forbidden_request_header(name))
        {
            malformed_ = true;
            return;
        }
        if (name == "te")
        {
            // RFC 9113 §8.2.2：请求里的 TE 只允许 "trailers"。
            if (value != "trailers")
            {
                malformed_ = true;
                return;
            }
        }
        request_msg_.insert(name, value);
    }

    void
    http2_exchange::finish_headers(bool trailers, bool end_stream)
    {
        if (trailers)
        {
            if (end_stream)
            {
                request_ended_ = true;
                wake_readers();
            }
            return;
        }
        headers_done_ = true;
        request_msg_.version(20);
        request_msg_.keep_alive(true);

        // CONNECT 是 authority-form，没有 :scheme/:path；其他方法三者都必须有。
        auto const is_connect = request_msg_.method() == httplib::http::method::connect;
        if (!has_method_ || (!is_connect && (!has_scheme_ || !has_path_)) || request_msg_.target().empty())
        {
            malformed_ = true;
        }
        if (!has_authority_)
        {
            // HTTP/2 要求 :authority 或 Host；缺省沿用 Host 头（若客户端只发了 Host）。
            if (request_msg_.find(httplib::http::field::host) != request_msg_.end())
            {
                has_authority_ = true;
            }
        }
        if (!malformed_)
        {
            auto const range = request_msg_.equal_range("content-length");
            std::optional<std::uint64_t> parsed;
            for (auto it = range.first; it != range.second; ++it)
            {
                auto const value = parse_content_length(it->value());
                if (!value)
                {
                    malformed_ = true;
                    break;
                }
                if (parsed && *parsed != *value)
                {
                    malformed_ = true;
                    break;
                }
                parsed = *value;
            }
            content_length_ = parsed;
            if (content_length_ && *content_length_ > body_limit_)
            {
                body_too_large_ = true;
            }
        }
        if (end_stream)
        {
            if (content_length_ && *content_length_ != 0)
            {
                // 声明了 Content-Length 却在 HEADERS 上直接 END_STREAM，没有任何请求体。
                malformed_ = true;
            }
            request_ended_ = true;
        }
        wake_readers();
    }

    void
    http2_exchange::on_data(unsigned char const* data, std::size_t len)
    {
        if (!headers_done_ || len == 0)
        {
            return;
        }
        body_received_ += len;
        if (body_too_large_ || body_received_ > body_limit_)
        {
            body_too_large_ = true;
            if (!body_error_)
            {
                body_error_ = make_error_code(httplib::http::error::body_limit);
            }
            // 超限数据直接丢弃，但必须归还接收窗口，避免拖死同一连接上的其他流。
            connection_.consume_request_data(stream_id_, len);
            wake_readers();
            return;
        }
        request_body_buf_.append(reinterpret_cast<char const*>(data), len);
        wake_readers();
    }

    void
    http2_exchange::on_end_stream() noexcept
    {
        if (headers_done_ && content_length_ && body_received_ != *content_length_ && !body_error_)
        {
            // RFC 9113 §8.2.1：实际收到的 DATA 字节数必须与 Content-Length 一致。
            body_error_ = make_error_code(httplib::http::error::bad_content_length);
        }
        request_ended_ = true;
        wake_readers();
    }

    void
    http2_exchange::on_stream_closed(std::uint32_t /*error_code*/) noexcept
    {
        closed_ = true;
        wake_readers();
        wake_writers();
    }

    void
    http2_exchange::on_connection_closed() noexcept
    {
        connection_closed_ = true;
        wake_readers();
        wake_writers();
    }

    void
    http2_exchange::clear_pending_request_bytes() noexcept
    {
        request_body_buf_.clear();
        request_body_head_ = 0;
    }

    void
    http2_exchange::wake_readers() noexcept
    {
        if (body_event_)
        {
            body_event_->notify_all();
        }
    }

    void
    http2_exchange::wake_writers() noexcept
    {
        if (progress_event_)
        {
            progress_event_->notify_all();
        }
    }

    void
    http2_exchange::arm_timer(std::unique_ptr<timeout_scheduler::entry>& timer,
                              std::uint64_t& token,
                              std::chrono::steady_clock::duration timeout,
                              bool is_read)
    {
        if (!timer)
        {
            timer = std::make_unique<timeout_scheduler::entry>(connection_.scheduler());
            timer->bind(shared_from_this(),
                        is_read ? &http2_exchange::on_read_timeout : &http2_exchange::on_write_timeout);
        }
        ++token;
        timer->schedule_after(timeout, token);
    }

    void
    http2_exchange::cancel_timer(std::unique_ptr<timeout_scheduler::entry>& timer, std::uint64_t& token) noexcept
    {
        if (timer)
        {
            ++token;
            timer->cancel();
        }
    }

    void
    http2_exchange::on_read_timeout(void* owner, std::uint64_t token)
    {
        static_cast<http2_exchange*>(owner)->handle_timeout(token, true);
    }

    void
    http2_exchange::on_write_timeout(void* owner, std::uint64_t token)
    {
        static_cast<http2_exchange*>(owner)->handle_timeout(token, false);
    }

    void
    http2_exchange::handle_timeout(std::uint64_t token, bool is_read)
    {
        auto& current = is_read ? read_token_ : write_token_;
        if (current != token)
        {
            return;
        }
        ++current;
        if (is_read)
        {
            read_timed_out_ = true;
        }
        else
        {
            write_timed_out_ = true;
        }
        wake_readers();
        wake_writers();
        if (!is_closed())
        {
            connection_.cancel_stream(stream_id_);
        }
    }

    net::any_io_executor
    http2_exchange::executor() const noexcept
    {
        return connection_.executor();
    }

    trusted_proxies const*
    http2_exchange::get_trusted_proxies() const
    {
        return connection_.get_trusted_proxies();
    }

    httplib::http::request_message&
    http2_exchange::request_message()
    {
        return request_msg_;
    }

    httplib::http::request_message const&
    http2_exchange::request_message() const
    {
        return request_msg_;
    }

    std::optional<std::uint64_t>
    http2_exchange::request_content_length() const
    {
        return content_length_;
    }

    bool
    http2_exchange::request_body_done() const
    {
        return request_ended_ && pending_request_bytes() == 0;
    }

    net::awaitable<std::size_t>
    http2_exchange::read_request_body(net::mutable_buffer buf, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http2_exchange::read_request_body must run on the connection's core executor");
#endif
        ec.clear();
        if (buf.size() == 0)
        {
            co_return 0;
        }

        for (;;)
        {
            if (body_error_)
            {
                ec = body_error_;
                co_return 0;
            }
            if (pending_request_bytes() != 0)
            {
                auto const avail = pending_request_bytes();
                auto const n = (std::min)(buf.size(), avail);
                std::memcpy(buf.data(), request_body_buf_.data() + request_body_head_, n);
                request_body_head_ += n;
                if (request_body_head_ == request_body_buf_.size())
                {
                    request_body_buf_.clear();
                    request_body_head_ = 0;
                }
                if (!is_closed())
                {
                    connection_.consume_request_data(stream_id_, n);
                }
                co_return n;
            }
            if (request_ended_)
            {
                co_return 0;
            }
            if (is_closed())
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return 0;
            }
            if (!body_event_)
            {
                body_event_.emplace(connection_.executor());
            }
            auto const timeout = connection_.read_timeout();
            read_timed_out_ = false;
            arm_timer(read_timer_, read_token_, timeout, true);
            auto const result = co_await body_event_->wait();
            cancel_timer(read_timer_, read_token_);
            if (read_timed_out_)
            {
                read_timed_out_ = false;
                ec = boost::system::errc::make_error_code(boost::system::errc::timed_out);
                co_return 0;
            }
            if (result == httplib::util::async_event::wait_result::closed)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return 0;
            }
        }
    }

    net::awaitable<void>
    http2_exchange::write_response_head(httplib::http::response_message& msg,
                                        bool headers_only,
                                        boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http2_exchange::write_response_head must run on the connection's core executor");
#endif
        ec.clear();
        if (is_closed())
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (response_headers_sent_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        auto const code = msg.result_int();
        if (code >= 100 && code < 200)
        {
            // 1xx 信息响应：提交不带 END_STREAM 的 HEADERS，不关闭发送方向。
            if (!connection_.submit_informational(stream_id_, msg))
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
                co_return;
            }
            informational_response_ = true;
            co_return;
        }

        auto const no_body
            = headers_only || code == 204 || code == 304 || msg[httplib::http::field::content_length] == "0";
        if (!connection_.submit_response(stream_id_, msg, no_body))
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
            co_return;
        }
        response_headers_sent_ = true;
        if (no_body)
        {
            no_body_response_ = true;
            response_eof_ = true;
            response_eof_published_ = true;
        }
    }

    net::awaitable<void>
    http2_exchange::write_response_body(net::const_buffer data, bool more, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "http2_exchange::write_response_body must run on the connection's core executor");
#endif
        ec.clear();
        if (is_closed())
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (informational_response_)
        {
            // 信息响应没有 body；body_writer 的收尾空块只清掉信息响应标记。
            if (!more)
            {
                informational_response_ = false;
            }
            co_return;
        }
        if (!response_headers_sent_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
            co_return;
        }
        if (no_body_response_)
        {
            // 响应头已带 END_STREAM；后续空收尾块忽略，非空 body 属协议错误。
            if (data.size() != 0)
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            }
            co_return;
        }
        if (response_eof_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }

        if (data.size() != 0)
        {
            out_buf_.append(static_cast<char const*>(data.data()), data.size());
        }
        if (!more)
        {
            response_eof_ = true;
        }
        if (data_deferred_)
        {
            data_deferred_ = false;
            connection_.resume_response_data(stream_id_);
        }
        connection_.wake_writer();

        if (out_buf_.size() == out_head_ && (!response_eof_ || response_eof_published_))
        {
            co_return;
        }

        if (!progress_event_)
        {
            progress_event_.emplace(connection_.executor());
        }
        auto const timeout = connection_.write_timeout();
        write_timed_out_ = false;
        arm_timer(write_timer_, write_token_, timeout, false);
        for (;;)
        {
            if (is_closed())
            {
                cancel_timer(write_timer_, write_token_);
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (write_timed_out_)
            {
                write_timed_out_ = false;
                cancel_timer(write_timer_, write_token_);
                ec = boost::system::errc::make_error_code(boost::system::errc::timed_out);
                co_return;
            }
            if (out_buf_.size() == out_head_ && (!response_eof_ || response_eof_published_))
            {
                break;
            }
            auto const result = co_await progress_event_->wait();
            if (result == httplib::util::async_event::wait_result::closed)
            {
                break;
            }
        }
        cancel_timer(write_timer_, write_token_);
    }

    void
    http2_exchange::reset_response_writer() noexcept
    {
        out_buf_.clear();
        out_head_ = 0;
        response_headers_sent_ = false;
        response_eof_ = false;
        response_eof_published_ = false;
        no_body_response_ = false;
        informational_response_ = false;
        data_deferred_ = false;
    }

    std::ptrdiff_t
    http2_exchange::on_read_response_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept
    {
        auto const avail = out_buf_.size() - out_head_;
        if (avail == 0)
        {
            if (response_eof_)
            {
                response_eof_published_ = true;
                *flags |= http2_bridge::data_flag_eof;
                wake_writers();
                return 0;
            }
            data_deferred_ = true;
            return http2_bridge::data_deferred;
        }
        auto const n = (std::min)(length, avail);
        std::memcpy(buf, out_buf_.data() + out_head_, n);
        out_head_ += n;
        if (out_head_ == out_buf_.size())
        {
            out_buf_.clear();
            out_head_ = 0;
        }
        if (out_buf_.size() == out_head_ && response_eof_)
        {
            response_eof_published_ = true;
            *flags |= http2_bridge::data_flag_eof;
        }
        wake_writers();
        return static_cast<std::ptrdiff_t>(n);
    }

    void
    http2_exchange::abort_stream(std::uint32_t error_code) noexcept
    {
        if (is_closed())
        {
            return;
        }
        connection_.reset_stream(stream_id_, error_code);
        closed_ = true;
        wake_readers();
        wake_writers();
    }
} // namespace httplib::server
