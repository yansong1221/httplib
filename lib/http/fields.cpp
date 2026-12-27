#include "http/fields.h"
#include <boost/algorithm/string/predicate.hpp>

namespace httplib::detail
{
    fields::entry::entry(std::pmr::memory_resource* mr, std::string_view n, std::string_view v)
        : name_text(mr)
        , value_text(mr)
    {
        name_text.assign(n.data(), n.size());
        value_text.assign(v.data(), v.size());
    }

    std::string_view
    fields::entry::name_string() const noexcept
    {
        return { name_text.data(), name_text.size() };
    }

    std::string_view
    fields::entry::value() const noexcept
    {
        return { value_text.data(), value_text.size() };
    }

    fields::fields() = default;

    fields::fields(allocator_type alloc) : entries_(alloc) {}

    fields::fields(fields const& other) : entries_(other.entries_.get_allocator()) { copy_entries(other); }

    fields::fields(fields&& other) noexcept = default;

    fields&
    fields::operator=(fields const& other)
    {
        if (this != &other)
        {
            entries_.clear();
            copy_entries(other);
        }
        return *this;
    }

    fields&
    fields::operator=(fields&& other)
    {
        if (this != &other)
        {
            if (entries_.get_allocator() == other.entries_.get_allocator())
            {
                entries_ = std::move(other.entries_);
            }
            else
            {
                // 分配器不传播且资源不同：逐项复制到本集合的资源上，保留本集合的 resource。
                entries_.clear();
                copy_entries(other);
                other.entries_.clear();
            }
        }
        return *this;
    }

    fields::~fields() = default;

    fields::allocator_type
    fields::get_allocator() const noexcept
    {
        return allocator_type(entries_.get_allocator());
    }

    std::pmr::memory_resource*
    fields::resource() const noexcept
    {
        auto* r = entries_.get_allocator().resource();
        return r ? r : std::pmr::get_default_resource();
    }

    fields::const_iterator
    fields::begin() const noexcept
    {
        return entries_.begin();
    }

    fields::const_iterator
    fields::end() const noexcept
    {
        return entries_.end();
    }

    std::size_t
    fields::size() const noexcept
    {
        return entries_.size();
    }

    bool
    fields::empty() const noexcept
    {
        return entries_.empty();
    }

    fields::const_iterator
    fields::find(std::string_view name) const noexcept
    {
        for (auto it = entries_.begin(), last = entries_.end(); it != last; ++it)
        {
            if (boost::algorithm::iequals(it->name_string(), name))
            {
                return it;
            }
        }
        return entries_.end();
    }

    std::pair<fields::const_iterator, fields::const_iterator>
    fields::equal_range(std::string_view name) const noexcept
    {
        auto first = find(name);
        if (first == entries_.end())
        {
            return { first, first };
        }
        auto last = first;
        ++last;
        while (last != entries_.end() && boost::algorithm::iequals(last->name_string(), name))
        {
            ++last;
        }
        return { first, last };
    }

    std::size_t
    fields::count(std::string_view name) const noexcept
    {
        std::size_t n = 0;
        for (auto const& e : entries_)
        {
            if (boost::algorithm::iequals(e.name_string(), name))
            {
                ++n;
            }
        }
        return n;
    }

    std::string_view
    fields::operator[](std::string_view name) const noexcept
    {
        auto it = find(name);
        return it == entries_.end() ? std::string_view {} : it->value();
    }

    std::string_view
    fields::at(std::string_view name) const
    {
        auto it = find(name);
        if (it == entries_.end())
        {
            throw std::out_of_range("httplib::fields: field not found");
        }
        return it->value();
    }

    void
    fields::insert(std::string_view name, std::string_view value)
    {
        entry e(resource(), name, value);
        auto pos = entries_.end();
        for (auto it = entries_.begin(), last = entries_.end(); it != last; ++it)
        {
            if (boost::algorithm::iequals(it->name_string(), e.name_string()))
            {
                pos = std::next(it);
            }
        }
        entries_.insert(pos, std::move(e));
    }

    void
    fields::set(std::string_view name, std::string_view value)
    {
        entry e(resource(), name, value);
        erase_impl(e.name_string());
        entries_.push_back(std::move(e));
    }

    void
    fields::erase(std::string_view name)
    {
        // 先复制 key：name 可能指向集合内即将被删掉的旧值。
        std::string key(name.data(), name.size());
        erase_impl(key);
    }

    void
    fields::clear() noexcept
    {
        entries_.clear();
    }

    void
    fields::erase_impl(std::string_view name)
    {
        for (auto it = entries_.begin(); it != entries_.end();)
        {
            if (boost::algorithm::iequals(it->name_string(), name))
            {
                it = entries_.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void
    fields::copy_entries(fields const& other)
    {
        auto* mr = resource();
        entries_.reserve(other.entries_.size());
        for (auto const& e : other.entries_)
        {
            entries_.emplace_back(mr, e.name_string(), e.value());
        }
    }
} // namespace httplib::detail
