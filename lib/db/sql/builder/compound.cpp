#include "httplib/db/sql/builder/compound.hpp"
#include "db/sql/builder/common.hpp"
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    struct compound_builder::impl
    {
        compound_parts parts;
        std::optional<with_parts> with;
    };

    compound_builder::compound_builder(statement first) : impl_(std::make_unique<impl>())
    {
        get_impl(*this)->parts.first = std::make_shared<statement const>(std::move(first));
    }

    compound_builder::compound_builder(compound_builder const& other)
        : impl_(other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr)
    {
    }

    compound_builder::compound_builder(compound_builder&&) noexcept = default;

    compound_builder&
    compound_builder::operator=(compound_builder const& other)
    {
        if (this != &other)
        {
            impl_ = other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr;
        }
        return *this;
    }

    compound_builder& compound_builder::operator=(compound_builder&&) noexcept = default;

    compound_builder::~compound_builder() = default;

    std::unique_ptr<compound_builder::impl>&
    get_impl(compound_builder& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from compound_builder");
        }
        return self.impl_;
    }

    std::unique_ptr<compound_builder::impl> const&
    get_impl(compound_builder const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of moved-from compound_builder");
        }
        return self.impl_;
    }

    compound_builder&
    compound_builder::append(set_op op, statement query)
    {
        compound_operand operand;
        operand.op = op;
        operand.query = std::make_shared<statement const>(std::move(query));
        get_impl(*this)->parts.rest.push_back(std::move(operand));
        return *this;
    }

    compound_builder&
    compound_builder::union_(statement query)
    {
        return append(set_op::union_, std::move(query));
    }

    compound_builder&
    compound_builder::union_all(statement query)
    {
        return append(set_op::union_all, std::move(query));
    }

    compound_builder&
    compound_builder::intersect(statement query)
    {
        return append(set_op::intersect, std::move(query));
    }

    compound_builder&
    compound_builder::intersect_all(statement query)
    {
        return append(set_op::intersect_all, std::move(query));
    }

    compound_builder&
    compound_builder::except_(statement query)
    {
        return append(set_op::except_, std::move(query));
    }

    compound_builder&
    compound_builder::except_all(statement query)
    {
        return append(set_op::except_all, std::move(query));
    }

    compound_builder&
    compound_builder::order_by(sql::order_keys keys)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(keys));
        return *this;
    }

    compound_builder&
    compound_builder::order_by(identifier_parts col, bool desc)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(col), desc);
        return *this;
    }

    compound_builder&
    compound_builder::order_by(sql::expr e, bool desc)
    {
        detail::push_order(get_impl(*this)->parts.tail, std::move(e), desc);
        return *this;
    }

    compound_builder&
    compound_builder::limit(std::int64_t count)
    {
        detail::set_limit(get_impl(*this)->parts.tail, count);
        return *this;
    }

    compound_builder&
    compound_builder::offset(std::int64_t count)
    {
        detail::set_offset(get_impl(*this)->parts.tail, count);
        return *this;
    }

    compound_builder&
    compound_builder::with(cte_parts cte)
    {
        detail::push_cte(get_impl(*this)->with, std::move(cte));
        return *this;
    }

    compound_builder&
    compound_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(get_impl(*this)->with, cte);
        }
        return *this;
    }

    compound_builder&
    compound_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(get_impl(*this)->with, std::move(cte), true);
        return *this;
    }

    statement
    compound_builder::build() const
    {
        if (!get_impl(*this)->parts.first)
        {
            throw std::invalid_argument("db: compound requires a first statement");
        }
        if (get_impl(*this)->parts.rest.empty())
        {
            throw std::invalid_argument("db: compound requires at least one set operation");
        }
        auto valid_operand = [](statement const& s)
        { return s.kind() == statement_kind::select || s.kind() == statement_kind::compound; };
        if (!valid_operand(*get_impl(*this)->parts.first))
        {
            throw std::invalid_argument("db: set operations only accept SELECT statements");
        }
        for (auto const& operand : get_impl(*this)->parts.rest)
        {
            if (!operand.query || !valid_operand(*operand.query))
            {
                throw std::invalid_argument("db: set operations only accept SELECT statements");
            }
        }

        statement::impl out;
        out.parts = get_impl(*this)->parts;
        out.with = get_impl(*this)->with;
        return statement(std::make_shared<statement::impl>(std::move(out)));
    }

    namespace sql
    {
        compound_builder
        compound(statement first)
        {
            return compound_builder(std::move(first));
        }
    } // namespace sql

} // namespace httplib::db
