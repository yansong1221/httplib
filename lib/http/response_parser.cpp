#include "http/response_parser.h"
#include "http/error.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace httplib::detail
{
    response_parser::response_parser() : message_()
    {
        llhttp_init(&llhttp_, HTTP_RESPONSE, &settings());
        llhttp_.data = this;
    }

    response_parser::response_parser(response_parser&& other) noexcept
        : llhttp_(other.llhttp_)
        , message_(std::move(other.message_))
        , reason_(std::move(other.reason_))
        , field_(std::move(other.field_))
        , value_(std::move(other.value_))
        , header_limit_(other.header_limit_)
        , body_limit_(other.body_limit_)
        , header_bytes_(other.header_bytes_)
        , body_bytes_(other.body_bytes_)
        , remaining_(other.remaining_)
        , content_length_(other.content_length_)
        , headers_done_(other.headers_done_)
        , body_done_(other.body_done_)
        , skip_(other.skip_)
        , chunk_resumed_(other.chunk_resumed_)
        , body_limit_exceeded_(other.body_limit_exceeded_)
        , body_mode_(other.body_mode_)
    {
        llhttp_.data = this;
    }

    response_parser&
    response_parser::operator=(response_parser&& other) noexcept
    {
        if (this != &other)
        {
            llhttp_ = other.llhttp_;
            llhttp_.data = this;
            message_ = std::move(other.message_);
            reason_ = std::move(other.reason_);
            field_ = std::move(other.field_);
            value_ = std::move(other.value_);
            header_limit_ = other.header_limit_;
            body_limit_ = other.body_limit_;
            header_bytes_ = other.header_bytes_;
            body_bytes_ = other.body_bytes_;
            remaining_ = other.remaining_;
            content_length_ = other.content_length_;
            headers_done_ = other.headers_done_;
            body_done_ = other.body_done_;
            skip_ = other.skip_;
            chunk_resumed_ = other.chunk_resumed_;
            body_limit_exceeded_ = other.body_limit_exceeded_;
            body_mode_ = other.body_mode_;
        }
        return *this;
    }

    response_parser::~response_parser() = default;

    llhttp_settings_t const&
    response_parser::settings()
    {
        static llhttp_settings_t const s = []
        {
            llhttp_settings_t settings;
            llhttp_settings_init(&settings);
            settings.on_status = &response_parser::on_status;
            settings.on_header_field = &response_parser::on_header_field;
            settings.on_header_value = &response_parser::on_header_value;
            settings.on_header_value_complete = &response_parser::on_header_value_complete;
            settings.on_headers_complete = &response_parser::on_headers_complete;
            settings.on_body = &response_parser::on_body;
            settings.on_message_complete = &response_parser::on_message_complete;
            return settings;
        }();
        return s;
    }

    int
    response_parser::on_status(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        self.reason_.append(at, len);
        return HPE_OK;
    }

    int
    response_parser::on_header_field(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        self.field_.append(at, len);
        return HPE_OK;
    }

    int
    response_parser::on_header_value(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        self.value_.append(at, len);
        return HPE_OK;
    }

    int
    response_parser::on_header_value_complete(llhttp_t* p)
    {
        auto& self = from(p);
        self.message_.insert(std::string_view(self.field_.data(), self.field_.size()),
                             std::string_view(self.value_.data(), self.value_.size()));
        self.field_.clear();
        self.value_.clear();
        return HPE_OK;
    }

    int
    response_parser::on_headers_complete(llhttp_t* p)
    {
        auto& self = from(p);

        self.field_.clear();
        self.value_.clear();

        auto const version
            = static_cast<unsigned>(llhttp_get_http_major(p)) * 10u + static_cast<unsigned>(llhttp_get_http_minor(p));
        self.message_.version(version);
        self.message_.result(static_cast<httplib::status>(p->status_code));
        if (!self.reason_.empty())
        {
            self.message_.reason(self.reason_);
        }

        self.headers_done_ = true;
        if ((p->flags & F_CONTENT_LENGTH) != 0)
        {
            self.content_length_ = static_cast<std::uint64_t>(p->content_length);
        }

        auto const code = p->status_code;
        bool const no_body = self.skip_ || (code >= 100 && code < 200) || code == 204 || code == 304;
        if (no_body)
        {
            self.body_mode_ = body_mode::none;
            self.body_done_ = true;
        }
        else if ((p->flags & F_CHUNKED) != 0)
        {
            self.body_mode_ = body_mode::chunked;
            self.body_done_ = false;
        }
        else if ((p->flags & F_CONTENT_LENGTH) != 0)
        {
            auto const len = static_cast<std::uint64_t>(p->content_length);
            self.remaining_ = len;
            if (len == 0)
            {
                self.body_mode_ = body_mode::none;
                self.body_done_ = true;
            }
            else
            {
                self.body_mode_ = body_mode::content_length;
                self.body_done_ = false;
            }
        }
        else
        {
            // 响应未声明长度也未分块：由连接关闭定界。
            self.body_mode_ = body_mode::eof;
            self.body_done_ = false;
        }

        // 停在头部结束处，剩余字节（body 前缀）留给连接级读缓冲。
        return HPE_PAUSED;
    }

    int
    response_parser::on_body(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        if (self.body_bytes_ + len > self.body_limit_)
        {
            self.body_limit_exceeded_ = true;
            llhttp_set_error_reason(p, "body limit exceeded");
            return HPE_USER;
        }
        if (len > self.out_capacity_ - self.out_produced_)
        {
            llhttp_set_error_reason(p, "body output overflow");
            return HPE_USER;
        }
        if (len != 0)
        {
            std::memcpy(self.out_ptr_ + self.out_produced_, at, len);
            self.out_produced_ += len;
            self.body_bytes_ += len;
        }
        return HPE_OK;
    }

    int
    response_parser::on_message_complete(llhttp_t* p)
    {
        auto& self = from(p);
        self.body_done_ = true;
        return HPE_PAUSED;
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

    std::size_t
    response_parser::feed_head(char const* data, std::size_t len, boost::system::error_code& ec)
    {
        ec.clear();
        if (headers_done_ || len == 0)
        {
            return 0;
        }

        auto const err = llhttp_execute(&llhttp_, data, len);
        char const* pos = llhttp_get_error_pos(&llhttp_);
        std::size_t consumed = len;
        if (err != HPE_OK)
        {
            if (pos >= data && pos <= data + len)
            {
                consumed = static_cast<std::size_t>(pos - data);
            }
        }

        header_bytes_ += consumed;
        if (err != HPE_OK && err != HPE_PAUSED)
        {
            ec = map_error(err);
            return consumed;
        }
        if (err == HPE_PAUSED && !headers_done_)
        {
            ec = make_error_code(httplib::detail::http_error::bad_line_ending);
            return consumed;
        }
        if (header_bytes_ > header_limit_)
        {
            ec = make_error_code(httplib::detail::http_error::header_limit);
            return consumed;
        }
        if (headers_done_ && body_mode_ == body_mode::content_length && remaining_ > body_limit_)
        {
            ec = make_error_code(httplib::detail::http_error::body_limit);
            return consumed;
        }
        return consumed;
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
                    ec = httplib::detail::http_error::need_buffer;
                }
                return 0;
            }
            auto const n = (std::min)({ len, body.size, static_cast<std::size_t>(remaining_) });
            if (n == 0)
            {
                ec = httplib::detail::http_error::need_buffer;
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
                ec = httplib::detail::http_error::need_buffer;
                return 0;
            }
            auto const n = (std::min)(len, body.size);
            if (body_bytes_ + n > body_limit_)
            {
                ec = make_error_code(httplib::detail::http_error::body_limit);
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
            ec = httplib::detail::http_error::need_buffer;
            return 0;
        }

        resume_chunked();

        auto const input = (std::min)(len, body.size);
        out_ptr_ = static_cast<char*>(body.data);
        out_capacity_ = body.size;
        out_produced_ = 0;

        auto const err = llhttp_execute(&llhttp_, data, input);

        auto const produced = out_produced_;
        out_ptr_ = nullptr;
        out_capacity_ = 0;
        out_produced_ = 0;

        body.data = static_cast<char*>(body.data) + produced;
        body.size -= produced;

        char const* pos = llhttp_get_error_pos(&llhttp_);
        std::size_t consumed = input;
        if (err != HPE_OK)
        {
            if (pos >= data && pos <= data + input)
            {
                consumed = static_cast<std::size_t>(pos - data);
            }
        }

        if (body_limit_exceeded_)
        {
            ec = make_error_code(httplib::detail::http_error::body_limit);
            return consumed;
        }
        if (err == HPE_OK)
        {
            return consumed;
        }
        if (err == HPE_PAUSED && body_done_)
        {
            return consumed;
        }
        ec = map_error(err);
        return consumed;
    }

    void
    response_parser::resume_chunked() noexcept
    {
        if (body_mode_ != body_mode::chunked || chunk_resumed_)
        {
            return;
        }
        if (llhttp_get_errno(&llhttp_) == HPE_PAUSED)
        {
            llhttp_resume(&llhttp_);
            chunk_resumed_ = true;
        }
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
            ec = got_some() ? make_error_code(httplib::detail::http_error::partial_message)
                            : make_error_code(httplib::detail::http_error::end_of_stream);
            return;
        }
        if (body_mode_ == body_mode::eof)
        {
            body_done_ = true;
            return;
        }
        ec = make_error_code(httplib::detail::http_error::partial_message);
    }

    boost::system::error_code
    response_parser::map_error(llhttp_errno_t err)
    {
        switch (err)
        {
            case HPE_INVALID_VERSION:
            case HPE_INVALID_CONSTANT:
                return make_error_code(httplib::detail::http_error::bad_version);
            case HPE_LF_EXPECTED:
            case HPE_CR_EXPECTED:
            case HPE_STRICT:
                return make_error_code(httplib::detail::http_error::bad_line_ending);
            case HPE_INVALID_CONTENT_LENGTH:
            case HPE_UNEXPECTED_CONTENT_LENGTH:
                return make_error_code(httplib::detail::http_error::bad_content_length);
            case HPE_INVALID_CHUNK_SIZE:
                return make_error_code(httplib::detail::http_error::bad_chunk);
            case HPE_INVALID_TRANSFER_ENCODING:
                return make_error_code(httplib::detail::http_error::bad_transfer_encoding);
            case HPE_INVALID_HEADER_TOKEN:
            case HPE_UNEXPECTED_SPACE:
                return make_error_code(httplib::detail::http_error::bad_field);
            case HPE_INVALID_STATUS:
                return make_error_code(httplib::detail::http_error::bad_status);
            case HPE_INVALID_EOF_STATE:
            case HPE_CLOSED_CONNECTION:
                return make_error_code(httplib::detail::http_error::end_of_stream);
            default:
                return make_error_code(httplib::detail::http_error::bad_line_ending);
        }
    }
} // namespace httplib::detail
