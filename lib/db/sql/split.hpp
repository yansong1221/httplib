#pragma once
/// \file
/// \brief 语句级拆分：按分号切多语句，跳过引号串与注释内的分号。
/// \details
/// 与占位符扫描共用 lexer 的同一套词法规则（scan_sql），不会各自漂移；
/// 之所以与占位符重写分开放，是因为调用方（session 的多语句校验）只需要切分，
/// 不该被迫连带包含整条渲染链路。

#include "db/dialect/backend.hpp"
#include "db/dialect/lexer.hpp"
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::db::detail
{
    /// 按语句级分号拆分 SQL（跳过字符串/引号/注释内的分号，跳过空语句）。
    /// 供 execute_rendered 检测参数化多语句（含绑定参数的语句不允许多语句）。
    /// 与占位符扫描共用 scan_sql：同一套词法规则，不会各自漂移。
    inline std::vector<std::string>
    split_statements(std::string_view sql, sql_lex_rules const& rules)
    {
        std::vector<std::string> out;
        std::string current;
        bool has_code = false; ///< 当前段里是否有注释/空白之外的内容

        auto finish = [&]()
        {
            size_t begin = 0;
            size_t end = current.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(current[begin])))
            {
                ++begin;
            }
            while (end > begin && std::isspace(static_cast<unsigned char>(current[end - 1])))
            {
                --end;
            }
            // 只有注释的段不是语句（如末尾 `; -- done`），否则会被误判为多语句。
            if (has_code && end > begin)
            {
                out.emplace_back(current.substr(begin, end - begin));
            }
            current.clear();
            has_code = false;
        };

        scan_sql(sql,
                 rules,
                 [&](sql_token const& token)
                 {
                     if (token.kind != sql_token_kind::text)
                     {
                         current.append(token.text);
                         // 引号串 / 占位符算内容，注释不算。
                         if (token.kind != sql_token_kind::line_comment && token.kind != sql_token_kind::block_comment)
                         {
                             has_code = true;
                         }
                         return;
                     }
                     for (char c : token.text)
                     {
                         if (c == ';')
                         {
                             finish();
                             continue;
                         }
                         current.push_back(c);
                         has_code = has_code || !std::isspace(static_cast<unsigned char>(c));
                     }
                 });
        finish();
        return out;
    }

    inline std::vector<std::string>
    split_statements(std::string_view sql, backend const& b)
    {
        return split_statements(sql, b.lex_rules());
    }

    inline std::vector<std::string>
    split_statements(std::string_view sql)
    {
        return split_statements(sql, sql_lex_rules {});
    }
} // namespace httplib::db::detail
