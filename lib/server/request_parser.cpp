#include "request_parser.hpp"
#include "http/error.h"
#include "httplib/util/string_util.hpp"
#include <algorithm>
#include <array>
#include <boost/system/error_code.hpp>
#include <cstring>
#include <utility>

namespace httplib::server
{
    namespace
    {
        /// llhttp 内置方法码到公共 method 枚举的直接映射；未知/扩展方法返回 unknown，
        /// 由调用方回退到按名字查表。
        httplib::http::method
        method_of(llhttp_method_t m) noexcept
        {
            switch (m)
            {
                case HTTP_DELETE:
                    return httplib::http::method::delete_;
                case HTTP_GET:
                    return httplib::http::method::get;
                case HTTP_HEAD:
                    return httplib::http::method::head;
                case HTTP_POST:
                    return httplib::http::method::post;
                case HTTP_PUT:
                    return httplib::http::method::put;
                case HTTP_CONNECT:
                    return httplib::http::method::connect;
                case HTTP_OPTIONS:
                    return httplib::http::method::options;
                case HTTP_TRACE:
                    return httplib::http::method::trace;
                case HTTP_PATCH:
                    return httplib::http::method::patch;
                default:
                    return httplib::http::method::unknown;
            }
        }

        // ---- 常见规范化请求头的直写快路径 ----
        // 只接受严格规范的请求（单空格分隔、CRLF 换行、头值 `Name: value` 且无首尾
        // OWS、无 Transfer-Encoding/重复 Content-Length）。任何不符合的输入都返回
        // false 交给 llhttp，错误分类与增量解析语义完全由 llhttp 负责。

        inline constexpr auto kTokenChars = []() constexpr
        {
            std::array<bool, 256> t {};
            for (int c = '0'; c <= '9'; ++c)
            {
                t[static_cast<unsigned char>(c)] = true;
            }
            for (int c = 'A'; c <= 'Z'; ++c)
            {
                t[static_cast<unsigned char>(c)] = true;
            }
            for (int c = 'a'; c <= 'z'; ++c)
            {
                t[static_cast<unsigned char>(c)] = true;
            }
            for (char c : "!#$%&'*+-.^_`|~")
            {
                t[static_cast<unsigned char>(c)] = true;
            }
            return t;
        }();

        inline bool
        is_tchar(char c) noexcept
        {
            return kTokenChars[static_cast<unsigned char>(c)];
        }

        inline bool
        is_field_value_char(char c) noexcept
        {
            auto const u = static_cast<unsigned char>(c);
            return u == 0x09 || static_cast<unsigned char>(u - 0x20) <= 0x5e;
        }

        inline char
        ascii_lower(char c) noexcept
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
        }

        /// 与全小写字面量做 ASCII 大小写不敏感比较（长度由调用方按字面量长度分派）。
        template <std::size_t N>
        inline bool
        ieq_lower(std::string_view s, char const (&lit)[N]) noexcept
        {
            if (s.size() != N - 1)
            {
                return false;
            }
            for (std::size_t i = 0; i < N - 1; ++i)
            {
                if (ascii_lower(s[i]) != lit[i])
                {
                    return false;
                }
            }
            return true;
        }

        /// 常见请求头名先按「长度 + 首字母」直接识别，其余再查编译期字段表。
        inline httplib::http::field
        fast_field(std::string_view name) noexcept
        {
            using F = httplib::http::field;
            auto const n = name.size();
            if (n == 0)
            {
                return httplib::http::field_from_name(name);
            }
            switch (n)
            {
                case 4:
                    if (ascii_lower(name[0]) == 'h' && ieq_lower(name, "host"))
                    {
                        return F::host;
                    }
                    if (ascii_lower(name[0]) == 'd' && ieq_lower(name, "date"))
                    {
                        return F::date;
                    }
                    break;
                case 6:
                    if (ascii_lower(name[0]) == 'a' && ieq_lower(name, "accept"))
                    {
                        return F::accept;
                    }
                    if (ascii_lower(name[0]) == 'e' && ieq_lower(name, "expect"))
                    {
                        return F::expect;
                    }
                    if (ascii_lower(name[0]) == 'o' && ieq_lower(name, "origin"))
                    {
                        return F::origin;
                    }
                    if (ascii_lower(name[0]) == 'c' && ieq_lower(name, "cookie"))
                    {
                        return F::cookie;
                    }
                    if (ascii_lower(name[0]) == 's' && ieq_lower(name, "server"))
                    {
                        return F::server;
                    }
                    break;
                case 10:
                    if (ascii_lower(name[0]) == 'c' && ieq_lower(name, "connection"))
                    {
                        return F::connection;
                    }
                    if (ascii_lower(name[0]) == 'u' && ieq_lower(name, "user-agent"))
                    {
                        return F::user_agent;
                    }
                    break;
                case 12:
                    if (ascii_lower(name[0]) == 'c' && ieq_lower(name, "content-type"))
                    {
                        return F::content_type;
                    }
                    break;
                case 13:
                    if (ascii_lower(name[0]) == 'c' && ieq_lower(name, "cache-control"))
                    {
                        return F::cache_control;
                    }
                    if (ascii_lower(name[0]) == 'i' && ieq_lower(name, "if-none-match"))
                    {
                        return F::if_none_match;
                    }
                    break;
                case 14:
                    if (ascii_lower(name[0]) == 'c' && ieq_lower(name, "content-length"))
                    {
                        return F::content_length;
                    }
                    break;
                case 15:
                    if (ascii_lower(name[0]) == 'a' && ieq_lower(name, "accept-encoding"))
                    {
                        return F::accept_encoding;
                    }
                    break;
                case 17:
                    if (ascii_lower(name[0]) == 't' && ieq_lower(name, "transfer-encoding"))
                    {
                        return F::transfer_encoding;
                    }
                    if (ascii_lower(name[0]) == 'i' && ieq_lower(name, "if-modified-since"))
                    {
                        return F::if_modified_since;
                    }
                    break;
                default:
                    break;
            }
            return httplib::http::field_from_name(name);
        }

