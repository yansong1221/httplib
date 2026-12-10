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

    /** 按 delimiter 切分字符串；compress=true 时对每段做 trim，并跳过空段。
     */
    HTTPLIB_API std::vector<std::string_view> split(std::string_view str,
                                                    std::string_view delimiter,
                                                    bool compress = true);

} // namespace httplib::util
