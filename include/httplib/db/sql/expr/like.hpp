#pragma once

/// \file
/// \brief LIKE 表达式与模式转义辅助。

#include "httplib/db/sql/expr/core.hpp"
#include "httplib/export.hpp"
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::db::sql
{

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

} // namespace httplib::db::sql
