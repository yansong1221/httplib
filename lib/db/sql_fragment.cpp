#include "httplib/db/sql_fragment.hpp"
#include "bind_utils.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <stdexcept>
#include <string>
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
    sql_fragment::unique_bind_name(std::string_view hint)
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

    sql_fragment::bind_token
    sql_fragment::unique_ident(std::string_view hint)
    {
        auto name = unique_bind_name(hint.empty() ? std::string_view("col") : hint);
        return { name, "{" + name + "}" };
    }

    sql_fragment::bind_token
    sql_fragment::unique_param(std::string_view hint)
    {
        auto name = unique_bind_name(hint.empty() ? std::string_view("v") : hint);
        return { name, ":" + name };
    }

    std::string_view
    sql_fragment::cmp_op_text(cmp_op op)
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

    sql_fragment::sql_fragment(std::string_view text) : text_(text) {}

    sql_fragment&
    sql_fragment::operator+=(std::string_view text)
    {
        text_.append(text);
        return *this;
    }

    sql_fragment&
    sql_fragment::operator+=(sql_fragment const& other)
    {
        if (this == &other)
        {
            // 自合并：先拷一份，避免把同一容器插入自身（迭代器失效）。
            sql_fragment copy = other;
            return *this += copy;
        }
        if (other.text_.empty() && other.binds_.empty() && other.idents_.empty())
        {
            return *this;
        }

        bool const self_named = detail::has_named(binds_);
        bool const self_positional = detail::has_positional(binds_);
        bool const other_named = detail::has_named(other.binds_);
        bool const other_positional = detail::has_positional(other.binds_);

        if ((self_named || other_named) && (self_positional || other_positional))
        {
            detail::throw_mixed_parameters();
        }
        detail::ensure_idents_merge(idents_, other.idents_);
        for (auto const& b : other.binds_)
        {
            if (!b.name.empty() && detail::has_param_arg(binds_, b.name))
            {
                detail::throw_duplicate_parameter(b.name);
            }
        }
        for (auto const& a : other.idents_)
        {
            if (!a.name.empty() && detail::has_identifier(idents_, a.name))
            {
                detail::throw_duplicate_identifier(a.name);
            }
        }

        text_ += other.text_;
        binds_.insert(binds_.end(), other.binds_.begin(), other.binds_.end());
        idents_.insert(idents_.end(), other.idents_.begin(), other.idents_.end());
        return *this;
    }

    bool
    sql_fragment::empty() const noexcept
    {
        return text_.empty() && binds_.empty() && idents_.empty();
    }

    sql_fragment
    sql_fragment::and_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " AND ");
    }

    sql_fragment
    sql_fragment::or_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " OR ");
    }

    sql_fragment
    sql_fragment::is_null(identifier_parts parts)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        q.bind_ident(ident.name, std::move(parts));
        q.text_ = ident.text + " IS NULL";
        return q;
    }

    sql_fragment
    sql_fragment::is_not_null(identifier_parts parts)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        q.bind_ident(ident.name, std::move(parts));
        q.text_ = ident.text + " IS NOT NULL";
        return q;
    }

    sql_fragment
    sql_fragment::like(std::string_view pattern, identifier_parts parts, char escape)
    {
        // escape 会被拼进 ESCAPE 'x' 字面量：可见 ASCII 之外（含控制字符、非 ASCII）
        // 以及会截断/转义字面量的 ' 和 \ 一律拒绝。
        if (escape <= ' ' || escape >= '\x7f' || escape == '\'' || escape == '\\')
        {
            throw std::invalid_argument("sql_fragment::like: invalid escape character");
        }
        sql_fragment q;
        auto const ident = unique_ident();
        auto const param = unique_param();
        q.bind_ident(ident.name, std::move(parts));
        q.text_ = ident.text + " LIKE " + param.text + " ESCAPE '" + escape + "'";
        q.bind(param.name, detail::to_param(pattern));
        return q;
    }

    sql_fragment
    sql_fragment::order_clause(identifier_parts parts, bool desc)
    {
        sql_fragment q;
        auto const ident = unique_ident("ord");
        q.bind_ident(ident.name, std::move(parts));
        q.text_ = ident.text + (desc ? " DESC" : "");
        return q;
    }

    sql_fragment
    sql_fragment::order_by(order_keys keys)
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

    std::string const&
    sql_fragment::text() const
    {
        return text_;
    }

    std::span<detail::param_arg const>
    sql_fragment::binds() const
    {
        return std::span<detail::param_arg const>(binds_);
    }

    std::span<detail::identifier_arg const>
    sql_fragment::identifiers() const
    {
        return std::span<detail::identifier_arg const>(idents_);
    }


} // namespace httplib::db
