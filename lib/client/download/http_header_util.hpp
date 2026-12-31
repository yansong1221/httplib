#pragma once
#include "client/redirect_util.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_util.hpp"
#include "util/fnv.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::client::detail
{
    namespace
    {
        inline std::size_t
        find_ascii_ci(std::string_view haystack, std::string_view needle) noexcept
        {
            if (needle.empty())
            {
                return 0;
            }
            if (needle.size() > haystack.size())
            {
                return std::string_view::npos;
            }
            for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i)
            {
                if (httplib::util::iequals(haystack.substr(i, needle.size()), needle))
                {
                    return i;
                }
            }
            return std::string_view::npos;
        }
    } // namespace

    inline bool
    header_has_token(std::string_view value, std::string_view token)
    {
        bool found = false;
        httplib::util::split_visit(value,
                                   ",",
                                   [&](std::string_view part)
                                   {
                                       if (auto eq = part.find('='); eq != std::string_view::npos)
                                       {
                                           part = httplib::util::detail::trim_ascii_space(part.substr(0, eq));
                                       }
                                       if (httplib::util::iequals(part, token))
                                       {
                                           found = true;
                                           return false;
                                       }
                                       return true;
                                   });
        return found;
    }

    inline std::optional<std::int64_t>
    header_directive_int(std::string_view value, std::string_view name)
    {
        std::optional<std::int64_t> result;
        httplib::util::split_visit(value,
                                   ",",
                                   [&](std::string_view part)
                                   {
                                       auto eq = part.find('=');
                                       if (eq == std::string_view::npos)
                                       {
                                           return true;
                                       }
                                       auto key = httplib::util::detail::trim_ascii_space(part.substr(0, eq));
                                       if (!httplib::util::iequals(key, name))
                                       {
                                           return true;
                                       }
                                       auto val = httplib::util::detail::trim_ascii_space(part.substr(eq + 1));
                                       try
                                       {
                                           result = std::stoll(std::string(val));
                                       }
                                       catch (...)
                                       {
                                           result = std::nullopt;
                                       }
                                       return false;
                                   });
        return result;
    }

    inline std::string
    cache_auth_scope(httplib::headers const& headers)
    {
        std::string material;
        auto append = [&](std::string_view name)
        {
            auto v = headers[name];
            if (!v.empty())
            {
                material.append(name.data(), name.size());
                material.push_back(':');
                material.append(v.data(), v.size());
                material.push_back('\n');
            }
        };
        append("Authorization");
        append("Proxy-Authorization");
        append("Cookie");
        append("Cookie2");
        if (material.empty())
        {
            return {};
        }
        return httplib::util::fnv1a_hex(material);
    }

    inline bool
    response_is_cacheable(httplib::headers const& headers)
    {
        if (header_has_token(headers[http::field::cache_control], "no-store"))
        {
            return false;
        }
        if (header_has_token(headers[http::field::vary], "*"))
        {
            return false;
        }
        return true;
    }

    inline std::uint64_t
    parse_content_range_total(httplib::headers const& headers)
    {
        auto cr = headers[http::field::content_range];
        if (cr.empty())
        {
            return 0;
        }
        auto s = std::string_view(cr);
        auto slash = s.rfind('/');
        if (slash == std::string_view::npos)
        {
            return 0;
        }
        auto total_str = s.substr(slash + 1);
        if (total_str == "*")
        {
            return 0;
        }
        try
        {
            return std::stoull(std::string(total_str));
        }
        catch (...)
        {
            return 0;
        }
    }

    inline std::optional<std::uint64_t>
    parse_content_range_start(httplib::headers const& headers)
    {
        auto cr = headers[http::field::content_range];
        if (cr.empty())
        {
            return std::nullopt;
        }
        std::string_view s(cr);
        constexpr std::string_view prefix = "bytes ";
        if (!httplib::util::istarts_with(s, prefix))
        {
            return std::nullopt;
        }
        s.remove_prefix(prefix.size());
        auto dash = s.find('-');
        if (dash == std::string_view::npos)
        {
            return std::nullopt;
        }
        try
        {
            return std::stoull(std::string(s.substr(0, dash)));
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    inline std::string
    parse_content_disposition_filename(httplib::headers const& headers)
    {
        auto cd = headers[http::field::content_disposition];
        if (cd.empty())
        {
            return {};
        }
        std::string s(cd);
        std::string_view sv(s);
        auto idx = find_ascii_ci(sv, "filename*=");
        if (idx != std::string::npos)
        {
            auto start = s.find('\'', idx + 10);
            if (start != std::string::npos)
            {
                start = s.find('\'', start + 1);
                if (start != std::string::npos)
                {
                    ++start;
                    auto end = s.find(';', start);
                    auto val = httplib::util::detail::trim_ascii_space(sv.substr(start, end - start));
                    if (!val.empty())
                    {
                        return url::url_decode(val);
                    }
                }
            }
        }
        idx = find_ascii_ci(sv, "filename=");
        if (idx != std::string_view::npos)
        {
            auto start = idx + 9;
            if (start < sv.size())
            {
                if (sv[start] == '"')
                {
                    ++start;
                    auto end = sv.find('"', start);
                    return std::string(sv.substr(start, end - start));
                }
                auto end = sv.find(';', start);
                return std::string(httplib::util::detail::trim_ascii_space(sv.substr(start, end - start)));
            }
        }
        return {};
    }

    inline std::optional<url::url_info>
    parse_redirect(httplib::headers const& headers, url::scheme current)
    {
        auto loc = headers[http::field::location];
        if (loc.empty())
        {
            return std::nullopt;
        }
        auto classified = classify_location(loc, current);
        if (classified.absolute)
        {
            auto r = url::parse_url(classified.value);
            if (!r)
            {
                return std::nullopt;
            }
            url::url_info t = *r;
            t.port = t.effective_port();
            t.path = r->target(false);
            t.query.clear();
            return t;
        }
        url::url_info t;
        t.path = std::move(classified.value);
        return t;
    }

} // namespace httplib::client::detail
