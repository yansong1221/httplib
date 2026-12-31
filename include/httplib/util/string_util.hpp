#pragma once

/// \file
/// \brief 纯字符串工具，不依赖 Boost.Asio / 协程。
/// \details 从 \c httplib/util/misc.hpp 拆出：misc.hpp 里的
///          `make_ready_awaitable` / `make_coro_handler` 会拉进 `net::awaitable`，
///          只做字符串切分/解析的调用方（如 db 的标识符处理）不该付这份代价。
///          `misc.hpp` 仍包含本头，原有包含关系保持兼容。

#include "httplib/export.hpp"
#include <charconv>
#include <concepts>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::util
{
    namespace detail
    {
        /// 与 boost::trim_copy 默认判定一致的 ASCII 空白裁剪：直接返回原串的子视图，
        /// 不构造 std::locale（boost::trim 的默认分类器每次都会构造/析构 locale）。
        inline std::string_view
        trim_ascii_space(std::string_view s) noexcept
        {
            auto const is_space = [](char c) noexcept
            { return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r'; };
            while (!s.empty() && is_space(s.front()))
            {
                s.remove_prefix(1);
            }
            while (!s.empty() && is_space(s.back()))
            {
                s.remove_suffix(1);
            }
            return s;
        }
    } // namespace detail

    /// \brief util::split 的回调版本：逐段交给 \c fn，回调返回 false 时提前结束。
    /// \details 分段、trim、空段处理与 util::split 完全一致，避免调用方为一次遍历
    ///          额外构造临时 vector；util::split 自身也复用这套实现以保持语义同步。
    template <class Fn>
    bool
    split_visit(std::string_view str, std::string_view delimiter, Fn&& fn, bool compress = true)
    {
        if (str.empty())
        {
            return true;
        }
        if (delimiter.empty())
        {
            return fn(str);
        }

        std::string_view::size_type pos = 0;
        while (pos != std::string_view::npos)
        {
            auto const pos_found = str.find(delimiter, pos);
            if (pos_found == 0)
            {
                pos += delimiter.size();
                continue;
            }

            auto s = str.substr(pos, pos_found - pos);
            if (compress)
            {
                s = detail::trim_ascii_space(s);
            }
            if (!fn(s))
            {
                return false;
            }

            if (pos_found + delimiter.size() >= str.size())
            {
                break;
            }
            if (pos_found == std::string_view::npos)
            {
                break;
            }
            pos = pos_found + delimiter.size();
        }
        return true;
    }

    template <typename T>
        requires std::integral<T> || std::floating_point<T>
    T
    from_chars_strict(std::string_view sv)
    {
        T val {};
        auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
        if (ec != std::errc {} || p != sv.data() + sv.size())
        {
            throw std::runtime_error("cannot convert '" + std::string(sv) + "'");
        }
        return val;
    }

    /// \brief ASCII 大小写不敏感比较（只折叠 ASCII 字母，不依赖 locale 或 Boost）。
    inline bool
    iequals(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            auto const ca = a[i];
            auto const cb = b[i];
            if (ca == cb)
            {
                continue;
            }
            auto const la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca - 'A' + 'a') : ca;
            auto const lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb - 'A' + 'a') : cb;
            if (la != lb)
            {
                return false;
            }
        }
        return true;
    }

    /// \brief ASCII 大小写不敏感前缀比较。
    inline bool
    istarts_with(std::string_view s, std::string_view prefix) noexcept
    {
        return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
    }

    /** 按 delimiter 切分字符串；compress=true 时对每段做 trim，并跳过空段。
     */
    HTTPLIB_API std::vector<std::string_view> split(std::string_view str,
                                                    std::string_view delimiter,
                                                    bool compress = true);

} // namespace httplib::util
