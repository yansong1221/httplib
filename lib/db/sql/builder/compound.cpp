#include "httplib/db/sql/builder.hpp"
#include "db/sql/builder/common.hpp"
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    compound_builder::compound_builder(statement first)
    {
        parts_.first = std::make_shared<statement const>(std::move(first));
    }

    compound_builder&
    compound_builder::append(set_op op, statement query)
    {
        compound_operand operand;
        operand.op = op;
        operand.query = std::make_shared<statement const>(std::move(query));
        parts_.rest.push_back(std::move(operand));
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
        detail::push_order(parts_.tail, std::move(keys));
        return *this;
    }

    compound_builder&
    compound_builder::order_by(identifier_parts col, bool desc)
    {
        detail::push_order(parts_.tail, std::move(col), desc);
        return *this;
    }

    compound_builder&
    compound_builder::order_by(sql::expr e, bool desc)
    {
        detail::push_order(parts_.tail, std::move(e), desc);
        return *this;
    }

    compound_builder&
    compound_builder::limit(std::int64_t count)
    {
        detail::set_limit(parts_.tail, count);
        return *this;
    }

    compound_builder&
    compound_builder::offset(std::int64_t count)
    {
        detail::set_offset(parts_.tail, count);
        return *this;
    }

    compound_builder&
    compound_builder::with(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte));
        return *this;
    }

    compound_builder&
    compound_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            detail::push_cte(with_, cte);
        }
        return *this;
    }

    compound_builder&
    compound_builder::with_recursive(cte_parts cte)
    {
        detail::push_cte(with_, std::move(cte), true);
        return *this;
    }

    statement
    compound_builder::build() const
    {
        if (!parts_.first)
        {
            throw std::invalid_argument("db: compound requires a first statement");
        }
        if (parts_.rest.empty())
        {
            throw std::invalid_argument("db: compound requires at least one set operation");
        }
        auto valid_operand = [](statement const& s)
        { return s.kind() == statement_kind::select || s.kind() == statement_kind::compound; };
        if (!valid_operand(*parts_.first))
        {
            throw std::invalid_argument("db: set operations only accept SELECT statements");
        }
        for (auto const& operand : parts_.rest)
        {
            if (!operand.query || !valid_operand(*operand.query))
            {
                throw std::invalid_argument("db: set operations only accept SELECT statements");
            }
        }

        statement st;
        st.parts_ = parts_;
        st.with_ = with_;
        return st;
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
