#include "http/message.h"
#include "http/field_names.hpp"
#include <algorithm>
#include <boost/algorithm/string/predicate.hpp>
#include <charconv>
#include <stdexcept>
#include <string>
#include <vector>

namespace httplib::detail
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
        bool
        header_token_exists(std::string_view value, std::string_view token) noexcept
        {
            for (auto part : split_tokens(value))
            {
                if (boost::algorithm::iequals(part, token))
                {
                    return true;
                }
            }
            return false;
        }

        bool
        token_equals(std::string_view token, std::string_view expected) noexcept
        {
            return boost::algorithm::iequals(token, expected);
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
            if (!tokens.empty() && token_equals(tokens.back(), drop))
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
    } // namespace

    std::pmr::memory_resource*
    message::resolve(std::pmr::memory_resource* r) noexcept
    {
        return r ? r : std::pmr::get_default_resource();
    }

    message::message(allocator_type alloc)
        : fields(alloc)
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

    unsigned
    message::version() const noexcept
    {
        return version_;
    }

    void
    message::version(unsigned v) noexcept
    {
        version_ = v;
    }

    bool
    message::keep_alive() const noexcept
    {
        auto it = find("Connection");
        if (version_ < 11)
        {
            if (it == end())
            {
                return false;
            }
            return header_token_exists(it->value(), "keep-alive");
        }
        if (it == end())
        {
            return true;
        }
        return !header_token_exists(it->value(), "close");
    }

    buffer_body::value_type&
    message::body() noexcept
    {
        return body_;
    }

    buffer_body::value_type const&
    message::body() const noexcept
    {
        return body_;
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

    // ---- response_message ----

    std::pmr::memory_resource*
    response_message::resolve(std::pmr::memory_resource* r) noexcept
    {
        return r ? r : std::pmr::get_default_resource();
    }

    response_message::response_message(allocator_type alloc) : fields(alloc), reason_(resolve(alloc.resource())) {}

    response_message::response_message(response_message const& other)
        : fields(other)
        , status_(other.status_)
        , reason_(other.reason_, other.reason_.get_allocator())
        , version_(other.version_)
        , body_(other.body_)
    {
    }

    response_message::response_message(response_message&& other) noexcept
        : fields(std::move(other))
        , status_(other.status_)
        , reason_(std::move(other.reason_))
        , version_(other.version_)
        , body_(other.body_)
    {
    }

    response_message&
    response_message::operator=(response_message const& other)
    {
        if (this != &other)
        {
            fields::operator=(other);
            status_ = other.status_;
            reason_.assign(other.reason_.data(), other.reason_.size());
            version_ = other.version_;
            body_ = other.body_;
        }
        return *this;
    }

    response_message&
    response_message::operator=(response_message&& other) noexcept
    {
        if (this != &other)
        {
            fields::operator=(std::move(other));
            status_ = other.status_;
            reason_ = std::move(other.reason_);
            version_ = other.version_;
            body_ = other.body_;
        }
        return *this;
    }

    response_message::~response_message() = default;

    void
    response_message::set(httplib::field f, std::string_view v)
    {
        fields::set(field_name(f), v);
    }

    void
    response_message::insert(httplib::field f, std::string_view v)
    {
        fields::insert(field_name(f), v);
    }

    void
    response_message::erase(httplib::field f)
    {
        fields::erase(field_name(f));
    }

    std::size_t
    response_message::count(httplib::field f) const noexcept
    {
        return fields::count(field_name(f));
    }

    std::string_view
    response_message::at(httplib::field f) const
    {
        return fields::at(field_name(f));
    }

    std::string_view
    response_message::operator[](httplib::field f) const noexcept
    {
        return fields::operator[](field_name(f));
    }

    httplib::status
    response_message::result() const noexcept
    {
        return status_;
    }

    void
    response_message::result(httplib::status s) noexcept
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

    unsigned
    response_message::version() const noexcept
    {
        return version_;
    }

    void
    response_message::version(unsigned v) noexcept
    {
        version_ = v;
    }

    bool
    response_message::chunked() const noexcept
    {
        auto const tokens = split_tokens(fields::operator[]("Transfer-Encoding"));
        return !tokens.empty() && token_equals(tokens.back(), "chunked");
    }

    void
    response_message::chunked(bool value)
    {
        set_chunked_impl(value);
        fields::erase("Content-Length");
    }

    bool
    response_message::has_content_length() const noexcept
    {
        return find("Content-Length") != end();
    }

    void
    response_message::content_length(std::uint64_t value)
    {
        char buf[24];
        auto const res = std::to_chars(buf, buf + sizeof(buf), value);
        fields::set("Content-Length", std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
        set_chunked_impl(false);
    }

    bool
    response_message::keep_alive() const noexcept
    {
        auto it = find("Connection");
        if (version_ < 11)
        {
            if (it == end())
            {
                return false;
            }
            return header_token_exists(it->value(), "keep-alive");
        }
        if (it == end())
        {
            return true;
        }
        return !header_token_exists(it->value(), "close");
    }

    void
    response_message::keep_alive(bool value)
    {
        std::string const old(fields::operator[]("Connection"));
        std::string out;
        if (version_ < 11)
        {
            if (value)
            {
                out = filter_tokens(old, [](std::string_view t) { return token_equals(t, "close"); });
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
                                    { return token_equals(t, "close") || token_equals(t, "keep-alive"); });
            }
        }
        else
        {
            if (value)
            {
                out = filter_tokens(old,
                                    [](std::string_view t)
                                    { return token_equals(t, "close") || token_equals(t, "keep-alive"); });
            }
            else
            {
                out = filter_tokens(old, [](std::string_view t) { return token_equals(t, "keep-alive"); });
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
            fields::erase("Connection");
        }
        else
        {
            fields::set("Connection", out);
        }
    }

    void
    response_message::prepare_payload()
    {
        auto const code = static_cast<unsigned>(status_);
        if ((code >= 100 && code < 200) || code == 204 || code == 304)
        {
            throw std::invalid_argument("httplib: response status does not allow a body");
        }
        if (version_ == 11)
        {
            set_chunked_impl(true);
        }
        else
        {
            set_chunked_impl(false);
        }
    }

    buffer_body::value_type&
    response_message::body() noexcept
    {
        return body_;
    }

    buffer_body::value_type const&
    response_message::body() const noexcept
    {
        return body_;
    }

    void
    response_message::set_chunked_impl(bool value)
    {
        auto const te = fields::operator[]("Transfer-Encoding");
        if (value)
        {
            if (te.empty())
            {
                fields::set("Transfer-Encoding", "chunked");
                return;
            }
            auto const tokens = split_tokens(te);
            if (!tokens.empty() && token_equals(tokens.back(), "chunked"))
            {
                return;
            }
            std::string next(te);
            next.append(", chunked");
            fields::set("Transfer-Encoding", next);
            return;
        }
        if (te.empty())
        {
            return;
        }
        auto const next = filter_last_token(te, "chunked");
        if (next.empty())
        {
            fields::erase("Transfer-Encoding");
        }
        else
        {
            fields::set("Transfer-Encoding", next);
        }
    }

    std::string_view
    status_reason(httplib::status s) noexcept
    {
        switch (s)
        {
            // 1xx
            case status::continue_:
                return "Continue";
            case status::switching_protocols:
                return "Switching Protocols";
            case status::processing:
                return "Processing";
            case status::early_hints:
                return "Early Hints";

            // 2xx
            case status::ok:
                return "OK";
            case status::created:
                return "Created";
            case status::accepted:
                return "Accepted";
            case status::non_authoritative_information:
                return "Non-Authoritative Information";
            case status::no_content:
                return "No Content";
            case status::reset_content:
                return "Reset Content";
            case status::partial_content:
                return "Partial Content";
            case status::multi_status:
                return "Multi-Status";
            case status::already_reported:
                return "Already Reported";
            case status::im_used:
                return "IM Used";

            // 3xx
            case status::multiple_choices:
                return "Multiple Choices";
            case status::moved_permanently:
                return "Moved Permanently";
            case status::found:
                return "Found";
            case status::see_other:
                return "See Other";
            case status::not_modified:
                return "Not Modified";
            case status::use_proxy:
                return "Use Proxy";
            case status::temporary_redirect:
                return "Temporary Redirect";
            case status::permanent_redirect:
                return "Permanent Redirect";

            // 4xx
            case status::bad_request:
                return "Bad Request";
            case status::unauthorized:
                return "Unauthorized";
            case status::payment_required:
                return "Payment Required";
            case status::forbidden:
                return "Forbidden";
            case status::not_found:
                return "Not Found";
            case status::method_not_allowed:
                return "Method Not Allowed";
            case status::not_acceptable:
                return "Not Acceptable";
            case status::proxy_authentication_required:
                return "Proxy Authentication Required";
            case status::request_timeout:
                return "Request Timeout";
            case status::conflict:
                return "Conflict";
            case status::gone:
                return "Gone";
            case status::length_required:
                return "Length Required";
            case status::precondition_failed:
                return "Precondition Failed";
            case status::payload_too_large:
                return "Payload Too Large";
            case status::uri_too_long:
                return "URI Too Long";
            case status::unsupported_media_type:
                return "Unsupported Media Type";
            case status::range_not_satisfiable:
                return "Range Not Satisfiable";
            case status::expectation_failed:
                return "Expectation Failed";
            case status::i_am_a_teapot:
                return "I'm a teapot";
            case status::misdirected_request:
                return "Misdirected Request";
            case status::unprocessable_entity:
                return "Unprocessable Entity";
            case status::locked:
                return "Locked";
            case status::failed_dependency:
                return "Failed Dependency";
            case status::too_early:
                return "Too Early";
            case status::upgrade_required:
                return "Upgrade Required";
            case status::precondition_required:
                return "Precondition Required";
            case status::too_many_requests:
                return "Too Many Requests";
            case status::request_header_fields_too_large:
                return "Request Header Fields Too Large";
            case status::unavailable_for_legal_reasons:
                return "Unavailable For Legal Reasons";

            // 5xx
            case status::internal_server_error:
                return "Internal Server Error";
            case status::not_implemented:
                return "Not Implemented";
            case status::bad_gateway:
                return "Bad Gateway";
            case status::service_unavailable:
                return "Service Unavailable";
            case status::gateway_timeout:
                return "Gateway Timeout";
            case status::http_version_not_supported:
                return "HTTP Version Not Supported";
            case status::variant_also_negotiates:
                return "Variant Also Negotiates";
            case status::insufficient_storage:
                return "Insufficient Storage";
            case status::loop_detected:
                return "Loop Detected";
            case status::not_extended:
                return "Not Extended";
            case status::network_authentication_required:
                return "Network Authentication Required";
            default:
                break;
        }
        return "<unknown-status>";
    }
} // namespace httplib::detail
