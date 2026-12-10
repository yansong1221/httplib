#pragma once

#include "db/dialect/param_args.hpp"
#include <cctype>
#include <cstddef>
#include <functional>
#include <string_view>

namespace httplib::db::detail
{

    /// 标准 SQL：`--` 直到换行（无需后跟空白），引号内 `''` 表示转义，反斜杠无特殊含义。
    inline bool
    standard_is_line_comment(std::string_view sql, size_t i) noexcept
    {
        return i + 1 < sql.size() && sql[i] == '-' && sql[i + 1] == '-';
    }

    inline size_t
    standard_skip_line_comment(std::string_view sql, size_t i) noexcept
    {
        while (i < sql.size() && sql[i] != '\n')
        {
            ++i;
        }
        return i;
    }

    /// 哪些字符开启引号串 / 引号标识符。具体集合由后端规则决定。
    inline bool
    standard_is_quoted(std::string_view sql, size_t i) noexcept
    {
        char const c = sql[i];
        return c == '\'' || c == '"' || c == '`';
    }

    /// 返回闭合引号之后的位置；未闭合返回 size()。
    inline size_t
    standard_skip_quoted(std::string_view sql, size_t i) noexcept
    {
        char const quote = sql[i];
        while (++i < sql.size())
        {
            if (sql[i] != quote)
            {
                continue;
            }
            if (i + 1 < sql.size() && sql[i + 1] == quote)
            {
                ++i;
                continue;
            }
            return i + 1;
        }
        return sql.size();
    }

    /**
     * \brief 一次渲染期间使用的 SQL 词法规则快照。
     * \details 由 backend 通过 \c lex_rules() 提供；scanner 只认规则，不认具体数据库。
     *          回调用 \c std::function，后端可传普通函数，也可传带捕获的 lambda（有状态规则）。
     *          默认值是标准 SQL 规则。
     */
    struct sql_lex_rules
    {
        using is_line_comment_fn = std::function<bool(std::string_view, size_t)>;
        using skip_line_comment_fn = std::function<size_t(std::string_view, size_t)>;
        using is_quoted_fn = std::function<bool(std::string_view, size_t)>;
        using skip_quoted_fn = std::function<size_t(std::string_view, size_t)>; // 返回闭合符之后

        is_line_comment_fn is_line_comment = standard_is_line_comment;
        skip_line_comment_fn skip_line_comment = standard_skip_line_comment;
        is_quoted_fn is_quoted = standard_is_quoted;
        skip_quoted_fn skip_quoted = standard_skip_quoted;
        std::string_view block_comment_begin = "/*";
        std::string_view block_comment_end = "*/";
    };

    inline size_t
    skip_quoted(std::string_view sql, size_t i, sql_lex_rules const& rules)
    {
        return rules.skip_quoted(sql, i);
    }

    inline size_t
    skip_line_comment(std::string_view sql, size_t i, sql_lex_rules const& rules)
    {
        return rules.skip_line_comment(sql, i);
    }

    inline size_t
    skip_block_comment(std::string_view sql, size_t i, sql_lex_rules const& rules)
    {
        i += rules.block_comment_begin.size();
        size_t pos = sql.find(rules.block_comment_end, i);
        return pos == std::string_view::npos ? sql.size() : pos;
    }

    inline bool
    is_line_comment(std::string_view sql, size_t i, sql_lex_rules const& rules)
    {
        return rules.is_line_comment(sql, i);
    }

    inline bool
    is_block_comment(std::string_view sql, size_t i, sql_lex_rules const& rules)
    {
        return !rules.block_comment_begin.empty() && sql.substr(i).starts_with(rules.block_comment_begin);
    }

    enum class sql_token_kind
    {
        text,
        quoted,
        line_comment,
        block_comment,
        placeholder,                 ///< `:name` 值占位，text 含前导 ':'
        named_identifier_placeholder ///< `{name}` 命名标识符占位
    };

