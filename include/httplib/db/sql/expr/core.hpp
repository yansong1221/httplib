#pragma once

/// \file
/// \brief 表达式核心构造入口：列 / 字面量 / 函数、算术与一元运算、CASE、SET 赋值、子查询。
/// \details 基础概念（\ref expr_args / \ref bitwise_value）也定义在这里，供其他表达式子头复用。
///          条件、位运算、函数与 LIKE 分别在 \c condition.hpp / \c bitwise.hpp /
///          \c functions.hpp / \c like.hpp。

#include "httplib/db/sql/expr_node.hpp"
#include "httplib/export.hpp"
#include <concepts>
#include <initializer_list>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::db::sql
{

    namespace detail
    {
        /// 列表形入口的可变参数约束：至少一个参数，且都能隐式转成 \ref expr。
        template <typename... Args>
        concept expr_args = sizeof...(Args) > 0 && (std::convertible_to<Args, expr> && ...);

        /// 可直接包成 \ref val 的位运算操作数（排除 expr 本身，避免与 expr 重载歧义）。
        template <typename T>
        concept bitwise_value = !std::same_as<std::decay_t<T>, expr>
                                && requires(T&& value) { to_param(std::forward<T>(value)); };
    } // namespace detail

    /// 列引用：`identifier_parts` 形式（表达式构造核心）；DTO 成员指针的
    /// `col<&T::member>([qualifier])` 重载在 `sql/reflect.hpp`。
    HTTPLIB_API expr col(identifier_parts parts);

    /// 列星号 `*`：`SELECT *` 的列（`.column(star())`），也可作聚合参数。
    HTTPLIB_API expr star();

    /// 参数值：`:v`（唯一占位名在渲染期生成）。
    template <typename T>
    expr
    val(T&& v)
    {
        return detail::make_value_expr(::httplib::db::to_param(std::forward<T>(v)));
    }

    /// 原样文本（非参数化）。只用于常量或方言函数等可信内容。
    HTTPLIB_API expr raw(std::string_view text);

    /// 把一段已经构造好的片段（手写 SQL 或 `fragment` 逃生口）原样包进表达式；空片段返回空表达式。
    HTTPLIB_API expr wrap(fragment f);

    /// 函数调用：`NAME(arg, ...)`；`name` 必须是合法标识符（字母/数字/下划线）。
    HTTPLIB_API expr func(std::string_view name, std::initializer_list<expr> args);

    /// 同上，参数直接列出，不必套 `{ }`：`func("LOWER", col({"name"}))`。
    /// 无参函数仍用 `func("NOW", {})`（本重载要求至少一个参数）。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    func(std::string_view name, Args&&... args)
    {
        return func(name, std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    // ---- 算术 / 一元运算 ----
    HTTPLIB_API expr add(expr lhs, expr rhs);
    HTTPLIB_API expr sub(expr lhs, expr rhs);
    HTTPLIB_API expr mul(expr lhs, expr rhs);
    HTTPLIB_API expr div(expr lhs, expr rhs);
    HTTPLIB_API expr mod(expr lhs, expr rhs);
    /// 取负：`(-e)`。
    HTTPLIB_API expr neg(expr e);
    /// 逻辑非：`(NOT e)`。
    HTTPLIB_API expr not_(expr e);

    // ---- CASE ----
    /// `CASE WHEN cond THEN value ... [ELSE else_] END`；`whens` 不能为空。
    HTTPLIB_API expr case_when(std::initializer_list<std::pair<expr, expr>> whens, expr else_ = {});

    // ---- SET 赋值 ----
    /// 生成 `{column} = value` 赋值表达式（UPDATE SET 用）。
    HTTPLIB_API expr assign(identifier_parts column, expr value);

    /// 同上；值直接传，内部自动包成 \ref val（`assign("n", 1)` 等价于
    /// `assign("n", val(1))`）。`expr` 仍走上面的重载。
    template <typename T>
        requires(!std::same_as<std::decay_t<T>, expr> && requires(T&& v) { to_param(std::forward<T>(v)); })
    expr
    assign(identifier_parts column, T&& value)
    {
        return assign(std::move(column), val(std::forward<T>(value)));
    }

    /// upsert 冲突时“本次插入提出的列值”：方言渲染成 `excluded.{col}` / `new.{col}` 等。
    /// 用于 upsert 冲突更新表达式（`on_conflict_set`），例如
    /// `assign(col, add(incoming(col), val(1)))`。
    HTTPLIB_API expr incoming(identifier_parts column);

    /// 标量子查询：`(subquery)`；执行时由同一方言递归编译。
    HTTPLIB_API expr subquery(statement query);

} // namespace httplib::db::sql
