#pragma once

/// \file
/// \brief 条件表达式：比较、IN / BETWEEN、IS NULL 与 AND / OR 逻辑组合。

#include "httplib/db/sql/expr/core.hpp"
#include "httplib/export.hpp"
#include <initializer_list>
#include <span>
#include <utility>
#include <vector>

namespace httplib::db::sql
{

    // ---- 比较 ----
    /// 比较运算符；\ref cmp 只接受这里的枚举，不接受自由字符串，避免注入面。
    /// 每个枚举值都有同名便捷函数（`eq` / `ne` / `lt` / `le` / `gt` / `ge`）。
    enum class cmp_op
    {
        eq, ///< 等于：`=`
        ne, ///< 不等于：`<>`
        lt, ///< 小于：`<`
        le, ///< 小于等于：`<=`
        gt, ///< 大于：`>`
        ge  ///< 大于等于：`>=`
    };

    /// 生成 `lhs op rhs` 表达式，可直接交给 `where(expr)` / `having(expr)`。
    HTTPLIB_API expr cmp(cmp_op op, expr lhs, expr rhs);

    /// 比较运算符的便捷写法，等价于 `cmp(cmp_op::eq, lhs, rhs)`。
    inline expr
    eq(expr lhs, expr rhs)
    {
        return cmp(cmp_op::eq, std::move(lhs), std::move(rhs));
    }

    /// 等价于 `cmp(cmp_op::ne, lhs, rhs)`。
    inline expr
    ne(expr lhs, expr rhs)
    {
        return cmp(cmp_op::ne, std::move(lhs), std::move(rhs));
    }

    /// 等价于 `cmp(cmp_op::lt, lhs, rhs)`。
    inline expr
    lt(expr lhs, expr rhs)
    {
        return cmp(cmp_op::lt, std::move(lhs), std::move(rhs));
    }

    /// 等价于 `cmp(cmp_op::le, lhs, rhs)`。
    inline expr
    le(expr lhs, expr rhs)
    {
        return cmp(cmp_op::le, std::move(lhs), std::move(rhs));
    }

    /// 等价于 `cmp(cmp_op::gt, lhs, rhs)`。
    inline expr
    gt(expr lhs, expr rhs)
    {
        return cmp(cmp_op::gt, std::move(lhs), std::move(rhs));
    }

    /// 等价于 `cmp(cmp_op::ge, lhs, rhs)`。
    inline expr
    ge(expr lhs, expr rhs)
    {
        return cmp(cmp_op::ge, std::move(lhs), std::move(rhs));
    }

    // ---- 条件便捷写法：列用 identifier_parts 传入，值仍走绑定 ----
    /// 生成 `{col} op :v`。值与列的顺序沿用 `db::sql` 习惯（值在前、列在后）。
    template <typename T>
    expr
    cmp(cmp_op op, T&& value, identifier_parts parts)
    {
        return cmp(op, col(std::move(parts)), val(std::forward<T>(value)));
    }

    /// 等价于 `cmp(cmp_op::eq, value, parts)`。
    template <typename T>
    expr
    eq(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::eq, std::forward<T>(value), std::move(parts));
    }

    /// 等价于 `cmp(cmp_op::ne, value, parts)`。
    template <typename T>
    expr
    ne(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::ne, std::forward<T>(value), std::move(parts));
    }

    /// 等价于 `cmp(cmp_op::lt, value, parts)`。
    template <typename T>
    expr
    lt(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::lt, std::forward<T>(value), std::move(parts));
    }

    /// 等价于 `cmp(cmp_op::le, value, parts)`。
    template <typename T>
    expr
    le(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::le, std::forward<T>(value), std::move(parts));
    }

    /// 等价于 `cmp(cmp_op::gt, value, parts)`。
    template <typename T>
    expr
    gt(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::gt, std::forward<T>(value), std::move(parts));
    }

    /// 等价于 `cmp(cmp_op::ge, value, parts)`。
    template <typename T>
    expr
    ge(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::ge, std::forward<T>(value), std::move(parts));
    }

    // ---- IN / BETWEEN ----
    /// `value [NOT] IN (items...)`；空列表生成 `1 = 0`（NOT 时 `1 = 1`），调用方无需判空。
    HTTPLIB_API expr in_(expr value, std::initializer_list<expr> items);
    HTTPLIB_API expr in_(expr value, std::span<expr const> items);
    HTTPLIB_API expr not_in(expr value, std::initializer_list<expr> items);
    HTTPLIB_API expr not_in(expr value, std::span<expr const> items);

    /// 同上，元素直接列出，不必套 `{ }`：`in_(value, a, b, c)`。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    in_(expr value, Args&&... args)
    {
        return in_(std::move(value), std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    not_in(expr value, Args&&... args)
    {
        return not_in(std::move(value), std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    /// `{col} [NOT] IN (value, ...)`：值集合 + 列；每个值单独绑定。空集合同上。
    template <typename Range>
    expr
    in_(Range const& values, identifier_parts parts)
    {
        std::vector<expr> items;
        for (auto const& value : values)
        {
            items.push_back(val(value));
        }
        return in_(col(std::move(parts)), std::span<expr const>(items));
    }

    template <typename Range>
    expr
    not_in(Range const& values, identifier_parts parts)
    {
        std::vector<expr> items;
        for (auto const& value : values)
        {
            items.push_back(val(value));
        }
        return not_in(col(std::move(parts)), std::span<expr const>(items));
    }

    /// `value [NOT] BETWEEN low AND high`。
    HTTPLIB_API expr between(expr value, expr low, expr high);
    HTTPLIB_API expr not_between(expr value, expr low, expr high);

    // ---- 空值 ----
    /// `value IS NULL`。
    HTTPLIB_API expr is_null(expr value);
    /// `value IS NOT NULL`。
    HTTPLIB_API expr is_not_null(expr value);
    /// `{col} IS [NOT] NULL`：列用 identifier_parts 传入。
    HTTPLIB_API expr is_null(identifier_parts parts);
    HTTPLIB_API expr is_not_null(identifier_parts parts);

    // ---- 逻辑组合 ----
    /// 用 AND 连接多个条件：空表达式跳过；0 项返回空表达式，1 项原样返回（不加括号），
    /// 多项渲染成 `(a AND b ...)`（只有一层括号）。
    HTTPLIB_API expr and_(std::initializer_list<expr> parts);
    HTTPLIB_API expr and_(std::span<expr const> parts);
    /// 同上，条件直接列出，不必套 `{ }`：`and_(a, b, c)`。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    and_(Args&&... args)
    {
        return and_(std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    /// 用 OR 连接多个条件，规则同 \ref and_。
    HTTPLIB_API expr or_(std::initializer_list<expr> parts);
    HTTPLIB_API expr or_(std::span<expr const> parts);
    /// 同上，条件直接列出，不必套 `{ }`：`or_(a, b, c)`。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    or_(Args&&... args)
    {
        return or_(std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    /// 等价于 `and_({lhs, rhs})`；重载运算符不短路，两侧都会求值。
    HTTPLIB_API expr operator&&(expr lhs, expr const& rhs);
    /// 等价于 `or_({lhs, rhs})`；同样不短路。
    HTTPLIB_API expr operator||(expr lhs, expr const& rhs);

} // namespace httplib::db::sql