        inline httplib::http::method
        fast_method(std::string_view m) noexcept
        {
            using httplib::http::method;
            switch (m.size())
            {
                case 3:
                    if (m == "GET")
                    {
                        return method::get;
                    }
                    if (m == "PUT")
                    {
                        return method::put;
                    }
                    break;
                case 4:
                    if (m == "POST")
                    {
                        return method::post;
                    }
                    if (m == "HEAD")
                    {
                        return method::head;
                    }
                    break;
                case 5:
                    if (m == "PATCH")
                    {
                        return method::patch;
                    }
                    if (m == "TRACE")
                    {
                        return method::trace;
                    }
                    break;
                case 6:
                    if (m == "DELETE")
                    {
                        return method::delete_;
                    }
                    break;
                case 7:
                    if (m == "OPTIONS")
                    {
                        return method::options;
                    }
                    if (m == "CONNECT")
                    {
                        return method::connect;
                    }
                    break;
                default:
                    break;
            }
            return method::unknown;
        }

        constexpr std::size_t kMaxFastHeaders = 32;

        /// 栈上头数组的同名归组判定：标准头比较枚举，未知头做大小写不敏感比较。
        inline bool
        same_header(httplib::http::fields::borrowed_header const& h,
                    httplib::http::field f,
                    std::string_view name) noexcept
        {
            if (f != httplib::http::field::unknown)
            {
                return h.field == f;
            }
            return h.field == httplib::http::field::unknown && httplib::util::iequals(h.name, name);
        }
    } // namespace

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
        , llhttp_used_(other.llhttp_used_)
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
        llhttp_used_ = false;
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

        if (auto const m = method_of(static_cast<llhttp_method_t>(p->method)); m != httplib::http::method::unknown)
        {
            self.message_.method(m);
        }
        else
        {
            char const* method_name = llhttp_method_name(static_cast<llhttp_method_t>(p->method));
            self.message_.method_string(std::string_view(method_name, std::strlen(method_name)));
        }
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

    bool
    server_request_parser::try_parse_head_fast(char const* data,
                                               std::size_t len,
                                               std::size_t& consumed,
                                               boost::system::error_code& ec)
    {
        std::string_view const text(data, len);
        auto const marker_pos = text.find("\r\n\r\n");
        if (marker_pos == std::string_view::npos)
        {
            return false;
        }
        std::size_t const header_len = marker_pos + 4;
        if (header_len > header_limit_)
        {
            return false;
        }

        auto const line_end = text.find("\r\n");
        if (line_end == std::string_view::npos || line_end > marker_pos)
        {
            return false;
        }
        auto const request_line = text.substr(0, line_end);
        auto const sp1 = request_line.find(' ');
        if (sp1 == std::string_view::npos || sp1 == 0)
        {
            return false;
        }
        auto const sp2 = request_line.find(' ', sp1 + 1);
        if (sp2 == std::string_view::npos || sp2 == sp1 + 1)
        {
            return false;
        }
        if (request_line.find(' ', sp2 + 1) != std::string_view::npos)
        {
            return false;
        }
        auto const method = fast_method(request_line.substr(0, sp1));
        if (method == httplib::http::method::unknown)
        {
            return false;
        }
        auto const target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
        for (char const c : target)
        {
            if (static_cast<unsigned char>(static_cast<unsigned char>(c) - 0x21) > (0x7e - 0x21))
            {
                return false;
            }
        }
        auto const version_sv = request_line.substr(sp2 + 1);
        unsigned version = 0;
        if (version_sv == "HTTP/1.1")
        {
            version = 11;
        }
        else if (version_sv == "HTTP/1.0")
        {
            version = 10;
        }
        else
        {
            return false;
        }

        // 只读取 [0, header_count)，省掉每请求对整数组的零初始化。
        std::array<httplib::http::fields::borrowed_header, kMaxFastHeaders> headers;
        std::size_t header_count = 0;
        bool has_host = false;
        bool has_content_length = false;
        bool ok = true;
        std::uint64_t content_length_value = 0;

        std::size_t const header_lines_end = header_len - 2;
        std::size_t pos = line_end + 2;
        while (pos < header_lines_end)
        {
            auto const header_line_end = text.find("\r\n", pos);
            if (header_line_end == std::string_view::npos || header_line_end > marker_pos)
            {
                ok = false;
                break;
            }
            auto const line = text.substr(pos, header_line_end - pos);
            auto const colon = line.find(':');
            // 严格形态 `Name: value`：冒号后恰好一个空格，值非空且无首尾 OWS。
            if (colon == std::string_view::npos || colon == 0 || colon + 2 >= line.size() || line[colon + 1] != ' ')
            {
                ok = false;
                break;
            }
            auto const name = line.substr(0, colon);
            bool name_ok = true;
            for (char const c : name)
            {
                if (!is_tchar(c))
                {
                    name_ok = false;
                    break;
                }
            }
            if (!name_ok)
            {
                ok = false;
                break;
            }
            auto const value = line.substr(colon + 2);
            if (value.front() == ' ' || value.front() == '\t' || value.back() == ' ' || value.back() == '\t')
            {
                ok = false;
                break;
            }
            bool value_ok = true;
            for (char const c : value)
            {
                if (!is_field_value_char(c))
                {
                    value_ok = false;
                    break;
                }
            }
            if (!value_ok)
            {
                ok = false;
                break;
            }

            auto const f = fast_field(name);
            if (f == httplib::http::field::transfer_encoding)
            {
                // chunked / 任意 Transfer-Encoding 由 llhttp 负责分帧标志与校验。
                ok = false;
                break;
            }
            if (f == httplib::http::field::content_length)
            {
                if (has_content_length)
                {
                    ok = false;
                    break;
                }
                bool digits_ok = true;
                for (char const c : value)
                {
                    if (c < '0' || c > '9')
                    {
                        digits_ok = false;
                        break;
                    }
                    auto const digit = static_cast<std::uint64_t>(c - '0');
                    if (content_length_value > (UINT64_MAX - digit) / 10)
                    {
                        digits_ok = false;
                        break;
                    }
                    content_length_value = content_length_value * 10 + digit;
                }
                if (!digits_ok)
                {
                    ok = false;
                    break;
                }
                has_content_length = true;
            }
            else if (f == httplib::http::field::host)
            {
                has_host = true;
            }
            if (header_count == kMaxFastHeaders)
            {
                ok = false;
                break;
            }
            // 在栈上 32B 头数组内完成同名归组，整次解析不触碰 fields 容器。
            std::size_t slot = header_count;
            for (std::size_t i = 0; i < header_count; ++i)
            {
                if (same_header(headers[i], f, name))
                {
                    slot = i + 1;
                }
            }
            for (std::size_t i = header_count; i > slot; --i)
            {
                headers[i] = headers[i - 1];
            }
            headers[slot] = { f, name, value };
            ++header_count;
            pos = header_line_end + 2;
        }
        // 回退 llhttp 前未写入任何字段，保证解析器状态与调用前一致。
        if (!ok || pos != header_lines_end || (version == 11 && !has_host))
        {
            return false;
        }

        message_.assign_borrowed_headers(headers.data(), header_count);
        message_.method(method);
        message_.target(target);
        message_.version(version);

        headers_done_ = true;
        if (has_content_length)
        {
            content_length_ = content_length_value;
            content_length_value_ = content_length_value;
            remaining_ = content_length_value;
            if (content_length_value == 0)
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
            body_mode_ = body_mode::none;
            body_done_ = true;
        }
        header_bytes_ += header_len;
        consumed = header_len;
        if (has_content_length && content_length_value > body_limit_)
        {
            ec = make_error_code(httplib::http::error::body_limit);
        }
        return true;
    }

    std::size_t
    server_request_parser::feed_head(char const* data, std::size_t len, boost::system::error_code& ec)
    {
        ec.clear();
        if (headers_done_ || len == 0)
        {
            return 0;
        }

        if (!llhttp_used_ && header_bytes_ == 0)
        {
            std::size_t fast_consumed = 0;
            if (try_parse_head_fast(data, len, fast_consumed, ec))
            {
                return fast_consumed;
            }
            llhttp_used_ = true;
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
