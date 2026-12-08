#pragma once

// MySQL 词法规则：纯函数，不依赖 Boost.MySQL，也不随 HTTPLIB_ENABLED_DATABASE_MYSQL 门控，
// 便于 mysql_backend 与不需要真实连接的词法测试共用同一份规则。

#include "bind_utils.hpp"
#include "sql_placeholders.hpp"
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

namespace httplib::db::detail
{

    /// MySQL：`#` 永远是行注释；`--` 后面必须是空白或控制字符，否则是减号。
    inline bool
    mysql_is_line_comment(std::string_view sql, size_t i) noexcept
    {
        if (i < sql.size() && sql[i] == '#')
        {
            return true;
        }
        if (i + 1 >= sql.size() || sql[i] != '-' || sql[i + 1] != '-')
        {
            return false;
        }
        // `--` 位于文本末尾时没有后续空白/控制字符，按减号处理。
        if (i + 2 >= sql.size())
        {
            return false;
        }
        auto const c = static_cast<unsigned char>(sql[i + 2]);
        return c < 0x20 || c == 0x7f || std::isspace(c) != 0;
    }

    /// MySQL 行注释在 `\n` 或 `\r` 处结束；CR-only 文本也要正确恢复解析。
    inline size_t
    mysql_skip_line_comment(std::string_view sql, size_t i) noexcept
    {
        while (i < sql.size() && sql[i] != '\n' && sql[i] != '\r')
        {
            ++i;
        }
        return i;
    }

    inline bool
    mysql_is_quoted(std::string_view sql, size_t i) noexcept
    {
        char const c = sql[i];
        return c == '\'' || c == '"' || c == '`';
    }

    /// MySQL 单/双引号字符串支持反斜杠转义；反引号标识符只支持双写反引号转义。
    /// 返回闭合符之后的位置；未闭合返回 size()。
    inline size_t
    mysql_skip_quoted(std::string_view sql, size_t i) noexcept
    {
        char const quote = sql[i];
        bool const backslash_escapes = quote == '\'' || quote == '"';
        while (++i < sql.size())
        {
            if (sql[i] == quote)
            {
                if (i + 1 < sql.size() && sql[i + 1] == quote)
                {
                    ++i;
                    continue;
                }
                return i + 1;
            }
            if (backslash_escapes && sql[i] == '\\' && i + 1 < sql.size())
            {
                ++i;
            }
        }
        return sql.size();
    }

    inline std::string
    quote_mysql_identifier(std::string_view id)
    {
        validate_identifier(id);
        std::string out;
        out.reserve(id.size() + 2);
        out.push_back('`');
        for (char c : id)
        {
            if (c == '`')
            {
                out.push_back('`');
            }
            out.push_back(c);
        }
        out.push_back('`');
        return out;
    }

    inline sql_lex_rules
    mysql_lex_rules() noexcept
    {
        return { mysql_is_line_comment, mysql_skip_line_comment, mysql_is_quoted, mysql_skip_quoted, "/*", "*/" };
    }

} // namespace httplib::db::detail
