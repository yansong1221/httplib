#include "http/response_parser.h"
#include "http/error.h"
#include "http/picohttpparser.h"
#include <algorithm>
#include <cstring>
#include <string_view>
#include <utility>

namespace httplib::http
{
    response_parser::response_parser() : message_() {}

    response_parser::response_parser(response_parser&& other) noexcept
        : head_parser(std::move(other))
        , message_(std::move(other.message_))
        , skip_(other.skip_)
        , body_mode_(other.body_mode_)
    {
    }

    response_parser&
    response_parser::operator=(response_parser&& other) noexcept
    {
        if (this != &other)
        {
            head_parser::operator=(std::move(other));
            message_ = std::move(other.message_);
            skip_ = other.skip_;
            body_mode_ = other.body_mode_;
        }
        return *this;
    }

    response_parser::~response_parser() = default;

    bool
    response_parser::try_parse_head(char const* data,
                                    std::size_t len,
                                    bool /*allow_borrow*/,
                                    std::size_t last_len,
                                    std::size_t& consumed,
                                    bool& incomplete,
                                    boost::system::error_code& ec)
    {
        incomplete = false;
        consumed = 0;
        ec.clear();

        std::size_t num_headers = pico_headers_.size();
        int minor_version = 0;
        int status_code = 0;
        char const* reason = nullptr;
        std::size_t reason_len = 0;

        int const r = pico::phr_parse_response(data,
                                               len,
                                               &minor_version,
                                               &status_code,
                                               &reason,
                                               &reason_len,
                                               pico_headers_.data(),
                                               &num_headers,
                                               last_len);
        if (r == -2)
        {
            incomplete = true;
            return false;
        }
        if (r < 0)
        {
            ec = make_error_code(error::bad_line_ending);
            return false;
        }

        auto const head_len = static_cast<std::size_t>(r);
        if (head_len > header_limit_)
        {
            ec = make_error_code(error::header_limit);
            return false;
        }
        if (minor_version != 0 && minor_version != 1)
        {
            ec = make_error_code(error::bad_version);
            return false;
        }

        auto const scan = this->scan_parsed_headers(pico_headers_.data(), num_headers, message_, false);
        if (!scan.valid)
        {
            message_.clear();
            ec = make_error_code(scan.err);
            return false;
        }
        if (scan.has_transfer_encoding && !message_.chunked())
        {
            message_.clear();
            ec = make_error_code(error::bad_transfer_encoding);
            return false;
        }

        message_.version(static_cast<unsigned>(10 + minor_version));
        message_.result(static_cast<status>(status_code));
        if (reason_len != 0)
        {
            message_.reason(std::string_view(reason, reason_len));
        }

        headers_done_ = true;
        if (scan.has_content_length)
        {
            content_length_ = scan.content_length;
        }
        else
        {
            content_length_.reset();
        }

        auto const code = status_code;
        bool const no_body = skip_ || (code >= 100 && code < 200) || code == 204 || code == 304;
        if (no_body)
        {
            body_mode_ = body_mode::none;
            body_done_ = true;
        }
        else if (scan.has_transfer_encoding)
        {
            body_mode_ = body_mode::chunked;
            body_done_ = false;
            remaining_ = 0;
            decoder_.reset();
        }
        else if (scan.has_content_length)
        {
            remaining_ = scan.content_length;
            if (scan.content_length == 0)
            {
                body_mode_ = body_mode::none;
                body_done_ = true;
            }
            else
            {
                body_mode_ = body_mode::content_length;
                body_done_ = false;
            }
        }
        else
        {
            // 响应未声明长度也未分块：由连接关闭定界。
            body_mode_ = body_mode::eof;
            body_done_ = false;
        }
        consumed = head_len;
        return true;
    }

    bool
    response_parser::keep_alive() const noexcept
    {
        if (!headers_done_)
        {
            return false;
        }
        if (body_mode_ == body_mode::eof)
        {
            return false;
        }
        return message_.keep_alive();
    }

    void
    response_parser::check_head_body_limit_impl(boost::system::error_code& ec)
    {
        if (headers_done_ && body_mode_ == body_mode::content_length && remaining_ > body_limit_)
        {
            ec = make_error_code(error::body_limit);
        }
    }

    std::size_t
    response_parser::feed_body(char const* data, std::size_t len, boost::system::error_code& ec)
    {
        ec.clear();
        if (body_done_ || len == 0)
        {
            return 0;
        }

        if (body_mode_ == body_mode::content_length)
        {
            auto& body = message_.body();
            if (body.size == 0 || remaining_ == 0)
            {
                if (!body_done_)
                {
                    ec = error::need_buffer;
                }
                return 0;
            }
            auto const n = (std::min)({ len, body.size, static_cast<std::size_t>(remaining_) });
            if (n == 0)
            {
                ec = error::need_buffer;
                return 0;
            }
            std::memcpy(body.data, data, n);
            body.data = static_cast<char*>(body.data) + n;
            body.size -= n;
            remaining_ -= n;
            body_bytes_ += n;
            if (remaining_ == 0)
            {
                body_done_ = true;
            }
            return n;
        }

        if (body_mode_ == body_mode::eof)
        {
            auto& body = message_.body();
            if (body.size == 0)
            {
                ec = error::need_buffer;
                return 0;
            }
            auto const n = (std::min)(len, body.size);
            if (body_bytes_ + n > body_limit_)
            {
                ec = make_error_code(error::body_limit);
                return 0;
            }
            if (n != 0)
            {
                std::memcpy(body.data, data, n);
                body.data = static_cast<char*>(body.data) + n;
                body.size -= n;
                body_bytes_ += n;
            }
            return n;
        }

        if (body_mode_ == body_mode::chunked)
        {
            return feed_chunked(data, len, ec);
        }

        return 0;
    }

    std::size_t
    response_parser::feed_chunked(char const* data, std::size_t len, boost::system::error_code& ec)
    {
        ec.clear();
        auto& body = message_.body();
        if (body.size == 0)
        {
            ec = error::need_buffer;
            return 0;
        }

        auto const input = (std::min)(len, body.size);
        auto const r
            = decoder_.feed(data, input, static_cast<char*>(body.data), body.size, body_bytes_, body_limit_, ec);
        body.data = static_cast<char*>(body.data) + r.produced;
        body.size -= r.produced;
        if (decoder_.done())
        {
            body_done_ = true;
        }
        return r.consumed;
    }

    void
    response_parser::finish_eof(boost::system::error_code& ec) noexcept
    {
        ec.clear();
        if (body_done_)
        {
            return;
        }
        if (!headers_done_)
        {
            ec = got_some() ? make_error_code(error::partial_message) : make_error_code(error::end_of_stream);
            return;
        }
        if (body_mode_ == body_mode::eof)
        {
            body_done_ = true;
            return;
        }
        ec = make_error_code(error::partial_message);
    }
} // namespace httplib::http
