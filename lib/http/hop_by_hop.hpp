#pragma once
#include "httplib/util/string_util.hpp"
#include <string_view>

namespace httplib::http
{
    /**
     * @brief 判断字段名是否属于 HTTP/2 禁止上线的逐跳头（RFC 9113 §8.2.2）。
     *
     * @param name 字段名（大小写不敏感比较）。
     * @param connection_tokens 原 Connection 头的值；其中列出的 token 同样视为逐跳。
     * @return 为真表示该字段应从 HTTP/2 报文中过滤掉。
     */
    inline bool
    is_hop_by_hop(std::string_view name, std::string_view connection_tokens) noexcept
    {
        static constexpr std::string_view hop[] = {
            "connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "http2-settings", "te"
        };
        for (auto const fixed : hop)
        {
            if (util::iequals(name, fixed))
            {
                return true;
            }
        }
        if (connection_tokens.empty())
        {
            return false;
        }
        std::string_view rest = connection_tokens;
        while (!rest.empty())
        {
            auto const comma = rest.find(',');
            auto token = rest.substr(0, comma);
            while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
            {
                token.remove_prefix(1);
            }
            while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
            {
                token.remove_suffix(1);
            }
            if (!token.empty() && util::iequals(name, token))
            {
                return true;
            }
            if (comma == std::string_view::npos)
            {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
        return false;
    }

    /**
     * @brief 判断字段名是否为请求方向禁止出现的逐跳头（RFC 9113 §8.2.2）。
     *
     * 与响应方向的过滤不同，请求里的 `te` 允许出现且只允许取值 "trailers"，
     * 由调用方单独校验，因此不在本固定列表内。
     *
     * @param name 字段名（大小写不敏感比较）。
     * @return 为真表示该字段不得出现在 HTTP/2 请求中。
     */
    inline bool
    is_forbidden_request_header(std::string_view name) noexcept
    {
        static constexpr std::string_view hop[]
            = { "connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "http2-settings" };
        for (auto const fixed : hop)
        {
            if (util::iequals(name, fixed))
            {
                return true;
            }
        }
        return false;
    }
} // namespace httplib::http
