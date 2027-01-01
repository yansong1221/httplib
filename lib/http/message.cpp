#include "http/message.h"
#include "httplib/http/enums.hpp"
#include "util/simd.hpp"
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <string>

namespace httplib::http
{
    namespace
    {
        /// 去掉 HTTP 头字段 token 两侧的可选空白（OWS 只包含 SP/HTAB）。
        std::string_view
        trim_ows(std::string_view part) noexcept
        {
            while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
            {
                part.remove_prefix(1);
            }
            while (!part.empty() && (part.back() == ' ' || part.back() == '\t'))
            {
                part.remove_suffix(1);
            }
            return part;
        }

        /// 依次访问逗号分隔列表中的非空 token（已去 OWS），不构造临时容器。
        template <typename Fn>
        void
        for_each_token(std::string_view value, Fn&& fn)
        {
            while (!value.empty())
            {
                auto const comma = value.find(',');
                auto part = trim_ows(value.substr(0, comma));
                if (!part.empty())
                {
                    fn(part);
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                value.remove_prefix(comma + 1);
            }
        }

        /// 逗号分隔的 token 列表里是否存在给定 token（忽略大小写与 OWS）。
        /// 直接扫描不构造容器：这是每请求都会走的热路径。
        bool
        header_token_exists(std::string_view value, std::string_view token) noexcept
        {
            while (!value.empty())
            {
                auto const comma = value.find(',');
                auto part = trim_ows(value.substr(0, comma));
                if (!part.empty() && ::httplib::detail::simd::iequals_ascii(part, token))
                {
                    return true;
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                value.remove_prefix(comma + 1);
            }
            return false;
        }

        /// 过滤掉 pred 命中的 token，剩余 token 以 ", " 连接（与 Beast filter_token_list 一致）。
        template <typename Pred>
        std::string
        filter_tokens(std::string_view value, Pred pred)
        {
            std::string out;
            for_each_token(value,
                           [&](std::string_view part)
                           {
                               if (pred(part))
                               {
                                   return;
                               }
                               if (!out.empty())
                               {
                                   out.append(", ");
                               }
                               out.append(part);
                           });
            return out;
        }

        /// 只移除列表中最后一个 token（若命中），其余保持（与 Beast filter_token_list_last 一致）。
        std::string
        filter_last_token(std::string_view value, std::string_view drop)
        {
            std::string out;
            std::string_view last;
            std::size_t last_begin = std::string::npos;
            for_each_token(value,
                           [&](std::string_view part)
                           {
                               if (!out.empty())
                               {
                                   out.append(", ");
                               }
                               last_begin = out.size();
                               out.append(part);
                               last = part;
                           });
            if (!last.empty() && ::httplib::detail::simd::iequals_ascii(last, drop))
            {
                out.resize(last_begin);
            }
            return out;
        }

        /// 逗号分隔的 token 列表里最后一个非空 token 是否等于给定 token（忽略大小写与 OWS）。
        /// 从尾部反向扫描，不构造容器；chunked 判定是每响应都会走的热路径。
        bool
        last_header_token_iequals(std::string_view value, std::string_view token) noexcept
        {
            for (;;)
            {
                auto const comma = value.rfind(',');
                auto part = trim_ows(comma == std::string_view::npos ? value : value.substr(comma + 1));
                if (!part.empty())
                {
                    return ::httplib::detail::simd::iequals_ascii(part, token);
                }
                if (comma == std::string_view::npos)
                {
                    return false;
                }
                value = value.substr(0, comma);
            }
        }

        bool
        chunked_of(fields const& f) noexcept
        {
            return last_header_token_iequals(f[field::transfer_encoding], "chunked");
        }

        void
        set_chunked_impl(fields& f, bool value)
        {
            auto const te = f[field::transfer_encoding];
            if (value)
            {
                if (te.empty())
                {
                    f.set(field::transfer_encoding, "chunked");
                    return;
                }
                if (last_header_token_iequals(te, "chunked"))
                {
                    return;
                }
                std::string next(te);
                next.append(", chunked");
                f.set(field::transfer_encoding, next);
                return;
            }
            if (te.empty())
            {
                return;
            }
            auto const next = filter_last_token(te, "chunked");
            if (next.empty())
            {
                f.erase(field::transfer_encoding);
            }
            else
            {
                f.set(field::transfer_encoding, next);
            }
        }

        bool
        has_content_length_of(fields const& f) noexcept
        {
            return f.find(field::content_length) != f.end();
        }

        void
        set_content_length(fields& f, std::uint64_t value)
        {
            char buf[24];
            auto const res = std::to_chars(buf, buf + sizeof(buf), value);
            f.set(field::content_length, std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
            set_chunked_impl(f, false);
        }

        bool
        keep_alive_of(fields const& f, unsigned version) noexcept
        {
            auto it = f.find(field::connection);
            if (version < 11)
            {
                if (it == f.end())
                {
                    return false;
                }
                return header_token_exists(it->value(), "keep-alive");
            }
            if (it == f.end())
            {
                return true;
            }
            return !header_token_exists(it->value(), "close");
        }

        void
        set_keep_alive(fields& f, unsigned version, bool value)
        {
            // 热路径：HTTP/1.1 keep-alive 且响应里没有 Connection 头时结果为空操作，
            // 直接返回避免构造临时字符串与 token 容器。
            if (version >= 11 && value && f.find(field::connection) == f.end())
            {
                return;
            }
            std::string const old(f[field::connection]);
            std::string out;
            if (version < 11)
            {
                if (value)
                {
                    out = filter_tokens(old,
                                        [](std::string_view t)
                                        { return ::httplib::detail::simd::iequals_ascii(t, "close"); });
                    if (out.empty())
                    {
                        out = "keep-alive";
                    }
                    else if (!header_token_exists(old, "keep-alive"))
                    {
                        out.append(", keep-alive");
                    }
                }
                else
                {
                    out = filter_tokens(old,
                                        [](std::string_view t)
                                        {
                                            return ::httplib::detail::simd::iequals_ascii(t, "close")
                                                   || ::httplib::detail::simd::iequals_ascii(t, "keep-alive");
                                        });
                }
            }
            else
            {
                if (value)
                {
                    out = filter_tokens(old,
                                        [](std::string_view t)
                                        {
                                            return ::httplib::detail::simd::iequals_ascii(t, "close")
                                                   || ::httplib::detail::simd::iequals_ascii(t, "keep-alive");
                                        });
                }
                else
                {
                    out = filter_tokens(old,
                                        [](std::string_view t)
                                        { return ::httplib::detail::simd::iequals_ascii(t, "keep-alive"); });
                    if (out.empty())
                    {
                        out = "close";
                    }
                    else if (!header_token_exists(old, "close"))
                    {
                        out.append(", close");
                    }
                }
            }
            if (out.empty())
            {
                f.erase(field::connection);
            }
            else
            {
                f.set(field::connection, out);
            }
        }
    } // namespace

    template <class Derived>
    std::pmr::memory_resource*
    message_base<Derived>::resolve(std::pmr::memory_resource* r) noexcept
    {
        return r ? r : std::pmr::get_default_resource();
    }

    template <class Derived>
    message_base<Derived>::message_base(allocator_type alloc) : fields(alloc)
    {
    }

    template <class Derived>
    unsigned
    message_base<Derived>::version() const noexcept
    {
        return version_;
    }

    template <class Derived>
    void
    message_base<Derived>::version(unsigned v) noexcept
    {
        version_ = v;
    }

    template <class Derived>
    void
    message_base<Derived>::set(field f, std::string_view v)
    {
        fields::set(f, v);
    }

    template <class Derived>
    void
    message_base<Derived>::insert(field f, std::string_view v)
    {
        fields::insert(f, v);
    }

    template <class Derived>
    void
    message_base<Derived>::erase(field f)
    {
        fields::erase(f);
    }

    template <class Derived>
    std::size_t
    message_base<Derived>::count(field f) const noexcept
    {
        return fields::count(f);
    }

    template <class Derived>
    std::string_view
    message_base<Derived>::at(field f) const
    {
        return fields::at(f);
    }

    template <class Derived>
    std::string_view
    message_base<Derived>::operator[](field f) const noexcept
    {
        return fields::operator[](f);
    }

    template <class Derived>
    bool
    message_base<Derived>::chunked() const noexcept
    {
        return chunked_of(*this);
    }

    template <class Derived>
    void
    message_base<Derived>::chunked(bool value)
    {
        set_chunked_impl(*this, value);
        fields::erase(field::content_length);
    }

    template <class Derived>
    bool
    message_base<Derived>::has_content_length() const noexcept
    {
        return has_content_length_of(*this);
    }

    template <class Derived>
    void
    message_base<Derived>::content_length(std::uint64_t value)
    {
        set_content_length(*this, value);
    }

    template <class Derived>
    bool
    message_base<Derived>::keep_alive() const noexcept
    {
        return keep_alive_of(*this, version_);
    }

    template <class Derived>
    void
    message_base<Derived>::keep_alive(bool value)
    {
        set_keep_alive(*this, version_, value);
    }

    template <class Derived>
    void
    message_base<Derived>::prepare_payload()
    {
        if (version_ == 11)
        {
            set_chunked_impl(*this, true);
        }
        else
        {
            set_chunked_impl(*this, false);
        }
    }

    template <class Derived>
    buffer_body::value_type&
    message_base<Derived>::body() noexcept
    {
        return body_;
    }

    template <class Derived>
    buffer_body::value_type const&
    message_base<Derived>::body() const noexcept
    {
        return body_;
    }

    // ---- request_message ----

    request_message::request_message(allocator_type alloc)
        : message_base(alloc)
        , method_string_(resolve(alloc.resource()))
        , target_(resolve(alloc.resource()))
    {
    }

    request_message::request_message(request_message&&) noexcept = default;

    request_message&
    request_message::operator=(request_message&& other)
    {
        if (this != &other)
        {
            bool const same_allocator = fields::get_allocator() == other.fields::get_allocator();
            message_base::operator=(std::move(other));
            method_ = other.method_;
            method_string_ = std::move(other.method_string_);
            target_ = std::move(other.target_);
            if (same_allocator)
            {
                method_view_ = other.method_view_;
                target_view_ = other.target_view_;
                method_is_view_ = other.method_is_view_;
                target_is_view_ = other.target_is_view_;
            }
            else
            {
                // 资源不同时基类把字段复制到本集合且不接管对方的头部块，起始行视图
                // 必须同步物化为自有字符串，避免指向对方的块。
                if (other.method_is_view_)
                {
                    method_string_.assign(other.method_view_.data(), other.method_view_.size());
                }
                method_view_ = {};
                method_is_view_ = false;
                if (other.target_is_view_)
                {
                    target_.assign(other.target_view_.data(), other.target_view_.size());
                }
                target_view_ = {};
                target_is_view_ = false;
            }
        }
        return *this;
    }

    request_message::~request_message() = default;

    void
    request_message::clear() noexcept
    {
        fields::clear();
        method_ = httplib::http::method::unknown;
        method_string_.clear();
        target_.clear();
        method_view_ = {};
        target_view_ = {};
        method_is_view_ = false;
        target_is_view_ = false;
    }

    httplib::http::method
    request_message::method() const noexcept
    {
        return method_;
    }

    void
    request_message::method(httplib::http::method m) noexcept
    {
        method_ = m;
        method_string_.clear();
        method_view_ = {};
        method_is_view_ = false;
    }

    std::string_view
    request_message::method_string() const noexcept
    {
        // 标准方法直接返回静态名字，避免每次请求都把 "GET" 等复制进 pmr 字符串；
        // 只有未知/扩展方法才需要保留原始字节（解析路径为头部块视图）。
        if (method_ != httplib::http::method::unknown)
        {
            return method_name(method_);
        }
        return method_is_view_ ? method_view_ : std::string_view(method_string_);
    }

    void
    request_message::method_string(std::string_view s)
    {
        method_ = method_from_name(s);
        method_view_ = {};
        method_is_view_ = false;
        if (method_ == httplib::http::method::unknown)
        {
            method_string_.assign(s.data(), s.size());
        }
        else
        {
            method_string_.clear();
        }
    }

    void
    request_message::assign_parsed_line(httplib::http::method m,
                                        std::string_view raw_method,
                                        std::string_view target_view) noexcept
    {
        method_ = m;
        method_string_.clear();
        if (m == httplib::http::method::unknown)
        {
            method_view_ = raw_method;
            method_is_view_ = true;
        }
        else
        {
            method_view_ = {};
            method_is_view_ = false;
        }
        target_.clear();
        target_view_ = target_view;
        target_is_view_ = true;
    }

    std::string_view
    request_message::target() const noexcept
    {
        return target_is_view_ ? target_view_ : std::string_view(target_);
    }

    void
    request_message::target(std::string_view s)
    {
        target_.assign(s.data(), s.size());
        target_view_ = {};
        target_is_view_ = false;
    }

    void
    request_message::target(std::pmr::string&& s) noexcept
    {
        target_ = std::move(s);
        target_view_ = {};
        target_is_view_ = false;
    }

    bool
    is_websocket_upgrade(request_message const& req) noexcept
    {
        if (req.version() < 11 || req.method() != method::get)
        {
            return false;
        }
        if (!header_token_exists(req[field::connection], "upgrade"))
        {
            return false;
        }
        if (!header_token_exists(req[field::upgrade], "websocket"))
        {
            return false;
        }
        return true;
    }

    // ---- response_message ----

    response_message::response_message(allocator_type alloc) : message_base(alloc), reason_(resolve(alloc.resource()))
    {
    }

    response_message::response_message(response_message const& other)
        : message_base(other)
        , status_(other.status_)
        , reason_(other.reason_, other.reason_.get_allocator())
    {
    }

    response_message::response_message(response_message&& other) noexcept
        : message_base(std::move(other))
        , status_(other.status_)
        , reason_(std::move(other.reason_))
    {
    }

    response_message&
    response_message::operator=(response_message const& other)
    {
        if (this != &other)
        {
            message_base::operator=(other);
            status_ = other.status_;
            reason_.assign(other.reason_.data(), other.reason_.size());
        }
        return *this;
    }

    response_message&
    response_message::operator=(response_message&& other) noexcept
    {
        if (this != &other)
        {
            message_base::operator=(std::move(other));
            status_ = other.status_;
            reason_ = std::move(other.reason_);
        }
        return *this;
    }

    response_message::~response_message() = default;

    status
    response_message::result() const noexcept
    {
        return status_;
    }

    void
    response_message::result(status s) noexcept
    {
        status_ = s;
    }

    unsigned
    response_message::result_int() const noexcept
    {
        return static_cast<unsigned>(status_);
    }

    std::string_view
    response_message::reason() const noexcept
    {
        if (!reason_.empty())
        {
            return { reason_.data(), reason_.size() };
        }
        return status_reason(status_);
    }

    void
    response_message::reason(std::string_view s)
    {
        reason_.assign(s.data(), s.size());
    }

    void
    response_message::prepare_payload()
    {
        auto const code = static_cast<unsigned>(status_);
        if ((code >= 100 && code < 200) || code == 204 || code == 304)
        {
            throw std::invalid_argument("httplib: response status does not allow a body");
        }
        message_base<response_message>::prepare_payload();
    }

    template class message_base<request_message>;
    template class message_base<response_message>;
} // namespace httplib::http
