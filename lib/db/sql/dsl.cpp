#include "httplib/db/sql/dsl.hpp"
#include "db/sql/statement_parts.hpp"
#include <atomic>
#include <cctype>
#include <utility>

namespace httplib::db
{

    namespace sql
    {

        namespace
        {
            /// 生成进程内唯一的参数名（线程安全），形如 `hint_7`；`{}` / `:` 的命名规则只在这里维护。
            /// 非法字符被剔除，空名或数字开头补 `_` 前缀。只服务于 unique_ident / unique_param。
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
        } // namespace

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

        fragment
        render_columns(std::span<identifier_parts const> columns)
        {
            if (columns.empty())
            {
                return {};
            }
            fragment q { "(" };
            for (std::size_t i = 0; i < columns.size(); ++i)
            {
                if (i > 0)
                {
                    q += ", ";
                }
                auto const ident = unique_ident();
                q.bind_ident(ident.name, columns[i]);
                q += ident.text;
            }
            q += ")";
            return q;
        }

        fragment
        render_values(insert_values const& values, std::span<identifier_parts const> columns)
        {
            auto const& rows = get_impl(values)->rows;
            if (rows.empty())
            {
                return {};
            }

            fragment q;
            if (!columns.empty())
            {
                q += render_columns(columns);
                q += " ";
            }
            q += "VALUES ";

            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                if (row > 0)
                {
                    q += ", ";
                }
                q += "(";
                auto const& cells = rows[row];
                for (std::size_t col = 0; col < cells.size(); ++col)
                {
                    if (col > 0)
                    {
                        q += ", ";
                    }
                    q += cells[col];
                }
                q += ")";
            }
            return q;
        }

        cte_parts
        cte(identifier_parts name, statement query)
        {
            cte_parts out;
            auto& impl = *get_impl(out);
            impl.name = std::move(name);
            impl.query = std::make_shared<statement const>(std::move(query));
            return out;
        }

        cte_parts
        cte(identifier_parts name, std::initializer_list<identifier_parts> columns, statement query)
        {
            cte_parts out;
            auto& impl = *get_impl(out);
            impl.name = std::move(name);
            impl.columns.assign(columns.begin(), columns.end());
            impl.query = std::make_shared<statement const>(std::move(query));
            return out;
        }

    } // namespace sql

} // namespace httplib::db
