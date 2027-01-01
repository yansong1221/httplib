#pragma once
#include "httplib/http/enums.hpp"
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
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

        /// 标记条目为「只读视图」构造：名字/值指向 fields 的头部块，不复制字符串。
        struct view_tag
        {
        };

        /// 字段条目：自有（拥有 name/value 字符串）与只读视图（指向 fields::block_）
        /// 两种形态共用一个存储联合，避免给自有模式平白增加视图成员的开销。
        ///
        /// 服务端请求头解析使用「整块复制 + 只读视图」形态：头部整段字节一次 copy
        /// 进 block_，条目的视图只保存指向 block_ 的 string_view。首次写入
        /// （set/insert/erase/begin_header）会经 materialize() 把全部视图物化为
        /// 自有字符串；只读查询与遍历不触发复制。
        struct entry
        {
            struct owned_fields
            {
                std::pmr::string name;
                std::pmr::string value;

                owned_fields(std::pmr::memory_resource* mr, std::string_view n, std::string_view v);
                owned_fields(owned_fields const&) = delete;
                owned_fields& operator=(owned_fields const&) = delete;
                owned_fields(owned_fields&&) noexcept = default;
                owned_fields& operator=(owned_fields&&) noexcept = default;
                ~owned_fields() = default;
            };

            struct view_fields
            {
                std::string_view name;
                std::string_view value;
            };

            union storage_type
            {
                owned_fields owned;
                view_fields view;

                storage_type() noexcept {}
                ~storage_type() {}
            };

            // 标准头字段的枚举标签；未知头为 unknown，靠名字做大小写不敏感比较。
            // 标准头之间的查找/覆盖/删除只比较这个整数，免去逐条 iequals。
            httplib::http::field field_ = httplib::http::field::unknown;
            storage_type storage_;
            bool view_ = false;

            /// 已知字段枚举与原始名字/值：标准头忽略 n，未知头把名字复制进 owned.name。
            entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view n, std::string_view v);
            /// 已知标准字段枚举构造（名字来自 field_name）。
            entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view v);
            /// 只读视图构造：name/value 必须指向 fields 的头部块。
            entry(std::pmr::memory_resource* mr,
                  httplib::http::field f,
                  std::string_view n,
                  std::string_view v,
                  view_tag);

            entry(entry const&) = delete;
            entry& operator=(entry const&) = delete;
            entry(entry&& other) noexcept;
            entry& operator=(entry&& other) noexcept;
            ~entry();

            /// 把视图条目就地物化为自有字符串（已自有时为空操作）。
            void materialize(std::pmr::memory_resource* mr);

            std::string_view
            name_string() const noexcept
            {
                if (field_ != httplib::http::field::unknown)
                {
                    return field_name(field_);
                }
                return view_ ? storage_.view.name : std::string_view(storage_.owned.name);
            }

            std::string_view
            value() const noexcept
            {
                return view_ ? storage_.view.value : std::string_view(storage_.owned.value);
            }

            /// 值缓冲供 begin_header 流式追加写入。
            std::pmr::string&
            mutable_value() noexcept
            {
                assert(!view_);
                return storage_.owned.value;
            }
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
        const_iterator find(httplib::http::field f) const noexcept;
        std::pair<const_iterator, const_iterator> equal_range(std::string_view name) const noexcept;
        std::size_t count(std::string_view name) const noexcept;
        std::size_t count(httplib::http::field f) const noexcept;

        std::string_view operator[](std::string_view name) const noexcept;
        std::string_view operator[](httplib::http::field f) const noexcept;
        std::string_view at(std::string_view name) const;
        std::string_view at(httplib::http::field f) const;

        /// 追加一个字段；遵循「同名字段相邻」语义：插入到同名组的末尾，
        /// 没有同名字段时追加到集合末尾。字段名与值都会复制到本集合自有内存。
        void insert(std::string_view name, std::string_view value);
        void insert(httplib::http::field f, std::string_view value);
        /// 追加一个已知为未知头的字段，跳过字段表查找（名字和值仍复制到自有内存）。
        void insert_unknown(std::string_view name, std::string_view value);

        /// 把 [data, data + len) 整体复制为集合自有的头部块并清空现有字段，进入
        /// 只读视图模式。返回块基址；后续 insert_view 的视图必须指向该块。
        char const* begin_view_block(char const* data, std::size_t len, std::size_t reserve_entries = 0);

        /// 视图模式追加字段（仍保持同名字段相邻归组）；name/value 必须指向当前视图块。
        void insert_view(httplib::http::field f, std::string_view name, std::string_view value);

        /// 把视图条目全部物化为自有字符串（写操作前的冷路径）；块存储保持有效。
        void materialize();

        /// 流式写入一个字段：在同名组末尾插入空值 entry，返回其值缓冲供逐块追加。
        /// 指针仅在下一次修改本集合（begin_header / insert / set / erase / clear）前有效。
        std::pmr::string* begin_header(std::string_view name);

        /// 覆盖写入：丢弃同名字段的全部旧值，只保留首个同名字段并在原位替换其值
        /// （保留它在集合中的位置）。value 可以指向集合内部的旧值。
        void set(std::string_view name, std::string_view value);
        void set(httplib::http::field f, std::string_view value);

        void erase(std::string_view name);
        void erase(httplib::http::field f);
        void clear() noexcept;

      private:
        /// 标准字段枚举的取值个数（用于按位索引存在性位图）。
        static constexpr std::size_t field_enum_count = []() constexpr
        {
            std::size_t n = 0;
#define HTTPLIB_FIELD_COUNT_ONE(N, V, S) ++n;
            HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_COUNT_ONE)
