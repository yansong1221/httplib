#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <variant>

namespace httplib::http
{
    namespace
    {
        std::variant<std::string_view, std::pmr::string>
        make_name(std::pmr::memory_resource* mr, std::string_view n)
        {
            // 标准头名直接使用公共字段表的静态字面量，省掉每头的名字分配与复制。
            if (auto const f = field_from_name(n); f != field::unknown)
            {
                return std::variant<std::string_view, std::pmr::string> { std::in_place_type<std::string_view>,
                                                                          field_name(f) };
            }
            return std::variant<std::string_view, std::pmr::string> { std::in_place_type<std::pmr::string>, n, mr };
        }
    } // namespace

    fields::entry::entry(std::pmr::memory_resource* mr, std::string_view n, std::string_view v)
        : name_(make_name(mr, n))
        , value_text(mr)
    {
        value_text.assign(v.data(), v.size());
    }

    std::string_view
    fields::entry::name_string() const noexcept
    {
        return std::visit(
            [](auto const& n) noexcept -> std::string_view
            {
                return { n.data(), n.size() };
            },
            name_);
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
            if (httplib::util::iequals(it->name_string(), name))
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
        while (last != entries_.end() && httplib::util::iequals(last->name_string(), name))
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
            if (httplib::util::iequals(e.name_string(), name))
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

    fields::entries_type::iterator
    fields::insert_position(std::string_view name)
    {
        auto pos = entries_.end();
        for (auto it = entries_.begin(), last = entries_.end(); it != last; ++it)
        {
            if (httplib::util::iequals(it->name_string(), name))
            {
                pos = std::next(it);
            }
        }
        return pos;
    }

    void
    fields::insert(std::string_view name, std::string_view value)
    {
        entry e(resource(), name, value);
        entries_.insert(insert_position(e.name_string()), std::move(e));
    }

    std::pmr::string*
    fields::begin_header(std::string_view name)
    {
        entry e(resource(), name, {});
        return &entries_.insert(insert_position(e.name_string()), std::move(e))->value_text;
    }

    void
    fields::set(std::string_view name, std::string_view value)
    {
        auto it = entries_.begin();
        for (auto last = entries_.end(); it != last; ++it)
        {
            if (httplib::util::iequals(it->name_string(), name))
            {
                break;
            }
        }

        if (it == entries_.end())
        {
            // 先构造条目再追加：name/value 可能指向本集合内部，push_back 扩容会使其失效。
            entry e(resource(), name, value);
            entries_.push_back(std::move(e));
            return;
        }

        // 原地覆盖：丢弃后续同名字段，保留首个条目的位置与名字，只替换值。
        // 先完成赋值再删重复项，因此 value 可以指向本集合内部的任意旧值（含自身缓冲）。
        auto& dst = it->value_text;
        auto const* const src = value.data();
        auto const* const dst_begin = dst.data();
        auto const* const dst_end = dst_begin + dst.size() + 1;
        bool const self_alias = !value.empty() && src >= dst_begin && src < dst_end;
        if (self_alias)
        {
            std::pmr::string tmp(resource());
            tmp.assign(value.data(), value.size());
            dst = std::move(tmp);
        }
        else
        {
            dst.assign(value.data(), value.size());
        }

        auto const key = it->name_string();
        auto write = it + 1;
        for (auto cur = write, last = entries_.end(); cur != last; ++cur)
        {
            if (httplib::util::iequals(cur->name_string(), key))
            {
                continue;
            }
            if (cur != write)
            {
                *write = std::move(*cur);
            }
            ++write;
        }
        entries_.erase(write, entries_.end());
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
            if (httplib::util::iequals(it->name_string(), name))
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
} // namespace httplib::http
