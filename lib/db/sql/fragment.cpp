#include "httplib/db/sql/fragment.hpp"
#include "db/dialect/param_args.hpp"
#include "httplib/db/error.hpp"
#include <utility>

namespace httplib::db
{

    fragment::fragment(std::string_view text) : text_(text) {}

    fragment&
    fragment::operator+=(std::string_view text)
    {
        text_.append(text);
        return *this;
    }

    fragment&
    fragment::operator+=(fragment const& other)
    {
        if (this == &other)
        {
            // 自合并：先拷一份，避免把同一容器插入自身（迭代器失效）。
            fragment copy = other;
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
    fragment::empty() const noexcept
    {
        return text_.empty() && binds_.empty() && idents_.empty();
    }

    std::string const&
    fragment::text() const
    {
        return text_;
    }

    std::span<param_arg const>
    fragment::binds() const
    {
        return std::span<param_arg const>(binds_);
    }

    std::span<identifier_arg const>
    fragment::identifiers() const
    {
        return std::span<identifier_arg const>(idents_);
    }

    namespace sql
    {
        fragment
        join(std::string_view sep, std::span<fragment const> parts)
        {
            fragment out;
            bool first = true;
            for (auto const& p : parts)
            {
                if (!first)
                {
                    out += sep;
                }
                out += p;
                first = false;
            }
            return out;
        }

        fragment
        join(std::string_view sep, std::initializer_list<fragment> parts)
        {
            return join(sep, std::span<fragment const>(parts.begin(), parts.size()));
        }
    } // namespace sql

} // namespace httplib::db
