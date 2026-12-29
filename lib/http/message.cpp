#include "http/message.h"
#include "http/date.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <string>
#include <vector>

namespace httplib::http
{
    namespace
    {
        /// 按逗号切分 token 列表并去掉 OWS；空项忽略。
        std::vector<std::string_view>
        split_tokens(std::string_view value)
        {
            std::vector<std::string_view> out;
            while (!value.empty())
            {
                auto const comma = value.find(',');
                auto part = value.substr(0, comma);
                while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
                {
                    part.remove_prefix(1);
                }
                while (!part.empty() && (part.back() == ' ' || part.back() == '\t'))
                {
                    part.remove_suffix(1);
                }
                if (!part.empty())
                {
                    out.push_back(part);
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                value.remove_prefix(comma + 1);
            }
            return out;
        }

        /// 逗号分隔的 token 列表里是否存在给定 token（忽略大小写与 OWS）。
        /// 直接扫描不构造容器：这是每请求都会走的热路径。
        bool
        header_token_exists(std::string_view value, std::string_view token) noexcept
        {
            while (!value.empty())
            {
                auto const comma = value.find(',');
                auto part = value.substr(0, comma);
                while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
                {
                    part.remove_prefix(1);
                }
                while (!part.empty() && (part.back() == ' ' || part.back() == '\t'))
                {
                    part.remove_suffix(1);
                }
                if (!part.empty() && httplib::util::iequals(part, token))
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
            for (auto part : split_tokens(value))
            {
                if (pred(part))
                {
                    continue;
                }
                if (!out.empty())
                {
                    out.append(", ");
                }
                out.append(part);
            }
            return out;
        }

        /// 只移除列表中最后一个 token（若命中），其余保持（与 Beast filter_token_list_last 一致）。
        std::string
        filter_last_token(std::string_view value, std::string_view drop)
        {
            auto tokens = split_tokens(value);
            if (!tokens.empty() && httplib::util::iequals(tokens.back(), drop))
            {
                tokens.pop_back();
            }
            std::string out;
            for (auto part : tokens)
            {
                if (!out.empty())
                {
                    out.append(", ");
                }
                out.append(part);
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
                auto part = comma == std::string_view::npos ? value : value.substr(comma + 1);
                while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
                {
                    part.remove_prefix(1);
                }
                while (!part.empty() && (part.back() == ' ' || part.back() == '\t'))
                {
                    part.remove_suffix(1);
                }
                if (!part.empty())
                {
                    return httplib::util::iequals(part, token);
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
            // 直接返回避免构造临时字符串与 filter 容器。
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
                    out = filter_tokens(old, [](std::string_view t) { return httplib::util::iequals(t, "close"); });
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
                    out = filter_tokens(
                        old,
                        [](std::string_view t)
                        { return httplib::util::iequals(t, "close") || httplib::util::iequals(t, "keep-alive"); });
                }
            }
            else
            {
                if (value)
                {
                    out = filter_tokens(
                        old,
                        [](std::string_view t)
                        { return httplib::util::iequals(t, "close") || httplib::util::iequals(t, "keep-alive"); });
                }
                else
                {
                    out = filter_tokens(old,
                                        [](std::string_view t) { return httplib::util::iequals(t, "keep-alive"); });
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
    message_base<Derived>::message_base(allocator_type alloc)
        : fields(alloc)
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

    // ---- message ----

    message::message(allocator_type alloc)
        : message_base(alloc)
        , method_string_(resolve(alloc.resource()))
        , target_(resolve(alloc.resource()))
    {
    }

    message::message(message&&) noexcept = default;

    message& message::operator=(message&&) = default;

    message::~message() = default;

    httplib::http::method
    message::method() const noexcept
    {
        return method_;
    }

    void
    message::method(httplib::http::method m) noexcept
    {
        method_ = m;
        auto const name = method_name(m);
        method_string_.assign(name.data(), name.size());
    }

    std::string_view
    message::method_string() const noexcept
    {
        return { method_string_.data(), method_string_.size() };
    }

    void
    message::method_string(std::string_view s)
    {
        method_ = method_from_name(s);
        method_string_.assign(s.data(), s.size());
    }

    std::string_view
    message::target() const noexcept
    {
        return { target_.data(), target_.size() };
    }

    void
    message::target(std::string_view s)
    {
        target_.assign(s.data(), s.size());
    }

    void
    message::target(std::pmr::string&& s) noexcept
    {
        target_ = std::move(s);
    }

    bool
    is_websocket_upgrade(message const& req) noexcept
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

    // ---- response ----

    response::response(allocator_type alloc)
        : message_base(alloc)
        , reason_(resolve(alloc.resource()))
    {
    }

    response::response(response const& other)
        : message_base(other)
        , status_(other.status_)
        , reason_(other.reason_, other.reason_.get_allocator())
        , prefix_(other.prefix_)
        , common_prefix_(other.common_prefix_)
    {
    }

    response::response(response&& other) noexcept
        : message_base(std::move(other))
        , status_(other.status_)
        , reason_(std::move(other.reason_))
        , prefix_(other.prefix_)
        , common_prefix_(other.common_prefix_)
    {
    }

    response&
    response::operator=(response const& other)
    {
        if (this != &other)
        {
            message_base::operator=(other);
            status_ = other.status_;
            reason_.assign(other.reason_.data(), other.reason_.size());
            prefix_ = other.prefix_;
            common_prefix_ = other.common_prefix_;
        }
        return *this;
    }

    response&
    response::operator=(response&& other) noexcept
    {
        if (this != &other)
        {
            message_base::operator=(std::move(other));
            status_ = other.status_;
            reason_ = std::move(other.reason_);
            prefix_ = other.prefix_;
            common_prefix_ = other.common_prefix_;
        }
        return *this;
    }

    response::~response() = default;

    void
    response::set_common_prefix() noexcept
    {
        prefix_ = common_response_prefix();
        common_prefix_ = true;
    }

    void
    response::invalidate_prefix(field f) noexcept
    {
        if (common_prefix_ && (f == field::server || f == field::date))
        {
            prefix_ = {};
            common_prefix_ = false;
        }
    }

    void
    response::invalidate_prefix(std::string_view name) noexcept
    {
        if (common_prefix_)
        {
            invalidate_prefix(httplib::http::field_from_name(name));
        }
    }

    void
    response::set(field f, std::string_view v)
    {
        invalidate_prefix(f);
        message_base::set(f, v);
    }

    void
    response::set(std::string_view name, std::string_view v)
    {
        invalidate_prefix(name);
        message_base::set(name, v);
    }

    void
    response::insert(field f, std::string_view v)
    {
        invalidate_prefix(f);
        message_base::insert(f, v);
    }

    void
    response::insert(std::string_view name, std::string_view v)
    {
        invalidate_prefix(name);
        message_base::insert(name, v);
    }

    void
    response::erase(field f)
    {
        invalidate_prefix(f);
        message_base::erase(f);
    }

    void
    response::erase(std::string_view name)
    {
        invalidate_prefix(name);
        message_base::erase(name);
    }

    void
    response::clear() noexcept
    {
        prefix_ = {};
        common_prefix_ = false;
        fields::clear();
    }

    std::string_view
    response::operator[](field f) const noexcept
    {
        if (common_prefix_)
        {
            if (f == field::server)
            {
                return server_name();
            }
            if (f == field::date)
            {
                return current_http_date();
            }
        }
        return message_base::operator[](f);
    }

    std::string_view
    response::operator[](std::string_view name) const
    {
        auto const f = httplib::http::field_from_name(name);
        if (has_prefix_field(f))
        {
            return operator[](f);
        }
        return message_base::operator[](name);
    }

    std::string_view
    response::at(field f) const
    {
        if (common_prefix_ && (f == field::server || f == field::date))
        {
            return operator[](f);
        }
        return message_base::at(f);
    }

    std::string_view
    response::at(std::string_view name) const
    {
        auto const f = httplib::http::field_from_name(name);
        if (has_prefix_field(f))
        {
            return operator[](f);
        }
        return message_base::at(name);
    }

    bool
    response::has(std::string_view name) const
    {
        return has_prefix_field(httplib::http::field_from_name(name)) || find(name) != end();
    }

    std::size_t
    response::count(field f) const noexcept
    {
        if (common_prefix_ && (f == field::server || f == field::date))
        {
            return 1;
        }
        return message_base::count(f);
    }

    std::size_t
    response::count(std::string_view name) const noexcept
    {
        auto const f = httplib::http::field_from_name(name);
        if (has_prefix_field(f))
        {
            return 1;
        }
        return message_base::count(name);
    }

    status
    response::result() const noexcept
    {
        return status_;
    }

    void
    response::result(status s) noexcept
    {
        status_ = s;
    }

    unsigned
    response::result_int() const noexcept
    {
        return static_cast<unsigned>(status_);
    }

    std::string_view
    response::reason() const noexcept
    {
        if (!reason_.empty())
        {
            return { reason_.data(), reason_.size() };
        }
        return status_reason(status_);
    }

    void
    response::reason(std::string_view s)
    {
        reason_.assign(s.data(), s.size());
    }

    void
    response::prepare_payload()
    {
        auto const code = static_cast<unsigned>(status_);
        if ((code >= 100 && code < 200) || code == 204 || code == 304)
        {
            throw std::invalid_argument("httplib: response status does not allow a body");
        }
        message_base<response>::prepare_payload();
    }

    template class message_base<message>;
    template class message_base<response>;
} // namespace httplib::http
