#pragma once
#include "httplib/http/enums.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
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

        /// 构造标签：值直接借用外部稳定内存（静态字面量 / 线程本地缓存 / 连接读缓冲），
        /// 不归本集合所有，调用方借用期间不得释放或覆写该内存。
        struct borrow_value_t
        {
            explicit borrow_value_t() = default;
        };

        /// 解析期栈上头数组的元素：两个 string_view + 枚举（32B），
        /// 名称与值都直接借用连接读缓冲，成功后一次性批量装载进 fields。
        struct borrowed_header
        {
            httplib::http::field field = httplib::http::field::unknown;
            std::string_view name;
            std::string_view value;
        };

        struct entry
        {
            // 标准头字段的枚举标签；未知头为 unknown，靠 name_ 做大小写不敏感比较。
            // 标准头之间的查找/覆盖/删除只比较这个整数，免去逐条 iequals 与 variant visit。
            httplib::http::field field_ = httplib::http::field::unknown;
            // 头名统一为 string_view：标准头指向静态字面量，未知头指向本集合的
            // name_pool_（共享连续池，不再为每头单独分配 pmr::string）。
            std::string_view name_;
            // 值同样支持借用：请求头值指向连接读缓冲，Server/Date 指向静态或线程本地
            // 缓存，避免每请求为每个头值做一次 arena 分配与复制。
            std::variant<std::string_view, std::pmr::string> value_text;

            entry(std::pmr::memory_resource* mr, httplib::http::field f, std::string_view v);
            /// owned_name 必须是本集合 name_pool_ 或静态字面量中的稳定视图。
            entry(std::pmr::memory_resource* mr, std::string_view owned_name, std::string_view v);
            entry(httplib::http::field f, std::string_view v, borrow_value_t);
            entry(std::string_view owned_name, std::string_view v, borrow_value_t);

            entry(entry const&) = delete;
            entry& operator=(entry const&) = delete;
            entry(entry&&) noexcept = default;
            entry& operator=(entry&&) noexcept = default;

            std::string_view
            name_string() const noexcept
            {
                return name_;
            }

            std::string_view
            value() const noexcept
            {
                if (value_text.index() == 0)
                {
                    return std::get<0>(value_text);
                }
                return { std::get<1>(value_text).data(), std::get<1>(value_text).size() };
            }

            /// 转为自有字符串缓冲，供 begin_header / 流式追加写入。
            std::pmr::string&
            mutable_value(std::pmr::memory_resource* mr)
            {
                if (value_text.index() != 1)
                {
                    value_text.emplace<1>(mr);
                }
                return std::get<1>(value_text);
            }

            /// 借用结束前把值复制到自有缓冲（连接读缓冲将要 compact 时调用）。
            void
            materialize_value(std::pmr::memory_resource* mr)
            {
                if (value_text.index() == 0)
                {
                    auto const v = std::get<0>(value_text);
                    value_text.emplace<1>(v.data(), v.size(), mr);
                }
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
        /// 没有同名字段时追加到集合末尾。
        void insert(std::string_view name, std::string_view value);
        void insert(httplib::http::field f, std::string_view value);

        /// 追加一个值直接借用外部稳定内存的字段（名字若为未知头仍落在 arena 上）。
        void insert_borrowed(std::string_view name, std::string_view value);
        void insert_borrowed(httplib::http::field f, std::string_view value);
        /// 覆盖写入借用值；value 必须指向调用方保证在本集合清空前稳定的内存。
        void set_borrowed(httplib::http::field f, std::string_view value);
        /// 将所有借用值转为自有缓冲（借用内存即将失效前调用）。
        void materialize_borrowed_values();

        /// 用解析期栈上头数组一次性填充本集合（要求本集合为空，头已按同名相邻排好）。
        /// 每次请求只做一次 reserve，再按线序直接写入，省掉逐头插入扫描与扩容搬移。
        void assign_borrowed_headers(borrowed_header const* headers, std::size_t count);

        /// 流式写入一个字段：在同名组末尾插入空值 entry，返回其值缓冲供逐块追加。
        /// 指针仅在下一次修改本集合（begin_header / insert / set / erase / clear）前有效。
        std::pmr::string*
        begin_header(std::string_view name);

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
        std::string_view store_name(std::string_view n);
        void rebase_names(char const* old, std::size_t old_size, char const* now) noexcept;

        std::pmr::memory_resource* resource_ = nullptr;
        entries_type entries_;
        std::pmr::string name_pool_;
        std::array<std::uint64_t, field_mask_words> present_ {};
    };
} // namespace httplib::http
