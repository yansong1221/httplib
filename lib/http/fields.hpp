#pragma once
#include "beast_alias.hpp"
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/fields.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/serializer.hpp>
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <type_traits>
#include <utility>

namespace httplib::detail
{
    /// Beast 字段集合的分配器：resource 非空时从请求级 arena 分配，空时退回
    /// std::allocator（客户端等没有 arena 的路径保持普通堆行为）。
    template <class T>
    class fields_allocator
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
            using other = fields_allocator<U>;
        };

        fields_allocator() noexcept = default;
        explicit fields_allocator(std::pmr::memory_resource* resource) noexcept : resource_(resource) {}

        fields_allocator(fields_allocator const&) noexcept = default;
        fields_allocator(fields_allocator&&) noexcept = default;
        fields_allocator& operator=(fields_allocator const&) noexcept = default;
        fields_allocator& operator=(fields_allocator&&) noexcept = default;

        template <class U>
        fields_allocator(fields_allocator<U> const& other) noexcept : resource_(other.resource())
        {
        }

        /// 拷贝时保留同一个 resource：不能用 polymorphic_allocator（它的
        /// select_on_container_copy_construction 会把 resource 重置成默认堆）。
        fields_allocator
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
        operator==(fields_allocator const& lhs, fields_allocator const& rhs) noexcept
        {
            return lhs.resource_ == rhs.resource_;
        }

        friend bool
        operator!=(fields_allocator const& lhs, fields_allocator const& rhs) noexcept
        {
            return !(lhs == rhs);
        }

      private:
        std::pmr::memory_resource* resource_ = nullptr;
    };

    /// 全库内部统一使用的 Beast 字段集合类型。
    using fields = http::basic_fields<fields_allocator<char>>;

    template <bool IsRequest, class Body>
    using message = http::message<IsRequest, Body, fields>;

    template <bool IsRequest, class Body>
    using message_parser = http::parser<IsRequest, Body, fields_allocator<char>>;

    template <bool IsRequest, class Body>
    using message_serializer = http::serializer<IsRequest, Body, fields>;

    template <class Body>
    using request = message<true, Body>;

    template <class Body>
    using response = message<false, Body>;

    template <class Body>
    using request_parser = message_parser<true, Body>;

    template <class Body>
    using response_parser = message_parser<false, Body>;

    template <class Body>
    using request_serializer = message_serializer<true, Body>;

    template <class Body>
    using response_serializer = message_serializer<false, Body>;
} // namespace httplib::detail
