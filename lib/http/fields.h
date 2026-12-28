#pragma once
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace httplib::http
{
    /// 字段集合的分配器：resource 非空时从请求级 arena 分配，空时退回
    /// std::allocator（客户端等没有 arena 的路径保持普通堆行为）。
    template <class T>
    class allocator
    {
      public:
        using value_type = T;
        using pointer = T*;
        using const_pointer = T const*;
        using void_pointer = void*;
        using const_void_pointer = void const*;
        using size_type = std::size_t;
        using difference_type = std::ptrdiff_t;
        using propagate_on_container_copy_assignment = std::false_type;
        using propagate_on_container_move_assignment = std::false_type;
        using propagate_on_container_swap = std::false_type;
        using is_always_equal = std::false_type;

        template <class U>
        struct rebind
        {
            using other = allocator<U>;
        };

        allocator() noexcept = default;
        explicit allocator(std::pmr::memory_resource* resource) noexcept : resource_(resource) {}

        allocator(allocator const&) noexcept = default;
        allocator(allocator&&) noexcept = default;
        allocator& operator=(allocator const&) noexcept = default;
        allocator& operator=(allocator&&) noexcept = default;

        template <class U>
        allocator(allocator<U> const& other) noexcept : resource_(other.resource())
        {
        }

        /// 拷贝时保留同一个 resource：不能用 polymorphic_allocator（它的
        /// select_on_container_copy_construction 会把 resource 重置成默认堆）。
        allocator
        select_on_container_copy_construction() const noexcept
        {
            return *this;
        }

        T*
        allocate(std::size_t n)
        {
            if (resource_)
            {
                return static_cast<T*>(resource_->allocate(sizeof(T) * n, alignof(T)));
            }
            return std::allocator<T> {}.allocate(n);
        }

        void
        deallocate(T* p, std::size_t n) noexcept
        {
            if (resource_)
            {
                resource_->deallocate(p, sizeof(T) * n, alignof(T));
                return;
            }
            std::allocator<T> {}.deallocate(p, n);
        }

        std::pmr::memory_resource*
        resource() const noexcept
        {
            return resource_;
        }

        friend bool
        operator==(allocator const& lhs, allocator const& rhs) noexcept
        {
            return lhs.resource_ == rhs.resource_;
        }

        friend bool
        operator!=(allocator const& lhs, allocator const& rhs) noexcept
        {
            return !(lhs == rhs);
        }

      private:
        std::pmr::memory_resource* resource_ = nullptr;
    };

    /// 私有 HTTP 头字段集合：按线序保存（重复字段相邻），大小写不敏感匹配。
    /// 语义与原先使用的 Beast basic_fields 一致，但不再依赖 Beast，并允许字段
    /// 存储与值字符串统一落在外部分配的 arena 上。实现见 fields.cpp。
    class fields
    {
      public:
        using allocator_type = allocator<char>;

        struct entry
        {
            // 标准头名指向静态字面量，未知头名落在 arena 上，避免每个头都为名字分配。
            std::variant<std::string_view, std::pmr::string> name_;
            std::pmr::string value_text;

            entry(std::pmr::memory_resource* mr, std::string_view n, std::string_view v);

            entry(entry const&) = delete;
            entry& operator=(entry const&) = delete;
            entry(entry&&) noexcept = default;
            entry& operator=(entry&&) noexcept = default;

            std::string_view name_string() const noexcept;
            std::string_view value() const noexcept;
        };

        using entries_type = std::vector<entry, allocator<entry>>;
        using const_iterator = entries_type::const_iterator;

        fields();
        explicit fields(allocator_type alloc);

        fields(fields const& other);
        fields(fields&& other) noexcept;
        fields& operator=(fields const& other);
        fields& operator=(fields&& other);
        ~fields();

        allocator_type get_allocator() const noexcept;
        std::pmr::memory_resource* resource() const noexcept;

        const_iterator begin() const noexcept;
        const_iterator end() const noexcept;
        std::size_t size() const noexcept;
        bool empty() const noexcept;

        const_iterator find(std::string_view name) const noexcept;
        std::pair<const_iterator, const_iterator> equal_range(std::string_view name) const noexcept;
        std::size_t count(std::string_view name) const noexcept;

        std::string_view operator[](std::string_view name) const noexcept;
        std::string_view at(std::string_view name) const;

        /// 追加一个字段；遵循「同名字段相邻」语义：插入到同名组的末尾，
        /// 没有同名字段时追加到集合末尾。
        void insert(std::string_view name, std::string_view value);

        /// 流式写入一个字段：在同名组末尾插入空值 entry，返回其值缓冲供逐块追加。
        /// 指针仅在下一次修改本集合（begin_header / insert / set / erase / clear）前有效。
        std::pmr::string*
        begin_header(std::string_view name);

        /// 覆盖写入：丢弃同名字段的全部旧值，只保留首个同名字段并在原位替换其值
        /// （保留它在集合中的位置）。value 可以指向集合内部的旧值。
        void set(std::string_view name, std::string_view value);

        void erase(std::string_view name);
        void clear() noexcept;

      private:
        entries_type::iterator insert_position(std::string_view name);
        void erase_impl(std::string_view name);
        void copy_entries(fields const& other);

        entries_type entries_;
    };
} // namespace httplib::http
