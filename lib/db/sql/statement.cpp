#include "db/sql/statement_parts.hpp"
#include <memory>
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    std::shared_ptr<statement::impl const>&
    get_impl(statement& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: statement has been moved from");
        }
        return self.impl_;
    }

    std::shared_ptr<statement::impl const> const&
    get_impl(statement const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: statement has been moved from");
        }
        return self.impl_;
    }

    std::shared_ptr<cte_parts::impl>&
    get_impl(cte_parts& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: cte_parts has been moved from");
        }
        return self.impl_;
    }

    std::shared_ptr<cte_parts::impl> const&
    get_impl(cte_parts const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: cte_parts has been moved from");
        }
        return self.impl_;
    }

    std::unique_ptr<insert_values::impl>&
    get_impl(insert_values& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: insert_values has been moved from");
        }
        return self.impl_;
    }

    std::unique_ptr<insert_values::impl> const&
    get_impl(insert_values const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: insert_values has been moved from");
        }
        return self.impl_;
    }

    statement::statement() : impl_(std::make_shared<impl>()) {}

    statement::statement(std::shared_ptr<impl const> impl) noexcept : impl_(std::move(impl)) {}

    statement::statement(statement const&) = default;

    statement::statement(statement&&) noexcept = default;

    statement& statement::operator=(statement const&) = default;

    statement& statement::operator=(statement&&) noexcept = default;

    statement::~statement() = default;

    statement_kind
    statement::kind() const noexcept
    {
        if (!impl_)
        {
            return statement_kind::select;
        }
        return static_cast<statement_kind>(impl_->parts.index());
    }

    cte_parts::cte_parts() : impl_(std::make_shared<impl>()) {}

    cte_parts::cte_parts(cte_parts const&) = default;

    cte_parts::cte_parts(cte_parts&&) noexcept = default;

    cte_parts& cte_parts::operator=(cte_parts const&) = default;

    cte_parts& cte_parts::operator=(cte_parts&&) noexcept = default;

    cte_parts::~cte_parts() = default;

    namespace sql
    {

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

    insert_values::insert_values() : impl_(std::make_unique<impl>()) {}

    insert_values::insert_values(insert_values const& other)
        : impl_(other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr)
    {
    }

    insert_values::insert_values(insert_values&&) noexcept = default;

    insert_values&
    insert_values::operator=(insert_values const& other)
    {
        if (this != &other)
        {
            impl_ = other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr;
        }
        return *this;
    }

    insert_values& insert_values::operator=(insert_values&&) noexcept = default;

    insert_values::~insert_values() = default;

    insert_values&
    insert_values::append_row(std::vector<fragment> cells)
    {
        if (!impl_)
        {
            throw std::logic_error("db: insert_values has been moved from");
        }
        impl_->rows.push_back(std::move(cells));
        return *this;
    }

} // namespace httplib::db
