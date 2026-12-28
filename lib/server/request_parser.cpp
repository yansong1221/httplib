#include "request_parser.hpp"
#include "http/error.h"
#include <algorithm>
#include <boost/system/error_code.hpp>
#include <cstring>
#include <utility>

namespace httplib::server
{

    server_request_parser::server_request_parser(std::pmr::memory_resource* arena,
                                                 std::uint64_t header_limit,
                                                 std::uint64_t body_limit)
        : arena_(arena)
        , header_limit_(header_limit)
        , body_limit_(body_limit)
        , message_(httplib::http::allocator<char> { arena })
        , url_(arena)
        , field_(arena)
    {
        llhttp_init(&llhttp_, HTTP_REQUEST, &settings());
        llhttp_.data = this;
    }

    server_request_parser::server_request_parser(server_request_parser&& other) noexcept
        : arena_(other.arena_)
        , header_limit_(other.header_limit_)
        , body_limit_(other.body_limit_)
        , header_bytes_(other.header_bytes_)
        , body_bytes_(other.body_bytes_)
        , remaining_(other.remaining_)
        , content_length_value_(other.content_length_value_)
        , content_length_(other.content_length_)
        , headers_done_(other.headers_done_)
        , body_done_(other.body_done_)
        , chunk_resumed_(other.chunk_resumed_)
        , body_limit_exceeded_(other.body_limit_exceeded_)
        , body_mode_(other.body_mode_)
        , llhttp_(other.llhttp_)
        , message_(std::move(other.message_))
        , url_(std::move(other.url_))
        , field_(std::move(other.field_))
    {
        // message_ 移动后其内部 entry 地址已变化，丢弃从中取得的旧值缓冲指针。
        value_sink_ = nullptr;
        llhttp_.data = this;
    }

    void
    server_request_parser::restart(std::pmr::memory_resource* arena,
                                   std::uint64_t header_limit,
                                   std::uint64_t body_limit)
    {
        arena_ = arena;
        header_limit_ = header_limit;
        body_limit_ = body_limit;
        header_bytes_ = 0;
        body_bytes_ = 0;
        remaining_ = 0;
        content_length_value_ = 0;
        content_length_.reset();
        headers_done_ = false;
        body_done_ = false;
        chunk_resumed_ = false;
        body_limit_exceeded_ = false;
        body_mode_ = body_mode::none;
        llhttp_reset(&llhttp_);
        llhttp_.data = this;
        value_sink_ = nullptr;
        message_.clear();
        url_.clear();
        field_.clear();
    }

    server_request_parser::~server_request_parser() = default;

    llhttp_settings_t const&
    server_request_parser::settings()
    {
        static llhttp_settings_t const s = []
        {
            llhttp_settings_t settings;
            llhttp_settings_init(&settings);
            settings.on_url = &server_request_parser::on_url;
            settings.on_header_field = &server_request_parser::on_header_field;
            settings.on_header_field_complete = &server_request_parser::on_header_field_complete;
            settings.on_header_value = &server_request_parser::on_header_value;
            settings.on_header_value_complete = &server_request_parser::on_header_value_complete;
            settings.on_headers_complete = &server_request_parser::on_headers_complete;
            settings.on_body = &server_request_parser::on_body;
            settings.on_message_complete = &server_request_parser::on_message_complete;
            return settings;
        }();
        return s;
    }

    int
    server_request_parser::on_url(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        self.url_.append(at, len);
        return HPE_OK;
    }

    int
    server_request_parser::on_header_field(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        self.field_.append(at, len);
        return HPE_OK;
    }

    int
    server_request_parser::on_header_field_complete(llhttp_t* p)
    {
        auto& self = from(p);
        // 头名到齐后插入 entry，后续 on_header_value 直接追加到它的 value_text，
        // 不再经过额外的暂存字符串与二次复制。
        self.value_sink_ = self.message_.begin_header(std::string_view(self.field_.data(), self.field_.size()));
        self.field_.clear();
        return HPE_OK;
    }

    int
    server_request_parser::on_header_value(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        if (self.value_sink_)
        {
            self.value_sink_->append(at, len);
        }
        return HPE_OK;
    }

    int
    server_request_parser::on_header_value_complete(llhttp_t* p)
    {
        from(p).value_sink_ = nullptr;
        return HPE_OK;
    }

