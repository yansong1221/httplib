#include "httplib/db/error.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "db/dialect/param_args.hpp"
#include "db/sql/fragment_impl.hpp"
#include <stdexcept>
#include <utility>

namespace httplib::db
{

    std::unique_ptr<fragment::impl>&
    get_impl(fragment& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of empty fragment");
        }
        return self.impl_;
    }

    std::unique_ptr<fragment::impl> const&
    get_impl(fragment const& self)
    {
        if (!self.impl_)
        {
            throw std::logic_error("db: use of empty fragment");
        }
        return self.impl_;
    }

    fragment::fragment() = default;

    fragment::fragment(std::string_view text)
    {
        if (!text.empty())
        {
            impl_ = std::make_unique<impl>();
            impl_->text.assign(text.begin(), text.end());
        }
    }

    fragment::fragment(fragment const& other)
        : impl_(other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr)
    {
    }

    fragment::fragment(fragment&&) noexcept = default;

    fragment&
    fragment::operator=(fragment const& other)
    {
        if (this != &other)
        {
            impl_ = other.impl_ ? std::make_unique<impl>(*other.impl_) : nullptr;
        }
        return *this;
    }

    fragment&
    fragment::operator=(fragment&&) noexcept = default;

    fragment::~fragment() = default;

    fragment&
    fragment::operator+=(std::string_view text)
    {
        if (!text.empty())
        {
            if (!impl_)
            {
                impl_ = std::make_unique<impl>();
            }
            impl_->text.append(text.begin(), text.end());
        }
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
        if (!other.impl_ || (other.impl_->text.empty() && other.impl_->binds.empty() && other.impl_->idents.empty()))
        {
            return *this;
        }
        if (!impl_)
        {
            impl_ = std::make_unique<impl>();
        }

        bool const self_named = detail::has_named(impl_->binds);
        bool const self_positional = detail::has_positional(impl_->binds);
        bool const other_named = detail::has_named(other.impl_->binds);
        bool const other_positional = detail::has_positional(other.impl_->binds);

        if ((self_named || other_named) && (self_positional || other_positional))
        {
            detail::throw_mixed_parameters();
        }
        detail::ensure_idents_merge(impl_->idents, other.impl_->idents);
        for (auto const& b : other.impl_->binds)
        {
            if (!b.name.empty() && detail::has_param_arg(impl_->binds, b.name))
            {
                detail::throw_duplicate_parameter(b.name);
            }
        }
        for (auto const& a : other.impl_->idents)
        {
            if (!a.name.empty() && detail::has_identifier(impl_->idents, a.name))
            {
                detail::throw_duplicate_identifier(a.name);
            }
        }

        impl_->text += other.impl_->text;
        impl_->binds.insert(impl_->binds.end(), other.impl_->binds.begin(), other.impl_->binds.end());
        impl_->idents.insert(impl_->idents.end(), other.impl_->idents.begin(), other.impl_->idents.end());
        return *this;
    }

    fragment&
    fragment::bind_param(param value)
    {
        if (!impl_)
        {
            impl_ = std::make_unique<impl>();
        }
        detail::collect(impl_->binds, param_arg(std::move(value)));
        return *this;
    }

    fragment&
    fragment::bind_param(std::string_view name, param value)
    {
        if (!impl_)
        {
            impl_ = std::make_unique<impl>();
        }
        detail::collect(impl_->binds, param_arg(name, std::move(value)));
        return *this;
    }

    fragment&
    fragment::bind_ident(identifier_parts parts)
    {
        if (!impl_)
        {
            impl_ = std::make_unique<impl>();
        }
        detail::collect(impl_->idents, identifier_arg(std::move(parts)));
        return *this;
    }

    fragment&
    fragment::bind_ident(std::string_view name, identifier_parts parts)
    {
        if (!impl_)
        {
            impl_ = std::make_unique<impl>();
        }
        detail::collect(impl_->idents, identifier_arg(name, std::move(parts)));
        return *this;
    }

    bool
    fragment::empty() const noexcept
    {
        return !impl_ || (impl_->text.empty() && impl_->binds.empty() && impl_->idents.empty());
    }

    std::string const&
    fragment::text() const
    {
        static std::string const empty_text;
        return impl_ ? impl_->text : empty_text;
    }

    std::span<param_arg const>
    fragment::binds() const
    {
        return impl_ ? std::span<param_arg const>(impl_->binds) : std::span<param_arg const> {};
    }

    std::span<identifier_arg const>
    fragment::identifiers() const
    {
        return impl_ ? std::span<identifier_arg const>(impl_->idents) : std::span<identifier_arg const> {};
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
