#pragma once

#include "httplib/db/sql/expr_node.hpp"
#include "httplib/export.hpp"
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

/// \brief SQL 表达式与条件构造：列引用、字面量、函数、算术、位运算、CASE、子查询，
///        以及比较 / IN / BETWEEN / NULL / LIKE 与 AND / OR 组合。
/// \details
/// 表达式是**结构化**的（见 \ref expr_node.hpp）：只在执行时由方言渲染，因此标量子查询也能
/// 交给同一方言递归编译。表达式用于 \ref select_builder 的列 / GROUP BY / ORDER BY、
/// HAVING 条件、UPDATE 的 SET，以及 `where` / `cmp` 的比较操作数。
/// \n
/// **条件只有这一种类型**：`eq` / `cmp` / `in_` / `between` / `is_null` / `like` / `and_` /
/// `or_` / `&&` / `||` 全部收、返回 \ref expr，可直接交给 `where(expr)` / `having(expr)` /
/// `where_if(bool, expr)`。手写 SQL 仍可走 \ref db::fragment 逃生口
/// （`where(fragment)`、`_sql` 字面量、`wrap`）；片段本身不再是条件构造入口。
/// \n
/// 占位名在**渲染期**生成，因此同一个表达式在一条查询里出现两次也不会撞名。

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

    /// 列引用：`{col}`（渲染时按方言引用）。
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

    // ---- 聚合 ----
    /// `COUNT(*)`。
    HTTPLIB_API expr count();
    /// `COUNT(e)`。
    HTTPLIB_API expr count(expr e);
    /// `SUM(e)`。
    HTTPLIB_API expr sum(expr e);
    /// `AVG(e)`。
    HTTPLIB_API expr avg(expr e);
    /// `MIN(e)`。
    HTTPLIB_API expr min(expr e);
    /// `MAX(e)`。
    HTTPLIB_API expr max(expr e);

    // ---- 常用函数 ----
    /// `COALESCE(a, b, ...)`。
    HTTPLIB_API expr coalesce(std::initializer_list<expr> args);
    /// 同上，参数直接列出。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    coalesce(Args&&... args)
    {
        return coalesce(std::initializer_list<expr> { std::forward<Args>(args)... });
    }

    /// `IFNULL(a, b)`。
    HTTPLIB_API expr ifnull(expr a, expr b);
    /// `CAST(e AS type)`；`type` 只接受标识符形态（可带 `(数字[,数字])`）。
    HTTPLIB_API expr cast(expr e, std::string_view type);
    /// 当前时间：`CURRENT_TIMESTAMP`（标准写法，各后端一致）。
    HTTPLIB_API expr now();

    /// 时间加减 n 个单位：语义「base + n unit」，由方言渲染成各自写法
    /// （MySQL `DATE_ADD(base, INTERVAL n MINUTE)`、SQLite `datetime(base, n || ' minutes')`、
    /// SQL Server `DATEADD(minute, n, base)`）。`amount` 走绑定参数，不内联；
    /// 可为负，减时间即传负数（各后端都接受负区间）。
    /// \param unit 单位（秒/分/时/天），渲染期映射成固定字符串，不接受自由输入。
    HTTPLIB_API expr date_add(expr base, std::int64_t amount, expr_interval_add::unit unit);

    /// 便捷写法：加 n 秒，等价 `date_add(base, n, second)`。
    inline expr
    add_seconds(expr base, std::int64_t n)
    {
        return date_add(std::move(base), n, expr_interval_add::unit::second);
    }

    /// 便捷写法：加 n 分钟，等价 `date_add(base, n, minute)`。
    inline expr
    add_minutes(expr base, std::int64_t n)
    {
        return date_add(std::move(base), n, expr_interval_add::unit::minute);
    }

    /// 便捷写法：加 n 小时，等价 `date_add(base, n, hour)`。
    inline expr
    add_hours(expr base, std::int64_t n)
    {
        return date_add(std::move(base), n, expr_interval_add::unit::hour);
    }

    /// 便捷写法：加 n 天，等价 `date_add(base, n, day)`。
    inline expr
    add_days(expr base, std::int64_t n)
    {
        return date_add(std::move(base), n, expr_interval_add::unit::day);
    }

    /// Unix 秒转日期时间表达式（`seconds` 通常是 `val(int64_t)`，走绑定参数）。
    /// 各方言统一返回当前会话/服务器时区的本地墙上时间：
    /// MySQL `FROM_UNIXTIME(seconds)`（会话 `time_zone`）、SQLite
    /// `datetime(seconds, 'unixepoch', 'localtime')`（本机时区）、SQL Server
    /// `DATEADD(second, seconds, DATEADD(second, DATEDIFF(second, GETUTCDATE(), GETDATE()),
    /// CAST('1970-01-01' AS datetime2)))`（服务器当前本地时间偏移）；ANSI 默认把 UTC 时间点
    /// 经 `AT LOCAL` 转到会话时区。
    HTTPLIB_API expr from_unix_time(expr seconds);

    /// 字符串拼接：`CONCAT(a, ...)`；SQLite 方言渲染成 `a || b`。
    HTTPLIB_API expr concat(std::initializer_list<expr> args);
    /// 同上，参数直接列出。
    template <typename... Args>
        requires detail::expr_args<Args...>
    expr
    concat(Args&&... args)
    {
        return concat(std::initializer_list<expr> { std::forward<Args>(args)... });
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

    // ---- CASE ----
    /// `CASE WHEN cond THEN value ... [ELSE else_] END`；`whens` 不能为空。
    HTTPLIB_API expr case_when(std::initializer_list<std::pair<expr, expr>> whens, expr else_ = {});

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

    // ---- 空值 / LIKE ----
    /// `value IS NULL`。
    HTTPLIB_API expr is_null(expr value);
    /// `value IS NOT NULL`。
    HTTPLIB_API expr is_not_null(expr value);
    /// `{col} IS [NOT] NULL`：列用 identifier_parts 传入。
    HTTPLIB_API expr is_null(identifier_parts parts);
    HTTPLIB_API expr is_not_null(identifier_parts parts);

    /// LIKE 的默认转义符，与 \ref like 生成的 `ESCAPE` 子句、\ref escape_like 的默认参数一致。
    inline constexpr char like_escape = '~';

    /// 转义 LIKE pattern：转义符 / `%` / `_` 按字面匹配。只做转义，不补通配符；
    /// 模糊匹配请在两侧补 `%`（见 \ref like）。空串返回空串。
    /// `escape` 默认与 \ref like_escape 一致；传给 \ref like 时两处必须相同。
    HTTPLIB_API std::string escape_like(std::string_view value, char escape = like_escape);

    /// 字面量 LIKE 的匹配方式：值先经 \ref escape_like 转义，再按 mode 补两侧通配符。
    enum class like_mode
    {
        contains, ///< `%value%`
        prefix,   ///< `value%`
        suffix,   ///< `%value`
    };

    /// `value [NOT] LIKE pattern ESCAPE 'x'`；转义符校验规则同 \ref escape_like
    /// （可见 ASCII 且非 `'` / `\`，否则抛 `std::invalid_argument`）。
    HTTPLIB_API expr like(expr value, expr pattern, char escape = like_escape);
    HTTPLIB_API expr not_like(expr value, expr pattern, char escape = like_escape);
    /// `{col} [NOT] LIKE :v ESCAPE '<escape>'`：pattern 是绑定值（通常先过
    /// \ref escape_like），转义符校验同上。
    HTTPLIB_API expr like(std::string_view pattern, identifier_parts parts, char escape = like_escape);
    HTTPLIB_API expr not_like(std::string_view pattern, identifier_parts parts, char escape = like_escape);

    // ---- 字面量 LIKE：转义 + 按 mode 补通配符 ----
    namespace detail
    {
        /// 按 \ref like_escape 转义 value，再按 mode 补通配符。
        inline std::string
        like_pattern(std::string_view value, like_mode mode)
        {
            auto pattern = escape_like(value);
            switch (mode)
            {
                case like_mode::contains:
                    return "%" + pattern + "%";
                case like_mode::prefix:
                    return pattern + "%";
                case like_mode::suffix:
                    return "%" + pattern;
            }
            throw std::invalid_argument("db::sql::like: unknown match mode");
        }
    } // namespace detail

    /// 字面量 LIKE：`value` 经 \ref escape_like 转义，并按 \ref like_mode 补通配符；
    /// 转义符固定为 \ref like_escape（需要自定义转义符时改走 raw pattern 重载）。
    /// 列形式的目标是 `{col}`，expr 形式的目标是已构造的列表达式。
    inline expr
    like(std::string_view value, identifier_parts parts, like_mode mode)
    {
        return like(detail::like_pattern(value, mode), std::move(parts));
    }

    inline expr
    not_like(std::string_view value, identifier_parts parts, like_mode mode)
    {
        return not_like(detail::like_pattern(value, mode), std::move(parts));
    }

    inline expr
    like(std::string_view value, expr target, like_mode mode)
    {
        return like(std::move(target), val(detail::like_pattern(value, mode)));
    }

    inline expr
    not_like(std::string_view value, expr target, like_mode mode)
    {
        return not_like(std::move(target), val(detail::like_pattern(value, mode)));
    }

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