    struct sql_token
    {
        sql_token_kind kind;
        std::string_view text; ///< 占位 text 含其标记（`:` / `{}`）
    };

    /**
     * \brief 唯一的 SQL 词法扫描器：按 token 顺序回调，占位符扫描与分句都基于它。
     * \details 引号串 / 行注释 / 块注释各自成为独立 token（文本原样保留），
     *          因此分句时不会把它们内部的分号误当语句分隔。
     */
    template <typename OnToken>
    void
    scan_sql(std::string_view sql, sql_lex_rules const& rules, OnToken&& on_token)
    {
        size_t const n = sql.size();
        size_t run = 0;
        auto flush = [&](size_t end)
        {
            if (run < end)
            {
                on_token(sql_token { sql_token_kind::text, sql.substr(run, end - run) });
            }
        };
        auto emit = [&](sql_token_kind kind, size_t begin, size_t end)
        {
            flush(begin);
            on_token(sql_token { kind, sql.substr(begin, end - begin) });
            run = end;
        };

        for (size_t i = 0; i < n; ++i)
        {
            char const c = sql[i];
            if (rules.is_quoted(sql, i))
            {
                size_t const end = skip_quoted(sql, i, rules);
                emit(sql_token_kind::quoted, i, end);
                i = run - 1;
                continue;
            }
            if (is_line_comment(sql, i, rules))
            {
                size_t const stop = skip_line_comment(sql, i, rules);
                emit(sql_token_kind::line_comment, i, stop < n ? stop + 1 : n);
                i = run - 1;
                continue;
            }
            if (is_block_comment(sql, i, rules))
            {
                size_t const close = skip_block_comment(sql, i, rules);
                size_t const end = close < n ? close + rules.block_comment_end.size() : n;
                emit(sql_token_kind::block_comment, i, end);
                i = run - 1;
                continue;
            }
            if (c == '{')
            {
                // `{name}` 标识符占位：由 bind_ident(name, parts) 按名字消费，或 bind_ident(parts) 按出现顺序消费。
                // 只认标识符形态的内容；带空格/引号的花括号原样当文本，ODBC 的 `{fn NOW()}`、
                // `{call p(?)}`、`{d '2024-01-01'}` 等转义序列因此仍原样交给驱动。
                size_t const close = sql.find('}', i + 1);
                if (close != std::string_view::npos && is_identifier_text(sql.substr(i + 1, close - i - 1)))
                {
                    emit(sql_token_kind::named_identifier_placeholder, i, close + 1);
                    i = run - 1;
                    continue;
                }
            }
            if (c == ':')
            {
                // `::` 是类型 / 静态方法限定符（如 SQL Server 的 `geography::Point`），
                // 两个冒号都不是占位符前缀。
                if (i + 1 < n && sql[i + 1] == ':')
                {
                    ++i;
                    continue;
                }
                size_t start = i + 1;
                while (start < n && (std::isalnum(static_cast<unsigned char>(sql[start])) != 0 || sql[start] == '_'))
                {
                    ++start;
                }
                if (start > i + 1)
                {
                    emit(sql_token_kind::placeholder, i, start);
                    i = run - 1;
                }
            }
        }
        flush(n);
    }

    /// 三回调版本：文本 / `:name` 值 / `{name}` 命名标识符。
    template <typename OnText, typename OnPlaceholder, typename OnIdentifier>
    void
    scan_placeholders(std::string_view sql,
                      sql_lex_rules const& rules,
                      OnText&& on_text,
                      OnPlaceholder&& on_placeholder,
                      OnIdentifier&& on_identifier)
    {
        scan_sql(sql,
                 rules,
                 [&](sql_token const& token)
                 {
                     if (token.kind == sql_token_kind::placeholder)
                     {
                         on_placeholder(token.text.substr(1));
                     }
                     else if (token.kind == sql_token_kind::named_identifier_placeholder)
                     {
                         on_identifier(token.text);
                     }
                     else
                     {
                         on_text(token.text);
                     }
                 });
    }

} // namespace httplib::db::detail
