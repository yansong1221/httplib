#include "httplib/db/sql/builder.hpp"
#include "db/sql/builder/common.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    insert_builder::insert_builder(identifier_parts table)
    {
        parts_.table = detail::make_table_source(std::move(table), {});
    }

    insert_builder&
    insert_builder::columns(std::span<identifier_parts const> cols)
    {
        parts_.columns.assign(cols.begin(), cols.end());
        return *this;
    }

    insert_builder&
    insert_builder::columns(std::initializer_list<identifier_parts> cols)
    {
        return columns(std::span<identifier_parts const>(cols.begin(), cols.size()));
    }

    insert_builder&
    insert_builder::values(fragment values)
    {
        parts_.raw_values.push_back(std::move(values));
        return *this;
    }

    insert_builder&
    insert_builder::values(insert_values v)
    {
        parts_.values = std::move(v);
        return *this;
    }

    insert_builder&
    insert_builder::from_select(statement query)
    {
        parts_.select_source = std::make_shared<statement const>(std::move(query));
        return *this;
    }

    insert_builder&
    insert_builder::tail(fragment extra)
    {
        parts_.raw_tail.push_back(std::move(extra));
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(upsert_parts intent)
    {
        parts_.upsert = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(std::span<identifier_parts const> columns)
    {
        upsert_parts intent;
        intent.update.assign(columns.begin(), columns.end());
        return on_conflict_update(std::move(intent));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::initializer_list<identifier_parts> columns)
    {
        return on_conflict_update(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::span<identifier_parts const> target,
                                       std::span<identifier_parts const> update)
    {
        upsert_parts intent;
        intent.target.assign(target.begin(), target.end());
        intent.update.assign(update.begin(), update.end());
        return on_conflict_update(std::move(intent));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::initializer_list<identifier_parts> target,
                                       std::initializer_list<identifier_parts> update)
    {
        return on_conflict_update(std::span<identifier_parts const>(target.begin(), target.size()),
                                  std::span<identifier_parts const>(update.begin(), update.size()));
    }

    insert_builder&
    insert_builder::on_conflict_set(std::initializer_list<sql::expr> updates)
    {
        if (!parts_.upsert)
        {
            parts_.upsert.emplace();
        }
        parts_.upsert->action = upsert_action::update;
        parts_.upsert->updates.assign(updates.begin(), updates.end());
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing()
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        parts_.upsert = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing(std::span<identifier_parts const> target)
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        intent.target.assign(target.begin(), target.end());
        parts_.upsert = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing(std::initializer_list<identifier_parts> target)
    {
        return on_conflict_do_nothing(std::span<identifier_parts const>(target.begin(), target.size()));
    }

    insert_builder&
    insert_builder::returning(std::span<identifier_parts const> columns)
    {
        detail::push_returning(parts_.returning, columns);
        return *this;
    }

    insert_builder&
    insert_builder::returning(std::initializer_list<identifier_parts> columns)
    {
        return returning(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    insert_builder&
    insert_builder::with(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte));
        return *this;
    }

    insert_builder&
    insert_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(with_, cte);
        }
        return *this;
    }

    insert_builder&
    insert_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte), true);
        return *this;
    }

    statement
    insert_builder::build() const
    {
        if (parts_.table.name.empty())
        {
            throw std::invalid_argument("db: insert requires a table");
        }
        bool const has_raw = !parts_.raw_values.empty();
        bool const has_structured = parts_.values && !parts_.values->rows.empty();
        if (!has_raw && !has_structured && !parts_.select_source)
        {
            throw std::invalid_argument("db: insert requires VALUES or a SELECT source");
        }
        if ((has_raw || has_structured) && parts_.select_source)
        {
            throw std::invalid_argument("db: insert cannot combine VALUES with a SELECT source");
        }

        // 结构化 VALUES 存在时校验 upsert 的更新列确实属于插入列：错配提前报错，
        // 不必等到后端执行。冲突键不校验（可能是生成的/主键隐含列）。
        if (has_structured && parts_.upsert && parts_.upsert->action == upsert_action::update
            && parts_.upsert->updates.empty() && !parts_.columns.empty())
        {
            for (auto const& col : parts_.upsert->update)
            {
                if (std::find(parts_.columns.begin(), parts_.columns.end(), col) == parts_.columns.end())
                {
                    throw std::invalid_argument("db: upsert update column is not among the inserted columns");
                }
            }
        }

        // 统一赋值表示：列清单只是便捷写法，规范成 `assign(col, incoming(col))`。
        insert_parts p = parts_;
        if (p.upsert && p.upsert->action == upsert_action::update && p.upsert->updates.empty())
        {
            for (auto const& col : p.upsert->update)
            {
                p.upsert->updates.push_back(sql::assign(col, sql::incoming(col)));
            }
        }

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    namespace sql
    {
        insert_builder
        insert_into(identifier_parts table)
        {
            return insert_builder(std::move(table));
        }
    } // namespace sql

} // namespace httplib::db
