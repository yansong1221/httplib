#pragma once

// ODBC / SQL Server 词法规则：纯函数，不依赖 sql.h，也不随 HTTPLIB_ENABLED_DATABASE_ODBC 门控，
// 便于 odbc_backend 与不需要真实连接的词法测试共用同一份规则。

#include "bind_utils.hpp"
#include "sql_placeholders.hpp"
#include <cstddef>
#include <string>
#include <string_view>

namespace httplib::db::detail
{

    /// ODBC / SQL Server：单双引号字符串，以及 `[identifier]` 括号标识符；不认反引号。
    inline bool
    odbc_is_quoted(std::string_view sql, size_t i) noexcept
    {
        char const c = sql[i];
        return c == '\'' || c == '"' || c == '[';
    }

    /// 返回闭合符之后的位置；未闭合返回 size()。括号内用双写闭合符转义（`[a]]b]`）。
    inline size_t
    odbc_skip_quoted(std::string_view sql, size_t i) noexcept
    {
        char const open = sql[i];
        char const close = open == '[' ? ']' : open;
        while (++i < sql.size())
        {
            if (sql[i] != close)
            {
                continue;
            }
            if (i + 1 < sql.size() && sql[i + 1] == close)
            {
                ++i;
                continue;
            }
            return i + 1;
        }
        return sql.size();
    }

    inline std::string
    quote_odbc_identifier(std::string_view id)
    {
        validate_identifier(id);
        std::string out;
        out.reserve(id.size() + 2);
        out.push_back('[');
        for (char c : id)
        {
            if (c == ']')
            {
                out.push_back(']');
            }
            out.push_back(c);
        }
        out.push_back(']');
        return out;
    }

    inline sql_lex_rules
    odbc_lex_rules() noexcept
    {
        return { standard_is_line_comment, standard_skip_line_comment, odbc_is_quoted, odbc_skip_quoted, "/*", "*/" };
    }

} // namespace httplib::db::detail
