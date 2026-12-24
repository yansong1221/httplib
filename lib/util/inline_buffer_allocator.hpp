#pragma once
#include <cstddef>
#include <memory>

namespace httplib::detail
{
    /// 把不超过内联容量的分配直接放进调用方提供的固定缓冲，其余回落到常规堆分配。
    /// 供 beast::basic_flat_buffer 这类“小对象常驻、偶尔扩容”的容器使用，以消除
    /// 每条连接首次读取时的 512 字节堆分配。
    template <typename T>
    class inline_buffer_allocator
    {
      public:
        using value_type = T;

        inline_buffer_allocator() noexcept = default;

        inline_buffer_allocator(std::byte* buffer, std::size_t size) noexcept
            : buffer_(buffer)
            , size_(size)
        {
        }

        template <typename U>
        inline_buffer_allocator(inline_buffer_allocator<U> const& other) noexcept
            : buffer_(other.buffer_)
            , size_(other.size_)
        {
        }

        T*
        allocate(std::size_t n)
        {
            if (buffer_ != nullptr && n <= size_ / sizeof(T))
            {
                return reinterpret_cast<T*>(buffer_);
            }
            return std::allocator<T> {}.allocate(n);
        }

        void
        deallocate(T* p, std::size_t n) noexcept
        {
            if (buffer_ != nullptr && p == reinterpret_cast<T*>(buffer_))
            {
                return;
            }
            std::allocator<T> {}.deallocate(p, n);
        }

        template <typename U>
        struct rebind
        {
            using other = inline_buffer_allocator<U>;
        };

        template <typename U>
        bool
        operator==(inline_buffer_allocator<U> const& other) const noexcept
        {
            return buffer_ == other.buffer_ && size_ == other.size_;
        }

      private:
        template <typename U>
        friend class inline_buffer_allocator;

        std::byte* buffer_ = nullptr;
        std::size_t size_ = 0;
    };
} // namespace httplib::detail
