#include "httplib/db/sql/builder/insert.hpp"
#include "db/sql/builder/common.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    struct insert_builder::impl
    {
        insert_parts parts;
        std::optional<with_parts> with;
    };

    insert_builder::insert_builder(identifier_parts table) : impl_(std::make_unique<impl>())
    {
        get_impl(*this)->parts.table = detail::make_table_source(std::move(table), {});
    }

    insert_builder::insert_builder(insert_builder const& other)
        : impl_(other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr)
    {
    }

    insert_builder::insert_builder(insert_builder&&) noexcept = default;

    insert_builder&
    insert_builder::operator=(insert_builder const& other)
    {
        if (this != &other)
        {
            impl_ = other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr;
        }
        return *this;
    }

    insert_builder& insert_builder::operator=(insert_builder&&) noexcept = default;

    insert_builder::~insert_builder() = default;

    std::unique_ptr<insert_builder::impl>&
    get_impl(insert_builder& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from insert_builder");
        }
        return self.impl_;
    }

    std::unique_ptr<insert_builder::impl> const&
    get_impl(insert_builder const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from insert_builder");
        }
        return self.impl_;
    }

    insert_builder&
    insert_builder::columns(std::span<identifier_parts const> cols)
    {
        get_impl(*this)->parts.columns.assign(cols.begin(), cols.end());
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
        get_impl(*this)->parts.raw_values.push_back(std::move(values));
        return *this;
    }

    insert_builder&
    insert_builder::values(insert_values v)
    {
        get_impl(*this)->parts.values = std::move(v);
        return *this;
    }

    insert_builder&
    insert_builder::from_select(statement query)
    {
        get_impl(*this)->parts.select_source = std::make_shared<statement const>(std::move(query));
        return *this;
    }

    insert_builder&
    insert_builder::tail(fragment extra)
    {
        get_impl(*this)->parts.raw_tail.push_back(std::move(extra));
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(std::span<identifier_parts const> columns)
    {
        upsert_parts intent;
        intent.update.assign(columns.begin(), columns.end());
        get_impl(*this)->parts.upsert = std::move(intent);
        return *this;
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
        get_impl(*this)->parts.upsert = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(std::initializer_list<identifier_parts> target,
                                       std::initializer_list<identifier_parts> update)
    {
        return on_conflict_update(std::span<identifier_parts const>(target.begin(), target.size()),
                                  std::span<identifier_parts const>(update.begin(), update.size()));
    }

    insert_builder&
    insert_builder::on_conflict_set(std::span<sql::expr const> updates)
    {
        if (!get_impl(*this)->parts.upsert)
        {
            get_impl(*this)->parts.upsert.emplace();
        }
        get_impl(*this)->parts.upsert->action = upsert_action::update;
        get_impl(*this)->parts.upsert->updates.assign(updates.begin(), updates.end());
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_set(std::initializer_list<sql::expr> updates)
    {
        return on_conflict_set(std::span<sql::expr const>(updates.begin(), updates.size()));
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing()
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        get_impl(*this)->parts.upsert = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing(std::span<identifier_parts const> target)
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        intent.target.assign(target.begin(), target.end());
        get_impl(*this)->parts.upsert = std::move(intent);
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
        detail::push_returning(get_impl(*this)->parts.returning, columns);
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
        detail::push_cte(get_impl(*this)->with, std::move(cte));
        return *this;
    }

    insert_builder&
    insert_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(get_impl(*this)->with, cte);
        }
        return *this;
    }

    insert_builder&
    insert_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(get_impl(*this)->with, std::move(cte), true);
        return *this;
    }

    statement
    insert_builder::build() const
    {
        if (get_impl(*this)->parts.table.name.empty())
        {
            throw std::invalid_argument("db: insert requires a table");
        }
        bool const has_raw = !get_impl(*this)->parts.raw_values.empty();
        auto const& stored_values = get_impl(*this)->parts.values;
        bool const has_structured = stored_values && !get_impl(*stored_values)->rows.empty();
        if (!has_raw && !has_structured && !get_impl(*this)->parts.select_source)
        {
            throw std::invalid_argument("db: insert requires VALUES or a SELECT source");
        }
        if ((has_raw || has_structured) && get_impl(*this)->parts.select_source)
        {
            throw std::invalid_argument("db: insert cannot combine VALUES with a SELECT source");
        }

        // 结构化 VALUES 存在时校验 upsert 的更新列确实属于插入列：错配提前报错，
        // 不必等到后端执行。冲突键不校验（可能是生成的/主键隐含列）。
        if (has_structured && get_impl(*this)->parts.upsert && get_impl(*this)->parts.upsert->action == upsert_action::update
            && get_impl(*this)->parts.upsert->updates.empty() && !get_impl(*this)->parts.columns.empty())
        {
            for (auto const& col : get_impl(*this)->parts.upsert->update)
            {
                if (std::find(get_impl(*this)->parts.columns.begin(), get_impl(*this)->parts.columns.end(), col) == get_impl(*this)->parts.columns.end())
                {
                    throw std::invalid_argument("db: upsert update column is not among the inserted columns");
                }
            }
        }

        // 统一赋值表示：列清单只是便捷写法，规范成 `assign(col, incoming(col))`。
        insert_parts p = get_impl(*this)->parts;
        if (p.upsert && p.upsert->action == upsert_action::update && p.upsert->updates.empty())
        {
            for (auto const& col : p.upsert->update)
            {
                p.upsert->updates.push_back(sql::assign(col, sql::incoming(col)));
            }
        }

        statement::impl out;
        out.parts = std::move(p);
        out.with = get_impl(*this)->with;
        return statement(std::make_shared<statement::impl>(std::move(out)));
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
