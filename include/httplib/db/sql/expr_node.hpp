#pragma once

#include "httplib/db/sql/fragment.hpp"
#include "httplib/export.hpp"
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

/// \brief 结构化 SQL 表达式节点。
/// \details
/// 与「预先渲染成 fragment」不同，\ref httplib::db::sql::expr 只保存**结构**（列 / 值 / 函数 /
/// 运算 / CASE / 标量子查询……）。执行时由会话后端的方言递归渲染：标识符与值占位名都在渲染期
/// 才生成，因此同一个表达式可以安全地在一个查询里出现多次；标量子查询也由同一方言编译。
/// \n
/// 本头只定义类型与节点；构造入口（col / val / add / case_when……）在 \c expr.hpp。
/// 独立的 `expr_node.hpp` 让 `statement.hpp` / `dsl.hpp` 能引用表达式类型，
/// 而不必引入构造入口（`expr.hpp`）。

namespace httplib::db
{
    class statement;
}

namespace httplib::db::sql
{

    struct expr_node;

    /// \brief 结构化 SQL 表达式（值语义，内部共享不可变节点）。
    class HTTPLIB_API expr
    {
      public:
        expr() = default;

        /// 是否为空（未构造 / 空片段）。
        bool
        empty() const noexcept
        {
            return node_ == nullptr;
        }

        explicit
        operator bool() const noexcept
        {
            return node_ != nullptr;
        }

        /// 底层节点；空表达式返回 `nullptr`。供执行期方言渲染。
        expr_node const*
        node() const noexcept
        {
            return node_.get();
        }

        /// 用默认（ANSI）方言渲染成片段。含标量子查询时同样会被编译。
        /// 主要供调试 / 旧代码取文本；正式执行请交给 builder + session。
        fragment to_fragment() const;

        /// 由节点构造（表达式构造函数使用，不建议手工调用）。
        explicit expr(std::shared_ptr<expr_node const> node);

      private:
        std::shared_ptr<expr_node const> node_;
    };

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

    /// 二元位运算：`&` / `|` / `^` / `<<` / `>>`。渲染交给方言，
    /// 以便 SQLite 展开没有原生运算符的 XOR、SQL Server 改用移位函数。
    struct expr_bitwise
    {
        enum class op
        {
            bit_and,
            bit_or,
            bit_xor,
            shift_left,
            shift_right,
        };

        op kind = op::bit_and;
        expr lhs;
        expr rhs;
    };

    /// `CAST(value AS type)`。
    struct expr_cast
    {
        expr value;
        std::string type;
    };

    /// 时间加减 n 个单位：语义固定为「时间 + n 单位」，具体拼写由方言渲染
    /// （MySQL `DATE_ADD(base, INTERVAL n MINUTE)`、SQLite `datetime(base, n || ' minutes')`、
    /// SQL Server `DATEADD(minute, n, base)`）。`amount` 是绑定值，不拼字面量。
    struct expr_interval_add
    {
        /// 时间单位；只允许这几种，渲染时映射成固定字符串，不接受自由输入。
        enum class unit
        {
            second,
            minute,
            hour,
            day,
        };

        expr base;
        expr amount;
        unit kind = unit::minute;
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
                                      expr_bitwise,
                                      expr_cast,
                                      expr_interval_add,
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

    inline expr::expr(std::shared_ptr<expr_node const> node) : node_(std::move(node)) {}

} // namespace httplib::db::sql