#undef HTTPLIB_FIELD_COUNT_ONE
            return n;
        }();
        static constexpr std::size_t field_mask_words = (field_enum_count + 63) / 64;

        /// 存在性位图：标准字段是否存在只查对应位，缺失时 find/insert_position/set
        /// 直接 O(1) 返回，不必逐个比较条目。
        bool
        has_field(httplib::http::field f) const noexcept
        {
            auto const i = static_cast<unsigned>(f);
            return (present_[i >> 6] & (std::uint64_t { 1 } << (i & 63))) != 0;
        }

        void
        mark_field(httplib::http::field f) noexcept
        {
            if (f != httplib::http::field::unknown)
            {
                auto const i = static_cast<unsigned>(f);
                present_[i >> 6] |= std::uint64_t { 1 } << (i & 63);
            }
        }

        void
        unmark_field(httplib::http::field f) noexcept
        {
            if (f != httplib::http::field::unknown)
            {
                auto const i = static_cast<unsigned>(f);
                present_[i >> 6] &= ~(std::uint64_t { 1 } << (i & 63));
            }
        }

        entries_type::iterator insert_position(std::string_view name);
        entries_type::iterator insert_position(httplib::http::field f);
        void erase_impl(std::string_view name);
        void copy_entries(fields const& other);

        /// 头部块存储：裸内存来自字段集合自己的 memory_resource，同资源的 move
        /// 构造 / move 赋值只转移指针，块地址保持不变（视图条目和 string_view 依赖它）。
        class owned_block
        {
          public:
            explicit owned_block(std::pmr::memory_resource* resource) noexcept;
            ~owned_block();
            owned_block(owned_block const&) = delete;
            owned_block& operator=(owned_block const&) = delete;
            owned_block(owned_block&& other) noexcept;
            owned_block& operator=(owned_block&& other) noexcept;

            /// 复制 [data, data + len) 到块内并保留既有容量（跨请求复用）。
            char const* assign(char const* data, std::size_t len);

          private:
            void reset() noexcept;

            std::pmr::memory_resource* resource_ = nullptr;
            char* data_ = nullptr;
            std::size_t capacity_ = 0;
        };

        owned_block block_;
        entries_type entries_;
        std::array<std::uint64_t, field_mask_words> present_ {};
        bool view_mode_ = false;
    };
} // namespace httplib::http