    int
    server_request_parser::on_headers_complete(llhttp_t* p)
    {
        auto& self = from(p);

        // 正常路径下 value_complete 已断开值缓冲；这里兜底清理，避免残留悬垂指针。
        self.field_.clear();
        self.value_sink_ = nullptr;

        char const* method_name = llhttp_method_name(static_cast<llhttp_method_t>(p->method));
        self.message_.method_string(std::string_view(method_name, std::strlen(method_name)));
        self.message_.target(std::move(self.url_));
        auto const version
            = static_cast<unsigned>(llhttp_get_http_major(p)) * 10u + static_cast<unsigned>(llhttp_get_http_minor(p));
        self.message_.version(version);

        self.headers_done_ = true;
        if ((p->flags & F_CHUNKED) != 0)
        {
            self.body_mode_ = body_mode::chunked;
            self.content_length_.reset();
            self.remaining_ = 0;
            self.body_done_ = false;
        }
        else if ((p->flags & F_CONTENT_LENGTH) != 0)
        {
            auto const len = static_cast<std::uint64_t>(p->content_length);
            self.content_length_ = len;
            self.content_length_value_ = len;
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
            self.body_mode_ = body_mode::none;
            self.body_done_ = true;
        }

        // 停在头部结束处：后续 body 由 session 按模式直接读取，剩余字节
        // （body 前缀或管道化的下一请求）由连接级读缓冲保留。
        return HPE_PAUSED;
    }

    int
    server_request_parser::on_body(llhttp_t* p, char const* at, std::size_t len)
    {
        auto& self = from(p);
        if (self.body_bytes_ + len > self.body_limit_)
        {
            self.body_limit_exceeded_ = true;
            llhttp_set_error_reason(p, "body limit exceeded");
            return HPE_USER;
        }
        // feed_chunked() 的调用方保证一次喂入不超过目标剩余容量，且 on_body
        // 的产出总量不会超过喂入长度。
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
    server_request_parser::on_message_complete(llhttp_t* p)
    {
        auto& self = from(p);
        self.body_done_ = true;
        // 暂停而不是继续解析下一个消息，配合连接级读缓冲保留管道化的后续请求。
        return HPE_PAUSED;
    }

    std::size_t
    server_request_parser::feed_head(char const* data, std::size_t len, boost::system::error_code& ec)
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
            ec = make_error_code(httplib::http::error::bad_line_ending);
            return consumed;
        }
        if (header_bytes_ > header_limit_)
        {
            ec = make_error_code(httplib::http::error::header_limit);
            return consumed;
        }
        if (headers_done_ && body_mode_ == body_mode::content_length && content_length_value_ > body_limit_)
        {
            ec = make_error_code(httplib::http::error::body_limit);
            return consumed;
        }
        return consumed;
    }

    void
    server_request_parser::consume_content_body(std::size_t n) noexcept
    {
        remaining_ -= n;
        if (remaining_ == 0)
        {
            body_done_ = true;
        }
    }

    void
    server_request_parser::resume_chunked() noexcept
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

    server_request_parser::chunk_result
    server_request_parser::feed_chunked(char const* data,
                                        std::size_t len,
                                        char* out,
                                        std::size_t out_capacity,
                                        boost::system::error_code& ec)
    {
        ec.clear();
        chunk_result result;
        if (body_done_ || len == 0 || out_capacity == 0)
        {
            return result;
        }

        resume_chunked();

        out_ptr_ = out;
        out_capacity_ = out_capacity;
        out_produced_ = 0;

        auto const err = llhttp_execute(&llhttp_, data, len);

        result.produced = out_produced_;
        out_ptr_ = nullptr;
        out_capacity_ = 0;
        out_produced_ = 0;

        char const* pos = llhttp_get_error_pos(&llhttp_);
        if (err == HPE_OK)
        {
            result.consumed = len;
        }
        else if (pos >= data && pos <= data + len)
        {
            result.consumed = static_cast<std::size_t>(pos - data);
        }
        else
        {
            result.consumed = len;
        }

        if (body_limit_exceeded_)
        {
            ec = make_error_code(httplib::http::error::body_limit);
            return result;
        }
        if (err == HPE_OK)
        {
            return result;
        }
        if (err == HPE_PAUSED && body_done_)
        {
            return result;
        }
        ec = map_error(err);
        return result;
    }

    boost::system::error_code
    server_request_parser::map_error(llhttp_errno_t err)
    {
        switch (err)
        {
            case HPE_INVALID_METHOD:
                return make_error_code(httplib::http::error::bad_method);
            case HPE_INVALID_URL:
                return make_error_code(httplib::http::error::bad_target);
            case HPE_INVALID_VERSION:
            case HPE_INVALID_CONSTANT:
                return make_error_code(httplib::http::error::bad_version);
            case HPE_LF_EXPECTED:
            case HPE_CR_EXPECTED:
            case HPE_STRICT:
                return make_error_code(httplib::http::error::bad_line_ending);
            case HPE_INVALID_CONTENT_LENGTH:
            case HPE_UNEXPECTED_CONTENT_LENGTH:
                return make_error_code(httplib::http::error::bad_content_length);
            case HPE_INVALID_CHUNK_SIZE:
                return make_error_code(httplib::http::error::bad_chunk);
            case HPE_INVALID_TRANSFER_ENCODING:
                return make_error_code(httplib::http::error::bad_transfer_encoding);
            case HPE_INVALID_HEADER_TOKEN:
            case HPE_UNEXPECTED_SPACE:
                return make_error_code(httplib::http::error::bad_field);
            default:
                return make_error_code(httplib::http::error::bad_line_ending);
        }
    }

} // namespace httplib::server
