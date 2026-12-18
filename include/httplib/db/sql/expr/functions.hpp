#pragma once

/// \file
/// \brief 表达式常用函数：聚合、字符串 / 空值 / 类型转换与时间函数。

#include "httplib/db/sql/expr/core.hpp"
#include "httplib/export.hpp"
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace httplib::db::sql
{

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

} // namespace httplib::db::sql
