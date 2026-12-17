#include "httplib/db/error.hpp"
#include "httplib/db/value/result.hpp"
#include "db/value/result_impl.hpp"
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    namespace
    {
        detail::resultset const&
        empty_resultset()
        {
            static detail::resultset const empty {};
            return empty;
        }
    } // namespace

    std::unique_ptr<result::impl>&
    get_impl(result& self)
    {
        if (!self.impl_)
        {
            self.impl_ = std::make_unique<result::impl>();
        }
        return self.impl_;
    }

    std::unique_ptr<result::impl> const&
    get_impl(result const& self)
    {
        return self.impl_;
    }

    namespace detail
    {
        result
        make_result(std::vector<resultset> sets)
        {
            result r;
            get_impl(r)->sets = std::move(sets);
            return r;
        }
    } // namespace detail

    result::result() = default;
    result::result(result&&) noexcept = default;
    result& result::operator=(result&&) noexcept = default;
    result::~result() = default;

    field const&
    result::at(size_t row, size_t col) const
    {
        auto const& rs = impl_ ? impl_->current() : empty_resultset();
        if (row >= rs.rows.size())
        {
            throw std::out_of_range("db: row index out of range");
        }
        if (col >= rs.rows[row].size())
        {
            throw std::out_of_range("db: column index out of range");
        }
        return rs.rows[row][col];
    }

    bool
    result::empty() const
    {
        return !impl_ || impl_->sets.empty() || impl_->current().rows.empty();
    }

    size_t
    result::resultset_count() const
    {
        return impl_ ? impl_->sets.size() : 0;
    }

    bool
    result::next_resultset()
    {
        if (!impl_ || impl_->idx + 1 >= impl_->sets.size())
        {
            return false;
        }
        ++impl_->idx;
        return true;
    }

    size_t
    result::row_count() const
    {
        return (impl_ ? impl_->current() : empty_resultset()).rows.size();
    }

    uint64_t
    result::affected_rows() const
    {
        return (impl_ ? impl_->current() : empty_resultset()).affected;
    }

    uint64_t
    result::last_insert_id() const
    {
        return (impl_ ? impl_->current() : empty_resultset()).last_insert_id;
    }

    size_t
    result::column_count() const
    {
        return (impl_ ? impl_->current() : empty_resultset()).names.size();
    }

    size_t
    result::column_index(std::string_view name) const
    {
        auto const& names = (impl_ ? impl_->current() : empty_resultset()).names;
        for (size_t i = 0; i < names.size(); ++i)
        {
            if (names[i] == name)
            {
                return i;
            }
        }
        throw db_exception(make_error_code(error::column_not_found), "db: column not found: " + std::string(name));
    }

    std::string const&
    result::column_name(size_t col) const
    {
        return (impl_ ? impl_->current() : empty_resultset()).names.at(col);
    }

    db::column_type
    result::column_type(size_t col) const
    {
        return (impl_ ? impl_->current() : empty_resultset()).types.at(col);
    }

    row
    result::operator[](size_t index) const
    {
        return row(this, index);
    }

    result::iterator
    result::begin() const
    {
        return iterator(this, 0);
    }

    result::iterator
    result::end() const
    {
        return iterator(this, row_count());
    }

} // namespace httplib::db
