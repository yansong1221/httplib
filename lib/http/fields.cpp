#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <new>
#include <variant>

namespace httplib::http
{
    namespace
    {
        using name_variant = std::variant<std::string_view, std::pmr::string>;
        using value_variant = std::variant<std::string_view, std::pmr::string>;

        name_variant
        make_name(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view n)
        {
            // 标准头名直接使用公共字段表的静态字面量，省掉每头的名字分配与复制。
            if (f != httplib::http::field::unknown)
            {
                return name_variant { std::in_place_type<std::string_view>, field_name(f) };
            }
            return name_variant { std::in_place_type<std::pmr::string>, n.data(), n.size(), mr };
        }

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

    fields::entry::entry(std::pmr::memory_resource* mr, std::string_view n, std::string_view v)
        : field_(httplib::http::field_from_name(n))
        , name_(make_name(mr, field_, n))
        , value_text(std::in_place_type<std::pmr::string>, v.data(), v.size(), mr)
    {
    }

    fields::entry::entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view v)
        : field_(f)
        , name_(std::in_place_type<std::string_view>, field_name(f))
        , value_text(std::in_place_type<std::pmr::string>, v.data(), v.size(), mr)
    {
    }

    fields::entry::entry(std::pmr::memory_resource* mr, std::string_view n, std::string_view v, borrow_value_t)
        : field_(httplib::http::field_from_name(n))
        , name_(make_name(mr, field_, n))
        , value_text(std::in_place_type<std::string_view>, v)
    {
    }

    fields::entry::entry(httplib::http::field f, std::string_view v, borrow_value_t)
        : field_(f)
        , name_(std::in_place_type<std::string_view>, field_name(f))
        , value_text(std::in_place_type<std::string_view>, v)
    {
    }

    fields::fields()
    {
        data_ = inline_entries_.data();
    }

    fields::fields(allocator_type alloc) : resource_(alloc.resource())
    {
        data_ = inline_entries_.data();
    }

    fields::fields(fields const& other) : resource_(other.resource_)
    {
        data_ = inline_entries_.data();
        copy_entries(other);
    }

    fields::fields(fields&& other) noexcept : resource_(other.resource_)
    {
        if (other.data_ == other.inline_entries_.data())
        {
            data_ = inline_entries_.data();
            for (std::size_t i = 0; i < other.size_; ++i)
            {
                data_[i] = std::move(other.data_[i]);
            }
            size_ = other.size_;
        }
        else
        {
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = other.inline_entries_.data();
            other.size_ = 0;
            other.capacity_ = inline_capacity;
        }
        present_ = other.present_;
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
        if (this == &other)
        {
            return *this;
        }
        if (resource_ == other.resource_)
        {
            clear();
            release_heap();
            if (other.data_ != other.inline_entries_.data())
            {
                data_ = other.data_;
                size_ = other.size_;
                capacity_ = other.capacity_;
                other.data_ = other.inline_entries_.data();
                other.size_ = 0;
                other.capacity_ = inline_capacity;
            }
            else
            {
                data_ = inline_entries_.data();
                capacity_ = inline_capacity;
                for (std::size_t i = 0; i < other.size_; ++i)
                {
                    data_[i] = std::move(other.data_[i]);
                }
                size_ = other.size_;
            }
            present_ = other.present_;
            other.present_.fill(0);
        }
        else
        {
            // 分配器不传播且资源不同：逐项复制到本集合的资源上，保留本集合的 resource。
            clear();
            copy_entries(other);
            other.clear();
        }
        return *this;
    }

