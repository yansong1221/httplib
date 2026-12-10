#include "httplib/db/sql/dsl.hpp"
#include <atomic>
#include <cctype>
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    namespace
    {
        fragment
        combine(std::initializer_list<fragment> parts, std::string_view sep)
        {
            fragment out;
            std::vector<fragment const*> items;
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

    fragment
    operator&&(fragment lhs, fragment const& rhs)
    {
        return sql::and_({ lhs, rhs });
    }

    fragment
    operator||(fragment lhs, fragment const& rhs)
    {
        return sql::or_({ lhs, rhs });
    }

    namespace sql
    {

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

        fragment
        and_(std::initializer_list<fragment> parts)
        {
            return combine(parts, " AND ");
        }

        fragment
        or_(std::initializer_list<fragment> parts)
        {
            return combine(parts, " OR ");
        }

        fragment
        is_null(identifier_parts parts)
        {
            fragment q;
            auto const ident = unique_ident();
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            q += " IS NULL";
            return q;
        }

        fragment
        is_not_null(identifier_parts parts)
        {
            fragment q;
            auto const ident = unique_ident();
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            q += " IS NOT NULL";
            return q;
        }

        fragment
        like(std::string_view pattern, identifier_parts parts, char escape)
        {
            // escape 会被拼进 ESCAPE 'x' 字面量：可见 ASCII 之外（含控制字符、非 ASCII）
            // 以及会截断/转义字面量的 ' 和 \ 一律拒绝。
            if (escape <= ' ' || escape >= '\x7f' || escape == '\'' || escape == '\\')
            {
                throw std::invalid_argument("db::sql::like: invalid escape character");
            }
            fragment q;
            auto const ident = unique_ident();
            auto const param = unique_param();
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            q += " LIKE ";
            q += param.text;
            q += " ESCAPE '";
            q += std::string_view(&escape, 1);
            q += "'";
            q.bind(param.name, to_param(pattern));
            return q;
        }

        std::string
        escape_like(std::string_view value, char escape)
        {
            std::string out;
            out.reserve(value.size() * 2);
            for (auto const ch : value)
            {
                if (ch == escape || ch == '%' || ch == '_')
                {
                    out.push_back(escape);
                }
                out.push_back(ch);
            }
            return out;
        }

        fragment
        order_clause(identifier_parts parts, bool desc)
        {
            fragment q;
            auto const ident = unique_ident("ord");
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            if (desc)
            {
                q += " DESC";
            }
            return q;
        }

        fragment
        order_by(order_keys keys)
        {
            if (keys.empty())
            {
                return {};
            }
            std::vector<fragment> columns;
            columns.reserve(keys.size());
            for (auto& key : keys)
            {
                columns.push_back(order_clause(std::move(key.parts), key.desc));
            }
            return fragment { " ORDER BY " } + join(", ", columns);
        }

        order_keys::order_keys() = default;

        order_keys::order_keys(std::initializer_list<order_key> keys)
        {
            keys_.reserve(keys.size());
            for (auto const& key : keys)
            {
                keys_.push_back(key);
            }
        }

        order_keys&
        order_keys::add(identifier_parts parts, bool desc)
        {
            keys_.push_back({ std::move(parts), desc });
            return *this;
        }

        std::vector<order_keys::order_key>::const_iterator
        order_keys::begin() const noexcept
        {
            return keys_.begin();
        }

        std::vector<order_keys::order_key>::const_iterator
        order_keys::end() const noexcept
        {
            return keys_.end();
        }

        std::size_t
        order_keys::size() const noexcept
        {
            return keys_.size();
        }

        bool
        order_keys::empty() const noexcept
        {
            return keys_.empty();
        }

    } // namespace sql

} // namespace httplib::db
