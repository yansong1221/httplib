#include "httplib/db/sql_fragment.hpp"
#include "bind_utils.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <utility>

namespace httplib::db
{

    namespace
    {
        sql_fragment
        combine(std::initializer_list<sql_fragment> parts, std::string_view sep)
        {
            sql_fragment out;
            std::vector<sql_fragment const*> items;
            for (auto const& part : parts)
            {
                if (!part.empty())
                {
                    items.push_back(&part);
                }
            }
            if (items.empty())
            {
                return out;
            }
            if (items.size() == 1)
            {
                return *items.front();
            }

            out += "(";
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    out += sep;
                }
                out += *items[i];
            }
            out += ")";
            return out;
        }
    } // namespace

    std::string
    sql_fragment::unique_bind_name(std::string_view hint)
    {
        static std::atomic<std::uint64_t> counter { 0 };

        std::string name;
        name.reserve(hint.size() + 12);
        for (auto const ch : hint)
        {
            auto const uc = static_cast<unsigned char>(ch);
            if (std::isalnum(uc) != 0 || ch == '_')
            {
                name.push_back(ch);
            }
        }
        if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) != 0)
        {
            name.insert(name.begin(), '_');
        }
        name.push_back('_');
        name += std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
        return name;
    }

    sql_fragment::bind_token
    sql_fragment::unique_ident()
    {
        auto name = unique_bind_name("col");
        return { name, "{" + name + "}" };
    }

    sql_fragment::bind_token
    sql_fragment::unique_param()
    {
        auto name = unique_bind_name("v");
        return { name, ":" + name };
    }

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
            if (!b.name.empty() && detail::has_binder(binds_, b.name))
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

    void
    sql_fragment::append_ident(std::string_view name, std::initializer_list<std::string_view> parts)
    {
        if ((!name.empty() && detail::has_positional_ident(idents_))
            || (name.empty() && detail::has_named_ident(idents_)))
        {
            detail::throw_mixed_parameters();
        }
        detail::collect_identifier(idents_, detail::make_identifier_arg(name, parts));
    }

    bool
    sql_fragment::empty() const noexcept
    {
        return text_.empty() && binds_.empty() && idents_.empty();
    }

    sql_fragment
    sql_fragment::and_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " AND ");
    }

    sql_fragment
    sql_fragment::or_(std::initializer_list<sql_fragment> parts)
    {
        return combine(parts, " OR ");
    }

    std::string const&
    sql_fragment::text() const
    {
        return text_;
    }

    std::span<detail::binder const>
    sql_fragment::binds() const
    {
        return std::span<detail::binder const>(binds_);
    }

    std::span<detail::identifier_arg const>
    sql_fragment::identifiers() const
    {
        return std::span<detail::identifier_arg const>(idents_);
    }

    sql_fragment&
    sql_fragment::bind_positional(detail::param v)
    {
        if (detail::has_named(binds_))
        {
            detail::throw_mixed_parameters();
        }
        binds_.push_back({ {}, std::move(v) });
        return *this;
    }

    sql_fragment&
    sql_fragment::bind_named(std::string_view name, detail::param v)
    {
        if (detail::has_positional(binds_))
        {
            detail::throw_mixed_parameters();
        }
        auto it = std::find_if(binds_.begin(), binds_.end(), [&](detail::binder const& b) { return b.name == name; });
        if (it != binds_.end())
        {
            it->value = std::move(v);
        }
        else
        {
            binds_.push_back({ std::string(name), std::move(v) });
        }
        return *this;
    }

} // namespace httplib::db
