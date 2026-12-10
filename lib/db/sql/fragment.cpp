#include "httplib/db/sql/fragment.hpp"
#include "db/dialect/param_args.hpp"
#include <utility>

namespace httplib::db
{

    sql_fragment::sql_fragment(std::string_view text) : text_(text) {}

    sql_fragment&
    sql_fragment::operator+=(std::string_view text)
    {
        text_.append(text);
        return *this;
    }

    sql_fragment&
    sql_fragment::operator+=(sql_fragment const& other)
    {
        if (this == &other)
        {
            // 自合并：先拷一份，避免把同一容器插入自身（迭代器失效）。
            sql_fragment copy = other;
            return *this += copy;
        }
        if (other.text_.empty() && other.binds_.empty() && other.idents_.empty())
        {
            return *this;
        }

        bool const self_named = detail::has_named(binds_);
        bool const self_positional = detail::has_positional(binds_);
        bool const other_named = detail::has_named(other.binds_);
        bool const other_positional = detail::has_positional(other.binds_);

        if ((self_named || other_named) && (self_positional || other_positional))
        {
            detail::throw_mixed_parameters();
        }
        detail::ensure_idents_merge(idents_, other.idents_);
        for (auto const& b : other.binds_)
        {
            if (!b.name.empty() && detail::has_param_arg(binds_, b.name))
            {
                detail::throw_duplicate_parameter(b.name);
            }
        }
        for (auto const& a : other.idents_)
        {
            if (!a.name.empty() && detail::has_identifier(idents_, a.name))
            {
                detail::throw_duplicate_identifier(a.name);
            }
        }

        text_ += other.text_;
        binds_.insert(binds_.end(), other.binds_.begin(), other.binds_.end());
        idents_.insert(idents_.end(), other.idents_.begin(), other.idents_.end());
        return *this;
    }

    bool
    sql_fragment::empty() const noexcept
    {
        return text_.empty() && binds_.empty() && idents_.empty();
    }

    std::string const&
    sql_fragment::text() const
    {
        return text_;
    }

    std::span<detail::param_arg const>
    sql_fragment::binds() const
    {
        return std::span<detail::param_arg const>(binds_);
    }

    std::span<detail::identifier_arg const>
    sql_fragment::identifiers() const
    {
        return std::span<detail::identifier_arg const>(idents_);
    }

} // namespace httplib::db
