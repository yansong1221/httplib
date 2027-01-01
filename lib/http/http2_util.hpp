#pragma once
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace httplib::http
{
    /**
     * @brief 解析 Content-Length 头值。
     *
     * 仅接受纯十进制数字（不允许符号、空白或尾随字符），与 HTTP/1 解析器保持一致的
     * 严格语义。服务端请求体长度与客户端响应体长度共用该实现。
     *
     * @return 解析成功返回数值，失败返回 @c std::nullopt。
     */
    inline std::optional<std::uint64_t>
    parse_content_length(std::string_view s) noexcept
    {
        if (s.empty())
        {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        auto const res = std::from_chars(s.data(), s.data() + s.size(), value);
        if (res.ec != std::errc {} || res.ptr != s.data() + s.size())
        {
            return std::nullopt;
        }
        return value;
    }

    /**
     * @brief 解析 HTTP/2 `:status` 伪头。
     *
     * @param s 状态码文本，必须恰好为 3 位十进制数字。
     * @param out 解析成功时写入状态码。
     * @return 格式合法返回 true。
     */
    inline bool
    parse_status(std::string_view s, int& out) noexcept
    {
        if (s.size() != 3)
        {
            return false;
        }
        int value = 0;
        for (char c : s)
        {
            if (c < '0' || c > '9')
            {
                return false;
            }
            value = value * 10 + (c - '0');
        }
        out = value;
        return true;
    }
} // namespace httplib::http
