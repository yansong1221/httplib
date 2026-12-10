#include "httplib/db/sql_conditions.hpp"
#include <atomic>
#include <cctype>
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    namespace
    {
        sql_fragment
        combine(std::initializer_list<sql_fragment> parts, std::string_view sep)
        {
            sql_fragment out;
            std::vector<sql_fragment const*> items;
            for (auto const& part : parts)
            {
                if (!part.empty())
                {
                    items.push_back(&part);
                }
            }
            if (items.empty())
            {
                return out;
            }
            if (items.size() == 1)
            {
                return *items.front();
            }

            out += "(";
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    out += sep;
                }
                out += *items[i];
            }
            out += ")";
            return out;
        }
    } // namespace

    std::string
    unique_bind_name(std::string_view hint)
    {
        static std::atomic<std::uint64_t> counter { 0 };

        std::string name;
        name.reserve(hint.size() + 12);
        for (auto const ch : hint)
        {
            auto const uc = static_cast<unsigned char>(ch);
            if (std::isalnum(uc) != 0 || ch == '_')
            {
                name.push_back(ch);
            }
        }
        if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) != 0)
        {
            name.insert(name.begin(), '_');
        }
        name.push_back('_');
        name += std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
        return name;
    }

    bind_token
    unique_ident(std::string_view hint)
    {
        auto name = unique_bind_name(hint.empty() ? std::string_view("col") : hint);
        return { name, "{" + name + "}" };
    }

    bind_token
    unique_param(std::string_view hint)
    {
        auto name = unique_bind_name(hint.empty() ? std::string_view("v") : hint);
        return { name, ":" + name };
    }

    namespace detail
    {
        std::string_view
        cmp_op_text(cmp_op op)
        {
            switch (op)
            {
                case cmp_op::eq: return "=";
                case cmp_op::ne: return "<>";
                case cmp_op::lt: return "<";
                case cmp_op::le: return "<=";
                case cmp_op::gt: return ">";
                case cmp_op::ge: return ">=";
            }
            throw std::invalid_argument("db: unknown comparison operator");
        }
    } // namespace detail

    sql_fragment
    and_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " AND ");
    }

    sql_fragment
    or_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " OR ");
    }

    sql_fragment
    is_null(identifier_parts parts)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        q.bind_ident(ident.name, std::move(parts));
        q += ident.text;
        q += " IS NULL";
        return q;
    }

    sql_fragment
    is_not_null(identifier_parts parts)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        q.bind_ident(ident.name, std::move(parts));
        q += ident.text;
        q += " IS NOT NULL";
        return q;
    }

    sql_fragment
    like(std::string_view pattern, identifier_parts parts, char escape)
    {
        // escape 会被拼进 ESCAPE 'x' 字面量：可见 ASCII 之外（含控制字符、非 ASCII）
        // 以及会截断/转义字面量的 ' 和 \ 一律拒绝。
        if (escape <= ' ' || escape >= '\x7f' || escape == '\'' || escape == '\\')
        {
            throw std::invalid_argument("db::like: invalid escape character");
        }
        sql_fragment q;
        auto const ident = unique_ident();
        auto const param = unique_param();
        q.bind_ident(ident.name, std::move(parts));
        q += ident.text;
        q += " LIKE ";
        q += param.text;
        q += " ESCAPE '";
        q += std::string_view(&escape, 1);
        q += "'";
        q.bind(param.name, detail::to_param(pattern));
        return q;
    }

    sql_fragment
    order_clause(identifier_parts parts, bool desc)
    {
        sql_fragment q;
        auto const ident = unique_ident("ord");
        q.bind_ident(ident.name, std::move(parts));
        q += ident.text;
        if (desc)
        {
            q += " DESC";
        }
        return q;
    }

    sql_fragment
    order_by(order_keys keys)
    {
        if (keys.empty())
        {
            return {};
        }
        std::vector<sql_fragment> columns;
        columns.reserve(keys.size());
        for (auto& key : keys)
        {
            columns.push_back(order_clause(std::move(key.parts), key.desc));
        }
        return sql_fragment { " ORDER BY " } + join(", ", columns);
    }

} // namespace httplib::db
