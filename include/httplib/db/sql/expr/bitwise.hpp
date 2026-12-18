#pragma once

/// \file
/// \brief 位运算表达式及其便捷值形态与运算符重载。

#include "httplib/db/sql/expr/core.hpp"
#include "httplib/export.hpp"
#include <utility>

namespace httplib::db::sql
{

    // ---- 位运算 ----
    /// 按位与：`(lhs & rhs)`；值仍走绑定参数。
    HTTPLIB_API expr bit_and(expr lhs, expr rhs);
    /// 按位或：`(lhs | rhs)`。
    HTTPLIB_API expr bit_or(expr lhs, expr rhs);
    /// 按位异或：`(lhs ^ rhs)`（SQLite 方言展开为等价的 `|` / `&` 表达式）。
    HTTPLIB_API expr bit_xor(expr lhs, expr rhs);
    /// 按位取反：`(~e)`。
    HTTPLIB_API expr bit_not(expr e);
    /// 左移：`(value << count)`（SQL Server 方言渲染为 `LEFT_SHIFT`）。
    HTTPLIB_API expr shift_left(expr value, expr count);
    /// 右移：`(value >> count)`（SQL Server 方言渲染为 `RIGHT_SHIFT`）。
    HTTPLIB_API expr shift_right(expr value, expr count);

    /// 位测试：`(value & mask) <> 0`（掩码中任一位置位即为真）。
    HTTPLIB_API expr bit_test(expr value, expr mask);

    /// 位运算便捷写法：第二操作数直接传值，内部自动包成 \ref val。
    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_and(expr lhs, T&& rhs)
    {
        return bit_and(std::move(lhs), val(std::forward<T>(rhs)));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_and(T&& lhs, expr rhs)
    {
        return bit_and(val(std::forward<T>(lhs)), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_or(expr lhs, T&& rhs)
    {
        return bit_or(std::move(lhs), val(std::forward<T>(rhs)));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_or(T&& lhs, expr rhs)
    {
        return bit_or(val(std::forward<T>(lhs)), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_xor(expr lhs, T&& rhs)
    {
        return bit_xor(std::move(lhs), val(std::forward<T>(rhs)));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_xor(T&& lhs, expr rhs)
    {
        return bit_xor(val(std::forward<T>(lhs)), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    shift_left(expr value, T&& count)
    {
        return shift_left(std::move(value), val(std::forward<T>(count)));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    shift_right(expr value, T&& count)
    {
        return shift_right(std::move(value), val(std::forward<T>(count)));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    bit_test(expr value, T&& mask)
    {
        return bit_test(std::move(value), val(std::forward<T>(mask)));
    }

    /// 运算符写法：`a & b` / `a | b` / `a ^ b` / `~a` / `a << n` / `a >> n`，
    /// 等价于对应的 `bit_and` / `bit_or` / `bit_xor` / `bit_not` / `shift_left` / `shift_right`。
    HTTPLIB_API expr operator&(expr lhs, expr const& rhs);
    HTTPLIB_API expr operator|(expr lhs, expr const& rhs);
    HTTPLIB_API expr operator^(expr lhs, expr const& rhs);
    HTTPLIB_API expr operator~(expr e);
    HTTPLIB_API expr operator<<(expr lhs, expr const& rhs);
    HTTPLIB_API expr operator>>(expr lhs, expr const& rhs);

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator&(expr lhs, T&& rhs)
    {
        return bit_and(std::move(lhs), std::forward<T>(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator&(T&& lhs, expr rhs)
    {
        return bit_and(std::forward<T>(lhs), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator|(expr lhs, T&& rhs)
    {
        return bit_or(std::move(lhs), std::forward<T>(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator|(T&& lhs, expr rhs)
    {
        return bit_or(std::forward<T>(lhs), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator^(expr lhs, T&& rhs)
    {
        return bit_xor(std::move(lhs), std::forward<T>(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator^(T&& lhs, expr rhs)
    {
        return bit_xor(std::forward<T>(lhs), std::move(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator<<(expr lhs, T&& rhs)
    {
        return shift_left(std::move(lhs), std::forward<T>(rhs));
    }

    template <typename T>
        requires detail::bitwise_value<T>
    expr
    operator>>(expr lhs, T&& rhs)
    {
        return shift_right(std::move(lhs), std::forward<T>(rhs));
    }

} // namespace httplib::db::sql
