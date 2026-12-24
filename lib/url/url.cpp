#include "httplib/url/url.hpp"
#include <boost/algorithm/string/predicate.hpp>
#include <boost/core/detail/string_view.hpp>
#include <boost/url.hpp>
#include <boost/url/encode.hpp>
#include <boost/url/encoding_opts.hpp>
#include <boost/url/pct_string_view.hpp>
#include <boost/url/rfc/unreserved_chars.hpp>
#include <format>
#include <string>

namespace httplib::url
{

    namespace
    {
        boost::core::string_view
        as_boost_view(std::string_view s) noexcept
        {
            return { s.data(), s.size() };
        }

        std::string
        decode(std::string_view str, bool plus_as_space)
        {
            // make_pct_string_view 校验整个字符串；非法转义时沿用 §6.18b 决策，
            // 整串原样返回，不做部分解码。
            auto const pct = boost::urls::make_pct_string_view(as_boost_view(str));
            if (!pct)
            {
                return std::string(str);
            }
            boost::urls::encoding_opts opt;
            opt.space_as_plus = plus_as_space;
            return pct->decode(opt);
        }

        std::string
        encode(std::string_view value, bool space_as_plus)
        {
            boost::urls::encoding_opts opt;
            opt.space_as_plus = space_as_plus;
            return boost::urls::encode(as_boost_view(value), boost::urls::unreserved_chars, opt);
        }

    } // namespace

    std::string
    url_decode(std::string_view str)
    {
        return decode(str, false);
    }

    std::string
    url_encode(std::string_view value)
    {
        return encode(value, false);
    }

    std::string
    form_urldecode(std::string_view str)
    {
        return decode(str, true);
    }

    std::string
    form_urlencode(std::string_view value)
    {
        return encode(value, true);
    }

    bool
    url_info::is_ssl() const noexcept
    {
        return boost::algorithm::iequals(scheme, "https") || boost::algorithm::iequals(scheme, "wss");
    }

    std::string
    url_info::target(bool include_fragment) const
    {
        std::string s;
        s.reserve(path.size() + query.size() + fragment.size() + 3);
        // origin-form 必须以 '/' 开头：authority 在但 path 缺省时补 "/"（“http://h?a=1” -> "/?a=1"）。
        s += path.empty() ? "/" : path;
        if (!query.empty())
        {
            s += '?';
            s += query;
        }
        if (include_fragment && !fragment.empty())
        {
            s += '#';
            s += fragment;
        }
        return s;
    }

    std::string
    url_info::to_url() const
    {
        std::string s;
        s.reserve(scheme.size() + host.size() + path.size() + query.size() + fragment.size() + 8);
        s += scheme;
        s += "://";
        if (!userinfo.empty())
        {
            s += userinfo;
            s += '@';
        }
        s += make_host_value(host, port ? port : default_port(transport()), transport());
        s += target();
        return s;
    }

    boost::system::result<url_info>
    parse_url(std::string_view url)
    {
        auto r = boost::urls::parse_uri(url);
        if (!r)
        {
            return r.error();
        }

        auto const& u = *r;
        url_info out;
        out.scheme = std::string(u.scheme());
        out.userinfo = u.has_userinfo() ? std::string(u.encoded_userinfo()) : std::string {};
        out.host = std::string(u.host());
        out.port = u.has_port() ? u.port_number() : 0;
        out.path = std::string(u.encoded_path());
        out.query = u.has_query() ? std::string(u.encoded_query()) : std::string {};
        out.fragment = u.has_fragment() ? std::string(u.encoded_fragment()) : std::string {};
        return out;
    }

    std::string
    resolve(std::string_view base_target, std::string_view location)
    {
        // boost::urls 的 reference resolution（RFC 3986 §5.2）需要带 scheme/authority 的绝对
        // base；用占位 authority 合成，解析后只取 path?query（同 authority，fragment 不入 target）。
        std::string base = "http://x";
        if (base_target.empty() || base_target.front() != '/')
        {
            base += '/';
        }
        base += base_target;

        boost::urls::url dest;
        auto r = boost::urls::resolve(boost::urls::url_view(base), boost::urls::url_view(location), dest);
        if (!r)
        {
            return std::string(base_target);
        }
        auto target = dest.encoded_target();
        return target.empty() ? std::string("/") : std::string(target);
    }

    std::string
    make_host_value(std::string_view host_in, uint16_t port, scheme s)
    {
        std::string host(host_in);
        // IPv6字面量在 Host 头/URL 中需要方括号；已带括号的 host 不重复包裹。
        if (host.find(':') != std::string::npos && !(host.front() == '[' && host.back() == ']'))
        {
            host = std::format("[{}]", host);
        }

        if (port != default_port(s))
        {
            return std::format("{}:{}", host, port);
        }
        return host;
    }

    std::string
    make_url_value(std::string_view host, uint16_t port, scheme s, std::string_view target, std::string_view url_scheme)
    {
        using namespace std::string_view_literals;

        return std::format("{}://{}{}",
                           (url_scheme.empty() ? to_string(s) : url_scheme),
                           make_host_value(host, port, s),
                           target);
    }

} // namespace httplib::url