    fields::~fields()
    {
        destroy_entries();
        release_heap();
    }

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
        return data_;
    }

    fields::const_iterator
    fields::end() const noexcept
    {
        return data_ + size_;
    }

    std::size_t
    fields::size() const noexcept
    {
        return size_;
    }

    bool
    fields::empty() const noexcept
    {
        return size_ == 0;
    }

    fields::const_iterator
    fields::find(std::string_view name) const noexcept
    {
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            return find(f);
        }
        for (std::size_t i = 0; i < size_; ++i)
        {
            if (data_[i].field_ == httplib::http::field::unknown && httplib::util::iequals(data_[i].name_string(), name))
            {
                return data_ + i;
            }
        }
        return end();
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
            return end();
        }
        for (std::size_t i = 0; i < size_; ++i)
        {
            if (data_[i].field_ == f)
            {
                return data_ + i;
            }
        }
        return end();
    }

    std::pair<fields::const_iterator, fields::const_iterator>
    fields::equal_range(std::string_view name) const noexcept
    {
        auto first = find(name);
        if (first == end())
        {
            return { first, first };
        }
        auto last = first + 1;
        while (last != end() && httplib::util::iequals(last->name_string(), name))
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
        for (std::size_t i = 0; i < size_; ++i)
        {
            if (data_[i].field_ == httplib::http::field::unknown && httplib::util::iequals(data_[i].name_string(), name))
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
        for (std::size_t i = 0; i < size_; ++i)
        {
            if (data_[i].field_ == f)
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
        return it == end() ? std::string_view {} : it->value();
    }

    std::string_view
    fields::operator[](httplib::http::field f) const noexcept
    {
        auto it = find(f);
        return it == end() ? std::string_view {} : it->value();
    }

    std::string_view
    fields::at(std::string_view name) const
    {
        auto it = find(name);
        if (it == end())
        {
            throw std::out_of_range("httplib::fields: field not found");
        }
        return it->value();
    }

    std::string_view
    fields::at(httplib::http::field f) const
    {
        auto it = find(f);
        if (it == end())
        {
            throw std::out_of_range("httplib::fields: field not found");
        }
        return it->value();
    }

    std::size_t
    fields::insert_position(std::string_view name) const
    {
        auto pos = size_;
        for (std::size_t i = 0; i < size_; ++i)
        {
            if (httplib::util::iequals(data_[i].name_string(), name))
            {
                pos = i + 1;
            }
        }
        return pos;
    }

    std::size_t
    fields::insert_position(httplib::http::field f) const
    {
        if (f == httplib::http::field::unknown)
        {
            return insert_position(std::string_view(field_name(f)));
        }
        if (!has_field(f))
        {
            return size_;
        }
        // 同名字段相邻：找到首个后越过整组即可（插入点即组尾）。
        std::size_t i = 0;
        for (; i < size_; ++i)
        {
            if (data_[i].field_ == f)
            {
                break;
            }
        }
        if (i == size_)
        {
            return size_;
        }
        auto pos = i + 1;
        while (pos < size_ && data_[pos].field_ == f)
        {
            ++pos;
        }
        return pos;
    }

    void
    fields::destroy_entries() noexcept
    {
        // 槽位始终处于已构造状态，赋空 entry 即释放持有的 pmr::string 并复位 variant。
        for (std::size_t i = 0; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = 0;
    }

    void
    fields::release_heap() noexcept
    {
        if (data_ == inline_entries_.data())
        {
            return;
        }
        allocator<entry> alloc(resource_);
        for (std::size_t i = 0; i < capacity_; ++i)
        {
            data_[i].~entry();
        }
        alloc.deallocate(data_, capacity_);
        data_ = inline_entries_.data();
        capacity_ = inline_capacity;
    }

    void
    fields::grow()
    {
        auto const new_capacity = capacity_ * 2;
        allocator<entry> alloc(resource_);
        auto* p = alloc.allocate(new_capacity);
        std::size_t constructed = 0;
        try
        {
            for (; constructed < new_capacity; ++constructed)
            {
                ::new (static_cast<void*>(p + constructed)) entry();
            }
            for (std::size_t i = 0; i < size_; ++i)
            {
                p[i] = std::move(data_[i]);
            }
        }
        catch (...)
        {
            for (std::size_t i = 0; i < constructed; ++i)
            {
                p[i].~entry();
            }
            alloc.deallocate(p, new_capacity);
            throw;
        }
        destroy_entries();
        release_heap();
        data_ = p;
        capacity_ = new_capacity;
    }

    void
    fields::insert_at(std::size_t pos, entry e)
    {
        if (size_ == capacity_)
        {
            grow();
        }
        for (std::size_t i = size_; i > pos; --i)
        {
            data_[i] = std::move(data_[i - 1]);
        }
        data_[pos] = std::move(e);
        ++size_;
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
        entry e(resource(), name, value);
        insert_at(insert_position(e.name_string()), std::move(e));
    }

    void
    fields::insert(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            insert(std::string_view(field_name(f)), value);
            return;
        }
        entry e(resource(), f, value);
        insert_at(insert_position(f), std::move(e));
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
        entry e(resource(), name, value, borrow_value_t {});
        insert_at(insert_position(e.name_string()), std::move(e));
    }

    void
    fields::insert_borrowed(httplib::http::field f, std::string_view value)
    {
        if (f == httplib::http::field::unknown)
        {
            insert_borrowed(std::string_view(field_name(f)), value);
            return;
        }
        insert_at(insert_position(f), entry(f, value, borrow_value_t {}));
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
            insert_at(size_, entry(f, value, borrow_value_t {}));
            mark_field(f);
            return;
        }
        std::size_t first = 0;
        for (; first < size_; ++first)
        {
            if (data_[first].field_ == f)
            {
                break;
            }
        }
        if (first == size_)
        {
            insert_at(size_, entry(f, value, borrow_value_t {}));
            mark_field(f);
            return;
        }
        data_[first].value_text = value_variant { std::in_place_type<std::string_view>, value };

        // 原地压缩后续同名字段；保留首个条目及其在集合中的位置。
        auto write = first + 1;
        for (std::size_t cur = write; cur < size_; ++cur)
        {
            if (data_[cur].field_ == f)
            {
                continue;
            }
            if (cur != write)
            {
                data_[write] = std::move(data_[cur]);
            }
            ++write;
        }
        for (std::size_t i = write; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = write;
    }

    void
    fields::materialize_borrowed_values()
    {
        auto* mr = resource();
        for (std::size_t i = 0; i < size_; ++i)
        {
            data_[i].materialize_value(mr);
        }
    }

    std::pmr::string*
    fields::begin_header(std::string_view name)
    {
        // 标准头名走枚举快路径：插入位置只比较 field_ 整数，并直接就地构造 entry，
        // 省掉逐条 iequals 扫描与临时 entry 的移动。
        auto const f = httplib::http::field_from_name(name);
        if (f != httplib::http::field::unknown)
        {
            auto pos = insert_position(f);
            insert_at(pos, entry(resource(), f, std::string_view {}));
            mark_field(f);
            return &data_[pos].mutable_value(resource());
        }
        entry e(resource(), name, {});
        auto const pos = insert_position(e.name_string());
        insert_at(pos, std::move(e));
        return &data_[pos].mutable_value(resource());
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
        std::size_t first = 0;
        for (; first < size_; ++first)
        {
            if (data_[first].field_ == httplib::http::field::unknown
                && httplib::util::iequals(data_[first].name_string(), name))
            {
                break;
            }
        }
        if (first == size_)
        {
            // 先构造条目再插入：扩容会移动已有条目，name/value 可能指向内部旧值。
            entry e(resource(), name, value);
            insert_at(size_, std::move(e));
            return;
        }

        // 原地覆盖：丢弃后续同名字段，保留首个条目的位置与名字，只替换值。
        // 先完成赋值再删重复项，因此 value 可以指向本集合内部的任意旧值（含自身缓冲）。
        assign_value(resource(), data_[first].value_text, value);

        auto const key = data_[first].name_string();
        auto write = first + 1;
        for (std::size_t cur = write; cur < size_; ++cur)
        {
            if (httplib::util::iequals(data_[cur].name_string(), key))
            {
                continue;
            }
            if (cur != write)
            {
                data_[write] = std::move(data_[cur]);
            }
            ++write;
        }
        for (std::size_t i = write; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = write;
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
            insert_at(size_, entry(resource(), f, value));
            mark_field(f);
            return;
        }
        std::size_t first = 0;
        for (; first < size_; ++first)
        {
            if (data_[first].field_ == f)
            {
                break;
            }
        }
        if (first == size_)
        {
            insert_at(size_, entry(resource(), f, value));
            mark_field(f);
            return;
        }

        assign_value(resource(), data_[first].value_text, value);

        auto write = first + 1;
        for (std::size_t cur = write; cur < size_; ++cur)
        {
            if (data_[cur].field_ == f)
            {
                continue;
            }
            if (cur != write)
            {
                data_[write] = std::move(data_[cur]);
            }
            ++write;
        }
        for (std::size_t i = write; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = write;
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
        auto write = std::size_t { 0 };
        for (std::size_t cur = 0; cur < size_; ++cur)
        {
            if (data_[cur].field_ == f)
            {
                continue;
            }
            if (cur != write)
            {
                data_[write] = std::move(data_[cur]);
            }
            ++write;
        }
        for (std::size_t i = write; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = write;
        unmark_field(f);
    }

    void
    fields::clear() noexcept
    {
        destroy_entries();
        present_.fill(0);
    }

    void
    fields::erase_impl(std::string_view name)
    {
        auto write = std::size_t { 0 };
        for (std::size_t cur = 0; cur < size_; ++cur)
        {
            if (httplib::util::iequals(data_[cur].name_string(), name))
            {
                continue;
            }
            if (cur != write)
            {
                data_[write] = std::move(data_[cur]);
            }
            ++write;
        }
        for (std::size_t i = write; i < size_; ++i)
        {
            data_[i] = entry {};
        }
        size_ = write;
    }

    void
    fields::copy_entries(fields const& other)
    {
        auto* mr = resource();
        while (capacity_ < other.size_)
        {
            grow();
        }
        for (std::size_t i = 0; i < other.size_; ++i)
        {
            auto const& e = other.data_[i];
            data_[size_] = entry(mr, e.name_string(), e.value());
            mark_field(e.field_);
            ++size_;
        }
    }
} // namespace httplib::http
