#include "httplib/db/sql/builder.hpp"
#include "db/sql/builder/common.hpp"
#include <stdexcept>
#include <string>
#include <utility>

namespace httplib::db
{

    select_builder&
    select_builder::distinct(bool on)
    {
        parts_.distinct = on;
        return *this;
    }

    select_builder&
    select_builder::column(identifier_parts col, std::string_view alias)
    {
        parts_.columns.push_back(select_item { sql::col(std::move(col)), std::string(alias) });
        return *this;
    }

    select_builder&
    select_builder::column(sql::expr e, std::string_view alias)
    {
        parts_.columns.push_back(select_item { std::move(e), std::string(alias) });
        return *this;
    }

    select_builder&
    select_builder::from(identifier_parts table, std::string_view alias)
    {
        parts_.from = detail::make_table_source(std::move(table), alias);
        return *this;
    }

    select_builder&
    select_builder::from(statement query, std::string_view alias)
    {
        parts_.from = detail::make_derived_source(std::move(query), alias);
        return *this;
    }

    select_builder&
    select_builder::from_raw(fragment source, std::string_view alias)
    {
        parts_.from = detail::make_raw_source(std::move(source), alias);
        return *this;
    }

    select_builder&
    select_builder::join(join_type type, identifier_parts table, std::string_view alias, fragment on)
    {
        return join(type, std::move(table), alias, sql::wrap(std::move(on)));
    }

    select_builder&
    select_builder::join(join_type type, identifier_parts table, std::string_view alias, sql::expr on)
    {
        join_parts j;
        j.type = type;
        j.source = detail::make_table_source(std::move(table), alias);
        j.on = std::move(on);
        parts_.joins.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join(join_type type, statement query, std::string_view alias, fragment on)
    {
        return join(type, std::move(query), alias, sql::wrap(std::move(on)));
    }

    select_builder&
    select_builder::join(join_type type, statement query, std::string_view alias, sql::expr on)
    {
        join_parts j;
        j.type = type;
        j.source = detail::make_derived_source(std::move(query), alias);
        j.on = std::move(on);
        parts_.joins.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join_raw(join_type type, fragment source, std::string_view alias, fragment on)
    {
        return join_raw(type, std::move(source), alias, sql::wrap(std::move(on)));
    }

    select_builder&
    select_builder::join_raw(join_type type, fragment source, std::string_view alias, sql::expr on)
    {
        join_parts j;
        j.type = type;
        j.source = detail::make_raw_source(std::move(source), alias);
        j.on = std::move(on);
        parts_.joins.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join_using(join_type type,
                               identifier_parts table,
                               std::string_view alias,
                               std::initializer_list<identifier_parts> columns)
    {
        join_parts j;
        j.type = type;
        j.source = detail::make_table_source(std::move(table), alias);
        j.using_columns.assign(columns.begin(), columns.end());
        parts_.joins.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join_using(join_type type,
                               statement query,
                               std::string_view alias,
                               std::initializer_list<identifier_parts> columns)
    {
        join_parts j;
        j.type = type;
        j.source = detail::make_derived_source(std::move(query), alias);
        j.using_columns.assign(columns.begin(), columns.end());
        parts_.joins.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::where(fragment cond)
    {
        detail::push_where(parts_.where, std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::where(sql::expr cond)
    {
        detail::push_where(parts_.where, std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::where_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            detail::push_where(parts_.where, std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::where_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            detail::push_where(parts_.where, std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::group_by(identifier_parts col)
    {
        parts_.group_by.push_back(sql::col(std::move(col)));
        return *this;
    }

    select_builder&
    select_builder::group_by(sql::expr e)
    {
        parts_.group_by.push_back(std::move(e));
        return *this;
    }

    select_builder&
    select_builder::having(fragment cond)
    {
        if (!cond.empty())
        {
            parts_.having.push_back(sql::wrap(std::move(cond)));
        }
        return *this;
    }

    select_builder&
    select_builder::having(sql::expr cond)
    {
        if (!cond.empty())
        {
            parts_.having.push_back(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::having_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            having(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::having_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            having(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::order_by(sql::order_keys keys)
    {
        detail::push_order(parts_.tail, std::move(keys));
        return *this;
    }

    select_builder&
    select_builder::order_by(identifier_parts col, bool desc)
    {
        detail::push_order(parts_.tail, std::move(col), desc);
        return *this;
    }

    select_builder&
    select_builder::order_by(sql::expr e, bool desc)
    {
        detail::push_order(parts_.tail, std::move(e), desc);
        return *this;
    }

    select_builder&
    select_builder::limit(std::int64_t count)
    {
        detail::set_limit(parts_.tail, count);
        return *this;
    }

    select_builder&
    select_builder::offset(std::int64_t count)
    {
        detail::set_offset(parts_.tail, count);
        return *this;
    }

    select_builder&
    select_builder::where_exists(statement query)
    {
        detail::push_subquery(parts_.where, subquery_kind::exists, false, {}, std::move(query));
        return *this;
    }

    select_builder&
    select_builder::where_not_exists(statement query)
    {
        detail::push_subquery(parts_.where, subquery_kind::exists, true, {}, std::move(query));
        return *this;
    }

    select_builder&
    select_builder::where_in(identifier_parts column, statement query)
    {
        detail::push_subquery(parts_.where, subquery_kind::in, false, std::move(column), std::move(query));
        return *this;
    }

    select_builder&
    select_builder::where_not_in(identifier_parts column, statement query)
    {
        detail::push_subquery(parts_.where, subquery_kind::in, true, std::move(column), std::move(query));
        return *this;
    }

    select_builder&
    select_builder::for_update(bool nowait, bool skip_locked)
    {
        parts_.lock = lock_parts { lock_mode::update, nowait, skip_locked };
        return *this;
    }

    select_builder&
    select_builder::for_share(bool nowait, bool skip_locked)
    {
        parts_.lock = lock_parts { lock_mode::share, nowait, skip_locked };
        return *this;
    }

    select_builder&
    select_builder::with(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte));
        return *this;
    }

    select_builder&
    select_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(with_, cte);
        }
        return *this;
    }

    select_builder&
    select_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte), true);
        return *this;
    }

    statement
    select_builder::build() const
    {
        if (parts_.columns.empty())
        {
            throw std::invalid_argument("db: select requires at least one column");
        }
        // 无 FROM 的 SELECT 是标准写法（`SELECT 1`，也用作 INSERT ... SELECT 的行源）。
        // 但 JOIN / 行锁必须有表可作用，不放行以免渲染出非法 SQL。
        if (!parts_.from && !parts_.joins.empty())
        {
            throw std::invalid_argument("db: JOIN requires a FROM table");
        }
        if (!parts_.from && parts_.lock)
        {
            throw std::invalid_argument("db: row lock requires a FROM table");
        }

        statement st;
        st.parts_ = parts_;
        st.with_ = with_;
        return st;
    }

    namespace sql
    {
        select_builder
        select()
        {
            return {};
        }
    } // namespace sql

} // namespace httplib::db
