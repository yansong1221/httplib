#include "httplib/db/sql/builder/delete.hpp"
#include "db/sql/builder/common.hpp"
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    struct delete_builder::impl
    {
        delete_parts parts;
        std::optional<with_parts> with;
    };

    delete_builder::delete_builder(identifier_parts table, std::string_view alias)
        : impl_(std::make_unique<impl>())
    {
        get_impl(*this)->parts.table = detail::make_table_source(std::move(table), alias);
    }

    delete_builder::delete_builder(delete_builder const& other)
        : impl_(other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr)
    {
    }

    delete_builder::delete_builder(delete_builder&&) noexcept = default;

    delete_builder&
    delete_builder::operator=(delete_builder const& other)
    {
        if (this != &other)
        {
            impl_ = other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr;
        }
        return *this;
    }

    delete_builder& delete_builder::operator=(delete_builder&&) noexcept = default;

    delete_builder::~delete_builder() = default;

    std::unique_ptr<delete_builder::impl>&
    get_impl(delete_builder& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from delete_builder");
        }
        return self.impl_;
    }

    std::unique_ptr<delete_builder::impl> const&
    get_impl(delete_builder const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from delete_builder");
        }
        return self.impl_;
    }

    delete_builder&
    delete_builder::using_(identifier_parts table, std::string_view alias)
    {
        get_impl(*this)->parts.using_sources.push_back(detail::make_table_source(std::move(table), alias));
        return *this;
    }

    delete_builder&
    delete_builder::using_(statement query, std::string_view alias)
    {
        get_impl(*this)->parts.using_sources.push_back(detail::make_derived_source(std::move(query), alias));
        return *this;
    }

    delete_builder&
    delete_builder::using_raw(fragment source, std::string_view alias)
    {
        get_impl(*this)->parts.using_sources.push_back(detail::make_raw_source(std::move(source), alias));
        return *this;
    }

    delete_builder&
    delete_builder::where(fragment cond)
    {
        detail::push_where(get_impl(*this)->parts.where, std::move(cond));
        return *this;
    }

    delete_builder&
    delete_builder::where(sql::expr cond)
    {
        detail::push_where(get_impl(*this)->parts.where, std::move(cond));
        return *this;
    }

    delete_builder&
    delete_builder::where_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            detail::push_where(get_impl(*this)->parts.where, std::move(cond));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            detail::push_where(get_impl(*this)->parts.where, std::move(cond));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where_exists(statement query)
    {
        detail::push_subquery(get_impl(*this)->parts.where, subquery_kind::exists, false, {}, std::move(query));
        return *this;
    }

    delete_builder&
    delete_builder::where_not_exists(statement query)
    {
        detail::push_subquery(get_impl(*this)->parts.where, subquery_kind::exists, true, {}, std::move(query));
        return *this;
    }

    delete_builder&
    delete_builder::where_in(identifier_parts column, statement query)
    {
        detail::push_subquery(get_impl(*this)->parts.where, subquery_kind::in, false, std::move(column), std::move(query));
        return *this;
    }

    delete_builder&
    delete_builder::where_not_in(identifier_parts column, statement query)
    {
        detail::push_subquery(get_impl(*this)->parts.where, subquery_kind::in, true, std::move(column), std::move(query));
        return *this;
    }

    delete_builder&
    delete_builder::order_by(sql::order_keys keys)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(keys));
        return *this;
    }

    delete_builder&
    delete_builder::order_by(identifier_parts col, bool desc)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(col), desc);
        return *this;
    }

    delete_builder&
    delete_builder::order_by(sql::expr e, bool desc)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(e), desc);
        return *this;
    }

    delete_builder&
    delete_builder::limit(std::int64_t count)
    {
        detail::set_limit(get_impl(*this)->parts.tail, count);
        return *this;
    }

    delete_builder&
    delete_builder::offset(std::int64_t count)
    {
        detail::set_offset(get_impl(*this)->parts.tail, count);
        return *this;
    }

    delete_builder&
    delete_builder::returning(std::span<identifier_parts const> columns)
    {
        detail::push_returning(get_impl(*this)->parts.returning, columns);
        return *this;
    }

    delete_builder&
    delete_builder::returning(std::initializer_list<identifier_parts> columns)
    {
        return returning(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    delete_builder&
    delete_builder::with(cte_parts cte)
    {
        detail::push_cte(get_impl(*this)->with, std::move(cte));
        return *this;
    }

    delete_builder&
    delete_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(get_impl(*this)->with, cte);
        }
        return *this;
    }

    delete_builder&
    delete_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(get_impl(*this)->with, std::move(cte), true);
        return *this;
    }

    statement
    delete_builder::build() const
    {
        if (get_impl(*this)->parts.table.name.empty())
        {
            throw std::invalid_argument("db: delete requires a table");
        }

        statement::impl out;
        out.parts = get_impl(*this)->parts;
        out.with = get_impl(*this)->with;
        return statement(std::make_shared<statement::impl>(std::move(out)));
    }

    namespace sql
    {
        delete_builder
        delete_from(identifier_parts table, std::string_view alias)
        {
            return delete_builder(std::move(table), alias);
        }
    } // namespace sql

} // namespace httplib::db
