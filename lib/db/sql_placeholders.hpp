#pragma once

#include <cctype>
#include <cstddef>
#include <string_view>
#include <vector>

namespace httplib::db::detail
{

    /// SQL 词法约定：注释标记由后端提供。默认按 SQL 标准（`--`、`/* */`）。
    struct sql_lex_style
    {
        /// 行注释前缀（按顺序字面匹配）。标准 SQL 只有 `--`；
        /// 需要“`--` 后必须空白”的后端把各空白变体逐个列出（见 mysql_backend）。
        std::vector<std::string_view> line_comments { "--" };
        std::string_view block_comment_begin = "/*"; ///< 块注释起始标记
        std::string_view block_comment_end = "*/";   ///< 块注释结束标记
    };

    /// 跳过引号串：返回闭合引号的下标；未闭合返回 `sql.size()`。
    inline size_t
    skip_quoted(std::string_view sql, size_t i)
    {
        char quote = sql[i];
        while (++i < sql.size())
        {
            if (sql[i] == quote)
            {
                if (i + 1 < sql.size() && sql[i + 1] == quote)
                {
                    ++i; // '' 转义：跳过成对引号
                    continue;
                }
                return i;
            }
            if (sql[i] == '\\' && i + 1 < sql.size())
            {
                ++i;
            }
        }
        return sql.size();
    }

    /// 跳过行注释至行尾：返回换行符下标；无换行返回 `sql.size()`。
    inline size_t
    skip_line_comment(std::string_view sql, size_t i)
    {
        while (i < sql.size() && sql[i] != '\n')
        {
            ++i;
        }
        return i;
    }

    /// 跳过块注释：返回结束标记的起始下标；未闭合返回 `sql.size()`。
    inline size_t
    skip_block_comment(std::string_view sql, size_t i, sql_lex_style const& style)
    {
        i += style.block_comment_begin.size();
        size_t pos = sql.find(style.block_comment_end, i);
        return pos == std::string_view::npos ? sql.size() : pos;
    }

    /// `sql[i]` 处是否是一段行注释的开头（前缀按字面匹配）。
    inline bool
    is_line_comment(std::string_view sql, size_t i, sql_lex_style const& style)
    {
        for (auto prefix : style.line_comments)
        {
            if (!prefix.empty() && sql.substr(i).starts_with(prefix))
            {
                return true;
            }
        }
        return false;
    }

    /// `sql[i]` 处是否是一段块注释的开头。
    inline bool
    is_block_comment(std::string_view sql, size_t i, sql_lex_style const& style)
    {
        return !style.block_comment_begin.empty() && sql.substr(i).starts_with(style.block_comment_begin);
    }

    /**
     * \brief 扫描 SQL 文本：原样输出的片段交给 `on_text`，`:name` 占位符交给 `on_placeholder`。
     * \details `style` 决定哪些标记算注释。引号串与行注释原样保留（会出现在 `on_text` 的片段里），
     *          块注释原样保留（包括未闭合的尾部）；字符串/引号标识符与注释里的 `:name`
     *          不会被当作占位符。
     *          文本片段按出现顺序、无重叠，直接拼接即为重写后的 SQL。
     */
    template <typename OnText, typename OnPlaceholder>
    void
    scan_placeholders(std::string_view sql,
                      sql_lex_style const& style,
                      OnText&& on_text,
                      OnPlaceholder&& on_placeholder)
    {
        size_t run = 0; ///< 本段尚未输出的文本起点
        for (size_t i = 0; i < sql.size(); ++i)
        {
            char c = sql[i];
            if (c == '\'' || c == '"' || c == '`')
            {
                i = skip_quoted(sql, i);
                continue;
            }
            if (is_line_comment(sql, i, style))
            {
                i = skip_line_comment(sql, i);
                continue;
            }
            if (is_block_comment(sql, i, style))
            {
                on_text(sql.substr(run, i - run));
                size_t close = skip_block_comment(sql, i, style);
                if (close >= sql.size())
                {
                    // 未闭合：把 `/*` 及剩余文本原样交回，让后端报语法错。
                    // 不能在这里截断 SQL —— 那会把畸形输入悄悄改成另一条合法语句。
                    on_text(sql.substr(i));
                    return;
                }
                size_t const end = close + style.block_comment_end.size();
                // 注释原样保留：MySQL 的可执行注释 `/*! ... */` 与优化器提示 `/*+ ... */`
                // 都有语义，不能像普通空白一样丢掉。
                on_text(sql.substr(i, end - i));
                run = end;
                i = end - 1;
                continue;
            }
            if (c == ':')
            {
                size_t start = i + 1;
                while (start < sql.size()
                       && (std::isalnum(static_cast<unsigned char>(sql[start])) || sql[start] == '_'))
                {
                    ++start;
                }
                if (start > i + 1)
                {
                    on_text(sql.substr(run, i - run));
                    on_placeholder(sql.substr(i + 1, start - i - 1));
                    i = start - 1;
                    run = start;
                    continue;
                }
            }
        }
        on_text(sql.substr(run));
    }

} // namespace httplib::db::detail
