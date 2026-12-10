#pragma once

#include "db/dialect/backend.hpp"
#include "db/dialect/param_args.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/util/string_hash.hpp"
#include "db/dialect/lexer.hpp"
#include <cctype>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db::detail
{

    /// 单引号包裹并转义（错误消息里的人类可读文本）。
    inline std::string
    quote_string(std::string_view sv)
    {
        std::string out;
        out.reserve(sv.size() + 2);
        out += '\'';
        for (char c : sv)
        {
            if (c == '\'' || c == '\\')
            {
                out += c;
                out += c;
            }
            else
            {
                out += c;
            }
        }
        out += '\'';
        return out;
    }

    /// 渲染单个参数为可读文本（错误消息用）。
    inline std::string
    format_param(param const& v)
    {
        return std::visit(
            [](auto const& x) -> std::string
            {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T, std::monostate>)
                {
                    return "NULL";
                }
                else if constexpr (std::is_same_v<T, int64_t>)
                {
                    return std::to_string(x);
                }
                else if constexpr (std::is_same_v<T, uint64_t>)
                {
                    return std::to_string(x);
                }
                else if constexpr (std::is_same_v<T, double>)
                {
                    return std::to_string(x);
                }
                else if constexpr (std::is_same_v<T, text>)
                {
                    return quote_string(x.data());
                }
                else if constexpr (std::is_same_v<T, blob>)
                {
                    static char const* digits = "0123456789ABCDEF";
                    std::string out;
                    out.reserve(x.size() * 2 + 3);
                    out += "X'";
                    for (std::byte b : x.data())
                    {
                        auto u = static_cast<unsigned char>(b);
                        out += digits[(u >> 4) & 0xF];
                        out += digits[u & 0xF];
                    }
                    out += '\'';
                    return out;
                }
                else if constexpr (std::is_same_v<T, date>)
                {
                    return quote_string(x.to_string());
                }
                else if constexpr (std::is_same_v<T, datetime>)
                {
                    return quote_string(x.to_string());
                }
                else if constexpr (std::is_same_v<T, time>)
                {
                    return quote_string(x.to_string());
                }
                else if constexpr (std::is_same_v<T, timestamp>)
                {
                    return quote_string(datetime::from_utc_time_point(x).to_string());
                }
                else
                {
                    static_assert(false, "db: unhandled field type in format_param");
                    return {};
                }
            },
            v);
    }

    /**
     * \brief 增强后端抛出的 db_exception：附加原始 SQL 与参数渲染。
     * \details 后端拿到的是重写后的 `?` SQL，这里补回原始 `:name` 形式与 `name=value` 参数，
     *          便于定位问题；保留原 error_code。SQL 与每个参数都只保留短预览。
     */
    inline db_exception
    enrich_error(db_exception const& ex,
                 std::string_view original_sql,
                 std::vector<std::string> const& names,
                 std::vector<param> const& params)
    {
        std::string what = ex.what();
        what += " (original: " + preview_text(original_sql) + ") params: [";
        for (size_t i = 0; i < params.size(); ++i)
        {
            if (i > 0)
            {
                what += ", ";
            }
            if (i < names.size() && !names[i].empty())
            {
                what += names[i];
                what += "=";
            }
            what += preview_text(format_param(params[i]));
        }
        what += "]";
        return db_exception(ex.code(), what);
    }

    /// 绑定索引：命名表（同名后者生效）与位置序列。
    struct param_arg_index
    {
        util::string_map<param const*> named;
        std::vector<param const*> pos;
    };

    /// 把绑定列表分类为命名表与位置序列。
    /// 命名表只服务于 SQL 里实际出现的 `:name`；SQL 没引用到的命名参数会留在表里不被使用，
    /// 这不是错误（与 sqlite3 / psycopg2 一致，方便多条语句共用一份参数字典）。
    inline param_arg_index
    build_param_arg_index(std::vector<param_arg> const& param_args)
    {
        param_arg_index idx;
        for (auto const& b : param_args)
        {
            if (b.name.empty())
            {
                idx.pos.push_back(&b.value);
            }
            else
            {
                // 重复绑定同名参数：与 prepared_statement 一致，后者生效。
                idx.named[b.name] = &b.value;
            }
        }
        return idx;
    }

    /// 解析 `:name` 绑定：有命名绑定则查表，否则按位置顺序消费。
    inline param const*
    resolve_param(std::string_view name,
                  util::string_map<param const*> const& named,
                  std::vector<param const*> const& pos,
                  size_t& pos_idx)
    {
        if (!named.empty())
        {
            auto it = named.find(name);
            if (it == named.end())
            {
                throw_unbound_parameter(name);
            }
            return it->second;
        }
        if (pos.empty())
        {
            // 没有位置绑定但 SQL 存在占位符 → 未绑定（与命名未绑定语义一致）。
            throw_unbound_parameter(name);
        }
        if (pos_idx >= pos.size())
        {
            // 位置参数少于占位符。
            throw_too_few_parameters();
        }
        return pos[pos_idx++];
    }

    /// 输出单个占位符并收集参数。
    inline void
    emit_placeholder(std::string& out,
                     std::vector<param>& params,
                     size_t& ph,
                     backend const& b,
                     param const* value,
                     std::string_view label)
    {
        out += b.placeholder(ph++, label);
        params.push_back(*value);
    }

    /// 把一组标识符段各自按方言引用后用 `.` 连接：`{"users","name"}` → `"users"."name"`。
    inline std::string
    quote_identifier_parts(identifier_parts const& parts, backend const& b)
    {
        std::string out;
        for (auto const& part : parts)
        {
            if (!out.empty())
            {
                out.push_back('.');
            }
            out += b.quote_identifier(part);
        }
        return out;
    }

    /// 渲染结果：重写后的 `?` SQL 与按占位符顺序排列的参数。
    struct rendered_query
    {
        std::string sql;
        std::vector<param> params;
        std::vector<std::string> names; ///< 与 params 对齐的占位符名字
    };

    /**
     * \brief 把 SQL 中的 `:name` 值占位符重写为后端占位符，内联 `{name}` 标识符占位符。
     * \details 占位符文本由后端 \ref backend::placeholder(index, name) 提供，渲染层只维护编号（0 起递增）。
     *          命名值绑定按名字查表；位置值绑定按出现顺序消费。
     * \n
     * 标识符同样支持命名/位置两种形式：命名式按 `{name}` 的名字查表，位置式按出现顺序消费；
     * 两种形式不能混用。标识符由多个段组成（如 `users` + `name`），各段经后端
     * \ref backend::quote_identifier 引用后用 `.` 连接，直接内联到 SQL，不进入 params。
     */
    inline rendered_query
    render_query(std::string_view sql,
                 std::vector<param_arg> const& param_args,
                 backend const& b,
                 std::span<identifier_arg const> identifiers = {})
    {
        param_arg_index idx = build_param_arg_index(param_args);
        if (!idx.named.empty() && !idx.pos.empty())
        {
            throw_mixed_parameters();
        }

        // 拆分位置式 / 命名式标识符，并用公共 helper 检查两者不混用。
        ensure_idents_not_mixed(identifiers);
        bool const idents_positional = has_positional_ident(identifiers);
        std::vector<identifier_parts const*> pos_idents;
        util::string_map<identifier_parts const*> named_idents;
        for (auto const& arg : identifiers)
        {
            if (arg.name.empty())
            {
                pos_idents.push_back(&arg.parts);
            }
            else
            {
                named_idents[arg.name] = &arg.parts;
            }
        }

        std::string out;
        out.reserve(sql.size() + 16);
        std::vector<param> params;
        size_t ph = 0; ///< 下一个占位符编号（0 起）
        size_t pos_idx = 0;
        size_t ident_idx = 0;
        std::vector<std::string> names;
        scan_placeholders(
            sql,
            b.lex_rules(),
            [&](std::string_view text) { out.append(text); },
            [&](std::string_view name)
            {
                param const* p = resolve_param(name, idx.named, idx.pos, pos_idx);
                emit_placeholder(out, params, ph, b, p, name);
                names.emplace_back(name);
            },
            [&](std::string_view token)
            {
                if (!idents_positional)
                {
                    // 命名式（或完全没绑定）：按名字查表，查不到即 unbound_identifier。
                    std::string_view const name = token.substr(1, token.size() - 2);
                    auto const it = named_idents.find(name);
                    if (it == named_idents.end())
                    {
                        throw_unbound_identifier(name);
                    }
                    out += quote_identifier_parts(*it->second, b);
                }
                else
                {
                    // 全位置式：按 `{name}` 出现顺序消费。
                    if (ident_idx >= pos_idents.size())
                    {
                        throw_too_few_identifiers();
                    }
                    out += quote_identifier_parts(*pos_idents[ident_idx++], b);
                }
            });
        if (idents_positional && ident_idx != pos_idents.size())
        {
            throw_too_many_identifiers();
        }
        if (idx.named.empty() && pos_idx != idx.pos.size())
        {
            // 位置参数多于占位符：与后端 prepare 的 arity 检查一致，视为数据库层错误。
            throw_too_many_parameters();
        }
        return { std::move(out), std::move(params), std::move(names) };
    }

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
