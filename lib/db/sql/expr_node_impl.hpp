#pragma once

/// \file
/// \brief 表达式内部节点（库内不透明实现）。
/// \details
/// 公共头 \c httplib/db/sql/expr_node.hpp 只暴露不透明句柄 `expr` 与公开枚举；
/// 节点结构体、variant 与 `expr_node` 定义集中在这里。仅允许 \c lib/ 内部包含。

#include "httplib/db/sql/expr_node.hpp"
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace httplib::db::sql
{

    /// 列引用：渲染成 `{col}`。
    struct expr_column
    {
        identifier_parts parts;
    };

    /// 绑定值：渲染成 `:v`。
    struct expr_value
    {
        param value;
    };

    /// 预渲染片段：原样拼接。用于手写 SQL 逃生口（`wrap(fragment)`）与内部已渲染片段。
    struct expr_fragment
    {
        fragment frag;
    };

    /// 原样可信文本（常量、方言函数等）。
    struct expr_raw
    {
        std::string text;
    };

    /// 函数调用：`NAME(args...)`。
    struct expr_function
    {
        std::string name;
        std::vector<expr> args;
    };

    /// 二元运算：`(lhs op rhs)`，op 形如 `+` / `=`。
    struct expr_binary
    {
        std::string op;
        expr lhs;
        expr rhs;
    };

    /// 一元运算：`(op operand)`，op 形如 `-` / `NOT`。
    struct expr_unary
    {
        std::string op;
        expr operand;
    };

    /// 二元位运算节点；运算符词汇枚举在公开头 `expr_bitwise::op`。
    struct expr_bitwise_node
    {
        expr_bitwise::op kind = expr_bitwise::op::bit_and;
        expr lhs;
        expr rhs;
    };

    /// `CAST(value AS type)`。
    struct expr_cast
    {
        expr value;
        std::string type;
    };

    /// 时间加减节点；单位词汇枚举在公开头 `expr_interval_add::unit`。
    struct expr_interval_add_node
    {
        expr base;
        expr amount;
        expr_interval_add::unit kind = expr_interval_add::unit::minute;
    };

    /// Unix 秒 → 日期时间节点；具体拼写由方言渲染。
    struct expr_from_unix_time_node
    {
        expr seconds;
    };

    /// `{column} = value` 赋值（UPDATE SET 用；不包外层括号，符合 SET 语法）。
    struct expr_assign
    {
        identifier_parts column;
        expr value;
    };

    /// upsert 冲突时“本次插入提出的值”：由方言渲染成 `excluded.{col}` / `new.{col}` 等。
    /// 只能用于 upsert 的更新表达式；其他地方使用会生成数据库不认识的引用。
    struct expr_incoming
    {
        identifier_parts column;
    };

    /// `value [NOT] IN (items...)`。
    struct expr_in
    {
        expr value;
        std::vector<expr> items;
        bool negate = false;
    };

    /// `value [NOT] BETWEEN low AND high`。
    struct expr_between
    {
        expr value;
        expr low;
        expr high;
        bool negate = false;
    };

    /// `value IS [NOT] NULL`。
    struct expr_is_null
    {
        expr value;
        bool negate = false;
    };

    /// `value [NOT] LIKE pattern ESCAPE 'x'`；`escape` 必须是可见 ASCII 且非 `'` / `\`。
    struct expr_like
    {
        expr value;
        expr pattern;
        char escape;
        bool negate = false;
    };

    /// `a AND b ...` / `a OR b ...`：n 元逻辑组合。渲染时跳过空项；
    /// 单项原样返回（不加括号），多项整体加一层括号。
    struct expr_logical
    {
        std::string op; ///< `AND` 或 `OR`
        std::vector<expr> items;
    };

    /// `CASE WHEN ... THEN ... [ELSE ...] END`。
    struct expr_case
    {
        /// 预留简单 CASE（`CASE x WHEN ...`）；当前构造入口只生成 searched CASE。
        std::optional<expr> operand;
        std::vector<std::pair<expr, expr>> whens;
        std::optional<expr> else_value;
    };

    /// 标量子查询：渲染成 `(subquery)`，由同一方言递归编译。
    struct expr_subquery
    {
        std::shared_ptr<statement const> query;
    };

    using expr_variant = std::variant<expr_column,
                                      expr_value,
                                      expr_fragment,
                                      expr_raw,
                                      expr_function,
                                      expr_binary,
                                      expr_unary,
                                      expr_bitwise_node,
                                      expr_cast,
                                      expr_interval_add_node,
                                      expr_from_unix_time_node,
                                      expr_assign,
                                      expr_incoming,
                                      expr_in,
                                      expr_between,
                                      expr_is_null,
                                      expr_like,
                                      expr_logical,
                                      expr_case,
                                      expr_subquery>;

    struct expr_node
    {
        expr_variant value;
    };

} // namespace httplib::db::sql
