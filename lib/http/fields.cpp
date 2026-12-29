#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <variant>

namespace httplib::http
{
    namespace
    {
        using value_variant = std::variant<std::string_view, std::pmr::string>;

        void
        assign_value(std::pmr::memory_resource* mr, value_variant& dst, std::string_view v)
        {
            if (dst.index() == 0)
            {
                // 借用值不属于 entry：value 指向同一借用范围时是无操作，否则改为自有缓冲。
                auto const old = std::get<0>(dst);
                if (v.data() == old.data() && v.size() == old.size())
                {
                    return;
                }
                dst.emplace<1>(v.data(), v.size(), mr);
                return;
            }
            auto& buf = std::get<1>(dst);
            auto const* const src = v.data();
            auto const* const begin = buf.data();
            auto const* const end = begin + buf.size() + 1;
            bool const self_alias = !v.empty() && src >= begin && src < end;
            if (self_alias)
            {
                std::pmr::string tmp(v.data(), v.size(), mr);
                buf = std::move(tmp);
            }
            else
            {
                buf.assign(v.data(), v.size());
            }
        }
    } // namespace

    fields::entry::entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view v)
        : field_(f)
        , name_(field_name(f))
        , value_text(std::in_place_type<std::pmr::string>, v.data(), v.size(), mr)
    {
    }

    fields::entry::entry(std::pmr::memory_resource* mr, std::string_view owned_name, std::string_view v)
        : field_(httplib::http::field::unknown)
        , name_(owned_name)
        , value_text(std::in_place_type<std::pmr::string>, v.data(), v.size(), mr)
    {
    }

    fields::entry::entry(httplib::http::field f, std::string_view v, borrow_value_t)
        : field_(f)
        , name_(field_name(f))
        , value_text(std::in_place_type<std::string_view>, v)
    {
    }

    fields::entry::entry(std::string_view owned_name, std::string_view v, borrow_value_t)
        : field_(httplib::http::field::unknown)
        , name_(owned_name)
        , value_text(std::in_place_type<std::string_view>, v)
    {
    }

    fields::fields() : name_pool_(resource()) {}

    fields::fields(allocator_type alloc)
        : resource_(alloc.resource())
        , entries_(alloc)
        , name_pool_(resource())
    {
    }

    fields::fields(fields const& other)
        : resource_(other.resource_)
        , entries_(allocator<entry>(resource_))
        , name_pool_(resource())
    {
        copy_entries(other);
    }

    fields::fields(fields&& other) noexcept
        : resource_(other.resource_)
        , entries_(allocator<entry>(resource_))
        , name_pool_(resource())
    {
        // name_pool_ 若处于 SSO，move 会复制字节导致旧 name_ 视图失效，需要重定位。
        auto const* const old = other.name_pool_.data();
        auto const old_size = other.name_pool_.size();
        entries_ = std::move(other.entries_);
        name_pool_ = std::move(other.name_pool_);
        present_ = other.present_;
        rebase_names(old, old_size, name_pool_.data());
        other.present_.fill(0);
    }

    fields&
    fields::operator=(fields const& other)
    {
        if (this != &other)
        {
            clear();
            copy_entries(other);
        }
        return *this;
    }

    fields&
    fields::operator=(fields&& other)
    {
        if (this != &other)
        {
            if (resource_ == other.resource_)
            {
                auto const* const old = other.name_pool_.data();
                auto const old_size = other.name_pool_.size();
                entries_ = std::move(other.entries_);
                name_pool_ = std::move(other.name_pool_);
                present_ = other.present_;
                rebase_names(old, old_size, name_pool_.data());
                other.present_.fill(0);
            }
            else
            {
                // 分配器不传播且资源不同：逐项复制到本集合的资源上，保留本集合的 resource。
                clear();
                copy_entries(other);
                other.clear();
            }
        }
        return *this;
    }

    fields::~fields() = default;

    fields::allocator_type
    fields::get_allocator() const noexcept
    {
        return allocator_type(resource_);
    }

    std::pmr::memory_resource*
    fields::resource() const noexcept
    {
        return resource_ ? resource_ : std::pmr::get_default_resource();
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
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            return find(f);
        }
        for (auto it = entries_.begin(), last = entries_.end(); it != last; ++it)
        {
            if (it->field_ == httplib::http::field::unknown && httplib::util::iequals(it->name_string(), name))
            {
                return it;
            }
        }
        return entries_.end();
    }

    fields::const_iterator
    fields::find(httplib::http::field f) const noexcept
    {
        if (f == httplib::http::field::unknown)
        {
            return find(std::string_view(field_name(f)));
        }
        if (!has_field(f))
        {
            return entries_.end();
        }
        for (auto it = entries_.begin(), last = entries_.end(); it != last; ++it)
        {
            if (it->field_ == f)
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
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            return count(f);
        }
        std::size_t n = 0;
        for (auto const& e : entries_)
        {
            if (e.field_ == httplib::http::field::unknown && httplib::util::iequals(e.name_string(), name))
            {
                ++n;
            }
        }
        return n;
    }

    std::size_t
    fields::count(httplib::http::field f) const noexcept
    {
        if (f == httplib::http::field::unknown)
        {
            return count(std::string_view(field_name(f)));
        }
        if (!has_field(f))
        {
            return 0;
        }
        std::size_t n = 0;
        for (auto const& e : entries_)
        {
            if (e.field_ == f)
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
    fields::operator[](httplib::http::field f) const noexcept
    {
        auto it = find(f);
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

    std::string_view
    fields::at(httplib::http::field f) const
    {
        auto it = find(f);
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

    fields::entries_type::iterator
    fields::insert_position(httplib::http::field f)
    {
        if (f == httplib::http::field::unknown)
        {
            return insert_position(std::string_view(field_name(f)));
        }
        if (!has_field(f))
        {
            return entries_.end();
        }
        // 同名字段相邻：找到首个后越过整组即可（插入点即组尾）。
        auto it = entries_.begin();
        auto const last = entries_.end();
        for (; it != last; ++it)
        {
            if (it->field_ == f)
            {
                break;
            }
        }
        if (it == last)
        {
            return last;
        }
        auto pos = std::next(it);
        while (pos != last && pos->field_ == f)
        {
            ++pos;
        }
        return pos;
    }

    void
    fields::insert(std::string_view name, std::string_view value)
    {
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            insert(f, value);
            return;
        }
        // 先存入共享名字池（可能重分配并调整已有条目的 name_），再按新视图构造条目。
        auto const stored = store_name(name);
        entry e(resource(), stored, value);
        entries_.insert(insert_position(e.name_string()), std::move(e));
    }

    void
    fields::insert(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            insert(std::string_view(field_name(f)), value);
            return;
        }
        auto pos = insert_position(f);
        entries_.emplace(pos, resource(), f, value);
        mark_field(f);
    }

    void
    fields::insert_borrowed(std::string_view name, std::string_view value)
    {
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            insert_borrowed(f, value);
            return;
        }
        auto const stored = store_name(name);
        entry e(stored, value, borrow_value_t {});
        entries_.insert(insert_position(e.name_string()), std::move(e));
    }

    void
    fields::insert_borrowed(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            insert_borrowed(std::string_view(field_name(f)), value);
            return;
        }
        auto pos = insert_position(f);
        entries_.emplace(pos, f, value, borrow_value_t {});
        mark_field(f);
    }

    void
    fields::set_borrowed(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            set(std::string_view(field_name(f)), value);
            return;
        }
        if (!has_field(f))
        {
            entries_.emplace_back(f, value, borrow_value_t {});
            mark_field(f);
            return;
        }
        auto it = entries_.begin();
        for (auto last = entries_.end(); it != last; ++it)
        {
            if (it->field_ == f)
            {
                break;
            }
        }
        if (it == entries_.end())
        {
            entries_.emplace_back(f, value, borrow_value_t {});
            mark_field(f);
            return;
        }
        it->value_text = value_variant { std::in_place_type<std::string_view>, value };
        auto write = it + 1;
        for (auto cur = write, last = entries_.end(); cur != last; ++cur)
        {
            if (cur->field_ == f)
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
    fields::materialize_borrowed_values()
    {
        auto* mr = resource();
        for (auto& e : entries_)
        {
            e.materialize_value(mr);
        }
    }

    std::pmr::string*
    fields::begin_header(std::string_view name)
    {
        // 标准头名走枚举快路径：插入位置只比较 field_ 整数，并直接在目标位置就地
        // 构造 entry，省掉逐条 iequals 扫描与临时 entry 的移动。
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            auto pos = insert_position(f);
            auto inserted = entries_.emplace(pos, resource(), f, std::string_view {});
            mark_field(f);
            return &inserted->mutable_value(resource());
        }
        auto const stored = store_name(name);
        entry e(resource(), stored, {});
        return &entries_.insert(insert_position(e.name_string()), std::move(e))->mutable_value(resource());
    }

    void
    fields::set(std::string_view name, std::string_view value)
    {
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            set(f, value);
            return;
        }
        auto it = entries_.begin();
        for (auto last = entries_.end(); it != last; ++it)
        {
            if (it->field_ == httplib::http::field::unknown && httplib::util::iequals(it->name_string(), name))
            {
                break;
            }
        }

        if (it == entries_.end())
        {
            // 先存入名字池并构造条目再追加：name/value 可能指向本集合内部，
            // push_back 扩容会使其失效。
            auto const stored = store_name(name);
            entry e(resource(), stored, value);
            entries_.push_back(std::move(e));
            return;
        }

        // 原地覆盖：丢弃后续同名字段，保留首个条目的位置与名字，只替换值。
        // 先完成赋值再删重复项，因此 value 可以指向本集合内部的任意旧值（含自身缓冲）。
        assign_value(resource(), it->value_text, value);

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
    fields::set(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            set(std::string_view(field_name(f)), value);
            return;
        }
        if (!has_field(f))
        {
            entries_.emplace_back(resource(), f, value);
            mark_field(f);
            return;
        }
        auto it = entries_.begin();
        for (auto last = entries_.end(); it != last; ++it)
        {
            if (it->field_ == f)
            {
                break;
            }
        }

        if (it == entries_.end())
        {
            entries_.emplace_back(resource(), f, value);
            mark_field(f);
            return;
        }

        assign_value(resource(), it->value_text, value);

        auto write = it + 1;
        for (auto cur = write, last = entries_.end(); cur != last; ++cur)
        {
            if (cur->field_ == f)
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
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            erase(f);
            return;
        }
        // 先复制 key：name 可能指向集合内即将被删掉的旧值。
        std::string key(name.data(), name.size());
        erase_impl(key);
    }

    void
    fields::erase(httplib::http::field f)
    {
        if (f == httplib::http::field::unknown)
        {
            erase(std::string_view(field_name(f)));
            return;
        }
        if (!has_field(f))
        {
            return;
        }
        for (auto it = entries_.begin(); it != entries_.end();)
        {
            if (it->field_ == f)
            {
                it = entries_.erase(it);
            }
            else
            {
                ++it;
            }
        }
        unmark_field(f);
    }

    void
    fields::clear() noexcept
    {
        entries_.clear();
        name_pool_.clear();
        present_.fill(0);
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
        present_.fill(0);
        entries_.reserve(other.entries_.size());
        for (auto const& e : other.entries_)
        {
            if (e.field_ != httplib::http::field::unknown)
            {
                entries_.emplace_back(mr, e.field_, e.value());
            }
            else
            {
                entries_.emplace_back(mr, store_name(e.name_string()), e.value());
            }
            mark_field(e.field_);
        }
    }

    void
    fields::rebase_names(char const* old, std::size_t old_size, char const* now) noexcept
    {
        if (now == old || old == nullptr || old_size == 0 || entries_.empty())
        {
            return;
        }
        auto const* const old_end = old + old_size;
        for (auto& e : entries_)
        {
            if (e.name_.data() >= old && e.name_.data() < old_end)
            {
                e.name_ = std::string_view(now + (e.name_.data() - old), e.name_.size());
            }
        }
    }

    std::string_view
    fields::store_name(std::string_view n)
    {
        if (n.empty())
        {
            return {};
        }
        auto const* const old = name_pool_.data();
        auto const old_size = name_pool_.size();
        // name 可能指向名字池内部；扩容前先快照，避免 append 使来源失效。
        std::string tmp;
        if (old != nullptr && n.data() >= old && n.data() < old + old_size)
        {
            tmp.assign(n.data(), n.size());
            n = tmp;
        }
        name_pool_.append(n.data(), n.size());
        rebase_names(old, old_size, name_pool_.data());
        return { name_pool_.data() + old_size, n.size() };
    }

    void
    fields::assign_borrowed_headers(borrowed_header const* headers, std::size_t count)
    {
        entries_.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            auto const& h = headers[i];
            if (h.field != httplib::http::field::unknown)
            {
                entries_.emplace_back(h.field, h.value, borrow_value_t {});
                mark_field(h.field);
            }
            else
            {
                entries_.emplace_back(store_name(h.name), h.value, borrow_value_t {});
            }
        }
    }
} // namespace httplib::http
