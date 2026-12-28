#include "http/message.h"
#include "http/field.hpp"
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

        bool
        chunked_of(fields const& f) noexcept
        {
            auto const tokens = split_tokens(f["Transfer-Encoding"]);
            return !tokens.empty() && httplib::util::iequals(tokens.back(), "chunked");
        }

        void
        set_chunked_impl(fields& f, bool value)
        {
            auto const te = f["Transfer-Encoding"];
            if (value)
            {
                if (te.empty())
                {
                    f.set("Transfer-Encoding", "chunked");
                    return;
                }
                auto const tokens = split_tokens(te);
                if (!tokens.empty() && httplib::util::iequals(tokens.back(), "chunked"))
                {
                    return;
                }
                std::string next(te);
                next.append(", chunked");
                f.set("Transfer-Encoding", next);
                return;
            }
            if (te.empty())
            {
                return;
            }
            auto const next = filter_last_token(te, "chunked");
            if (next.empty())
            {
                f.erase("Transfer-Encoding");
            }
            else
            {
                f.set("Transfer-Encoding", next);
            }
        }

        bool
        has_content_length_of(fields const& f) noexcept
        {
            return f.find("Content-Length") != f.end();
        }

        void
        set_content_length(fields& f, std::uint64_t value)
        {
            char buf[24];
            auto const res = std::to_chars(buf, buf + sizeof(buf), value);
            f.set("Content-Length", std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
            set_chunked_impl(f, false);
        }

        bool
        keep_alive_of(fields const& f, unsigned version) noexcept
        {
            auto it = f.find("Connection");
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
            std::string const old(f["Connection"]);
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
                f.erase("Connection");
            }
            else
            {
                f.set("Connection", out);
            }
        }
    } // namespace

    std::string_view
    method_name_text(httplib::method m) noexcept
    {
        switch (m)
        {
#define HTTPLIB_METHOD_CASE(N, V, S) \
    case httplib::method::N:         \
        return S;
            HTTPLIB_METHOD_TABLE(HTTPLIB_METHOD_CASE)
#undef HTTPLIB_METHOD_CASE
        }
        return {};
    }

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
    message_base<Derived>::set(httplib::field f, std::string_view v)
    {
        fields::set(field_name(f), v);
    }

    template <class Derived>
    void
    message_base<Derived>::insert(httplib::field f, std::string_view v)
    {
        fields::insert(field_name(f), v);
    }

    template <class Derived>
    void
    message_base<Derived>::erase(httplib::field f)
    {
        fields::erase(field_name(f));
    }

    template <class Derived>
    std::size_t
    message_base<Derived>::count(httplib::field f) const noexcept
    {
        return fields::count(field_name(f));
    }

    template <class Derived>
    std::string_view
    message_base<Derived>::at(httplib::field f) const
    {
        return fields::at(field_name(f));
    }

    template <class Derived>
    std::string_view
    message_base<Derived>::operator[](httplib::field f) const noexcept
    {
        return fields::operator[](field_name(f));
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
        fields::erase("Content-Length");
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

    httplib::method
    message::method() const noexcept
    {
        return method_;
    }

    void
    message::method(httplib::method m) noexcept
    {
        method_ = m;
        auto const name = method_name_text(m);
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
        method_ = string_to_method(s);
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
        if (!header_token_exists(req["Connection"], "upgrade"))
        {
            return false;
        }
        if (!header_token_exists(req["Upgrade"], "websocket"))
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
    {
    }

    response::response(response&& other) noexcept
        : message_base(std::move(other))
        , status_(other.status_)
        , reason_(std::move(other.reason_))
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
        }
        return *this;
    }

    response::~response() = default;

    httplib::status
    response::result() const noexcept
    {
        return status_;
    }

    void
    response::result(httplib::status s) noexcept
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

    std::string_view
    status_reason(httplib::status s) noexcept
    {
        if (s == httplib::status::unknown)
        {
            return "<unknown-status>";
        }
        switch (s)
        {
#define HTTPLIB_STATUS_CASE(N, V, S) \
    case status::N:                  \
        return S;
            HTTPLIB_STATUS_TABLE(HTTPLIB_STATUS_CASE)
#undef HTTPLIB_STATUS_CASE
        }
        return "<unknown-status>";
    }

    template class message_base<message>;
    template class message_base<response>;
} // namespace httplib::http
