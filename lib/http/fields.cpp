#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <cstring>
#include <new>

namespace httplib::http
{
    namespace
    {
        void
        assign_value(std::pmr::string& buf, std::string_view v)
        {
            if (v.empty())
            {
                buf.clear();
                return;
            }
            auto const* const src = v.data();
            auto const* const begin = buf.data();
            auto const* const end = begin + buf.size() + 1;
            bool const self_alias = !v.empty() && src >= begin && src < end;
            if (self_alias)
            {
                std::pmr::string tmp(v.data(), v.size(), buf.get_allocator());
                buf = std::move(tmp);
            }
            else
            {
                buf.assign(v.data(), v.size());
            }
        }

        std::pmr::memory_resource*
        resolve_resource(std::pmr::memory_resource* r) noexcept
        {
            return r ? r : std::pmr::get_default_resource();
        }
    } // namespace

    // ---- fields::entry ----

    fields::entry::owned_fields::owned_fields(std::pmr::memory_resource* mr, std::string_view n, std::string_view v)
        : name(mr)
        , value(mr)
    {
        if (!n.empty())
        {
            name.assign(n.data(), n.size());
        }
        if (!v.empty())
        {
            value.assign(v.data(), v.size());
        }
    }

    fields::entry::entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view n, std::string_view v)
        : field_(f)
    {
        auto const name = field_ == httplib::http::field::unknown ? n : std::string_view {};
        ::new (static_cast<void*>(&storage_.owned)) owned_fields(mr, name, v);
    }

    fields::entry::entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view v) : field_(f)
    {
        ::new (static_cast<void*>(&storage_.owned)) owned_fields(mr, std::string_view {}, v);
    }

    fields::entry::entry(std::pmr::memory_resource* mr,
                         httplib::http::field f,
                         std::string_view n,
                         std::string_view v,
                         view_tag)
        : field_(f)
        , view_(true)
    {
        (void)mr;
        ::new (static_cast<void*>(&storage_.view)) view_fields { n, v };
    }

    fields::entry::entry(entry&& other) noexcept : field_(other.field_), view_(other.view_)
    {
        if (view_)
        {
            ::new (static_cast<void*>(&storage_.view)) view_fields(other.storage_.view);
        }
        else
        {
            ::new (static_cast<void*>(&storage_.owned)) owned_fields(std::move(other.storage_.owned));
        }
    }

    fields::entry&
    fields::entry::operator=(entry&& other) noexcept
    {
        if (this != &other)
        {
            this->~entry();
            ::new (static_cast<void*>(this)) entry(std::move(other));
        }
        return *this;
    }

    fields::entry::~entry()
    {
        if (view_)
        {
            storage_.view.~view_fields();
        }
        else
        {
            storage_.owned.~owned_fields();
        }
    }

    void
    fields::entry::materialize(std::pmr::memory_resource* mr)
    {
        if (!view_)
        {
            return;
        }
        auto const n = storage_.view.name;
        auto const v = storage_.view.value;
        auto const name = field_ == httplib::http::field::unknown ? n : std::string_view {};
        // 先构造自有字符串再销毁视图：分配失败时视图仍完整，析构不会访问已结束生命
        // 周期的联合成员。
        owned_fields owned(mr, name, v);
        storage_.view.~view_fields();
        ::new (static_cast<void*>(&storage_.owned)) owned_fields(std::move(owned));
        view_ = false;
    }

    // ---- fields::owned_block ----

    fields::owned_block::owned_block(std::pmr::memory_resource* resource) noexcept : resource_(resource) {}

    fields::owned_block::~owned_block() { reset(); }

    fields::owned_block::owned_block(owned_block&& other) noexcept
        : resource_(other.resource_)
        , data_(other.data_)
        , capacity_(other.capacity_)
    {
        other.data_ = nullptr;
        other.capacity_ = 0;
    }

    fields::owned_block&
    fields::owned_block::operator=(owned_block&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            resource_ = other.resource_;
            data_ = other.data_;
            capacity_ = other.capacity_;
            other.data_ = nullptr;
            other.capacity_ = 0;
        }
        return *this;
    }

    void
    fields::owned_block::reset() noexcept
    {
        if (data_)
        {
            resource_->deallocate(data_, capacity_, alignof(char));
        }
        data_ = nullptr;
        capacity_ = 0;
    }

    char const*
    fields::owned_block::assign(char const* data, std::size_t len)
    {
        if (len > capacity_)
        {
            // 容量按 2 倍增长，长连接上头部长度稳定后不再重新分配。
            std::size_t next = capacity_ == 0 ? len : capacity_ * 2;
            if (next < len)
            {
                next = len;
            }
            auto* next_data = static_cast<char*>(resource_->allocate(next, alignof(char)));
            if (data_)
            {
                resource_->deallocate(data_, capacity_, alignof(char));
            }
            data_ = next_data;
            capacity_ = next;
        }
        if (len != 0)
        {
            std::memcpy(data_, data, len);
        }
        return data_;
    }

    // ---- fields ----

    fields::fields() : block_(std::pmr::get_default_resource()) {}

    fields::fields(allocator_type alloc) : block_(resolve_resource(alloc.resource())), entries_(alloc) {}

    fields::fields(fields const& other)
        : block_(resolve_resource(other.entries_.get_allocator().resource()))
        , entries_(other.entries_.get_allocator())
    {
        copy_entries(other);
    }

    fields::fields(fields&& other) noexcept
        : block_(std::move(other.block_))
        , entries_(std::move(other.entries_))
        , view_mode_(other.view_mode_)
    {
        present_ = other.present_;
        other.present_.fill(0);
        other.view_mode_ = false;
    }

    fields&
    fields::operator=(fields const& other)
    {
        if (this != &other)
        {
            view_mode_ = false;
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
            // 先按当前块销毁本集合条目（视图可能指向旧块），再按资源是否一致决定
            // 是否接管对方的头部块：资源一致时转移块地址，视图条目与调用方
            // string_view 在新集合中依然有效。
            view_mode_ = false;
            entries_.clear();
            if (entries_.get_allocator() == other.entries_.get_allocator())
            {
                block_ = std::move(other.block_);
                entries_ = std::move(other.entries_);
                present_ = other.present_;
                view_mode_ = other.view_mode_;
                other.present_.fill(0);
            }
            else
            {
                // 分配器不传播且资源不同：逐项复制到本集合的资源上，保留本集合的
                // resource 与块；对方继承块的所有权随其析构归还。
                copy_entries(other);
                other.entries_.clear();
                other.present_.fill(0);
            }
            other.view_mode_ = false;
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
        materialize();
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            insert(f, value);
            return;
        }
        insert_unknown(name, value);
    }

    void
    fields::insert(httplib::http::field f, std::string_view value)
    {
        materialize();
        if (f == httplib::http::field::unknown)
        {
            insert_unknown(std::string_view(field_name(f)), value);
            return;
        }
        auto pos = insert_position(f);
        entries_.emplace(pos, resource(), f, value);
        mark_field(f);
    }

    void
    fields::insert_unknown(std::string_view name, std::string_view value)
    {
        materialize();
        entry e(resource(), httplib::http::field::unknown, name, value);
        entries_.insert(insert_position(e.name_string()), std::move(e));
    }

    char const*
    fields::begin_view_block(char const* data, std::size_t len, std::size_t reserve_entries)
    {
        entries_.clear();
        present_.fill(0);
        view_mode_ = true;
        if (reserve_entries > entries_.capacity())
        {
            entries_.reserve(reserve_entries);
        }
        return block_.assign(data, len);
    }

    void
    fields::insert_view(httplib::http::field f, std::string_view name, std::string_view value)
    {
        assert(view_mode_);
        auto pos = f != httplib::http::field::unknown ? insert_position(f) : insert_position(name);
        entries_.emplace(pos, resource(), f, name, value, view_tag {});
        mark_field(f);
    }

    void
    fields::materialize()
    {
        if (!view_mode_)
        {
            return;
        }
        auto* const mr = resource();
        for (auto& e : entries_)
        {
            e.materialize(mr);
        }
        view_mode_ = false;
    }

    std::pmr::string*
    fields::begin_header(std::string_view name)
    {
        materialize();
        // 标准头名走枚举快路径：插入位置只比较 field_ 整数，并直接在目标位置就地
        // 构造 entry，省掉逐条 iequals 扫描与临时 entry 的移动。
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            auto pos = insert_position(f);
            auto inserted = entries_.emplace(pos, resource(), f, std::string_view {});
            mark_field(f);
            return &inserted->mutable_value();
        }
        entry e(resource(), httplib::http::field::unknown, name, std::string_view {});
        return &entries_.insert(insert_position(e.name_string()), std::move(e))->mutable_value();
    }

    void
    fields::set(std::string_view name, std::string_view value)
    {
        materialize();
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
            // 先构造条目再追加：name/value 可能指向本集合内部，push_back 扩容会使其失效。
            entry e(resource(), httplib::http::field::unknown, name, value);
            entries_.push_back(std::move(e));
            return;
        }

        // 原地覆盖：丢弃后续同名字段，保留首个条目的位置与名字，只替换值。
        // 先完成赋值再删重复项，因此 value 可以指向本集合内部的任意旧值（含自身缓冲）。
        assign_value(it->storage_.owned.value, value);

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
        materialize();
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

        assign_value(it->storage_.owned.value, value);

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
        materialize();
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
        materialize();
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
        present_.fill(0);
        view_mode_ = false;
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
            entries_.emplace_back(mr, e.field_, e.name_string(), e.value());
            mark_field(e.field_);
        }
    }
} // namespace httplib::http
