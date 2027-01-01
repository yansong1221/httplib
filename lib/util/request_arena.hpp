#pragma once
#include <array>
#include <cassert>
#include <cstddef>
#include <memory_resource>
#include <new>

namespace httplib::detail
{
    /// 请求级 arena 的上游资源：按线程缓存固定大小的块，避免每条空闲连接常驻 1 KiB
    /// 内联缓冲，也避免每次请求都向全局分配器申请/归还内存。请求结束后块归还到
    /// 所在线程的缓存，超过缓存容量时直接释放。
    /// 另有大块档供 32 KiB 级的响应写缓冲与 shared_ptr 控制块合并分配复用。
    class pooled_block_resource final : public std::pmr::memory_resource
    {
      public:
        static constexpr std::size_t block_size = 2048;
        // 32 KiB 序列化缓冲 + allocate_shared 控制块与对齐余量。
        static constexpr std::size_t large_block_size = 32768 + 1024;
        static constexpr std::size_t block_alignment = alignof(std::max_align_t);

        static pooled_block_resource&
        instance() noexcept
        {
            static pooled_block_resource resource;
            return resource;
        }

      private:
        template <std::size_t Capacity>
        struct thread_cache
        {
            std::array<void*, Capacity> blocks {};
            std::size_t count = 0;

            ~thread_cache()
            {
                for (std::size_t i = 0; i < count; ++i)
                {
                    ::operator delete(blocks[i], std::align_val_t { block_alignment });
                }
            }
        };

        template <std::size_t Capacity>
        static thread_cache<Capacity>&
        cache() noexcept
        {
            thread_local thread_cache<Capacity> value;
            return value;
        }

        template <std::size_t Size, std::size_t Capacity>
        static void*
        acquire_block()
        {
            auto& c = cache<Capacity>();
            if (c.count > 0)
            {
                return c.blocks[--c.count];
            }
            return ::operator new(Size, std::align_val_t { block_alignment });
        }

        template <std::size_t Size, std::size_t Capacity>
        static void
        release_block(void* p) noexcept
        {
            auto& c = cache<Capacity>();
            if (c.count < Capacity)
            {
                c.blocks[c.count++] = p;
                return;
            }
            ::operator delete(p, std::align_val_t { block_alignment });
        }

        void*
        do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            if (alignment <= block_alignment)
            {
                if (bytes <= block_size)
                {
                    return acquire_block<block_size, 64>();
                }
                if (bytes <= large_block_size)
                {
                    return acquire_block<large_block_size, 8>();
                }
            }
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }

        void
        do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
        {
            if (alignment <= block_alignment)
            {
                if (bytes <= block_size)
                {
                    release_block<block_size, 64>(p);
                    return;
                }
                if (bytes <= large_block_size)
                {
                    release_block<large_block_size, 8>(p);
                    return;
                }
            }
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }

        bool
        do_is_equal(std::pmr::memory_resource const& other) const noexcept override
        {
            return this == &other;
        }
    };

    /** 请求级单调 arena。

        由 session 持有并在每个 HTTP 请求开始前 reset()，供请求生命周期内的
        纯内部容器/对象分配使用。reset() 会把上一请求申请的内存块归还上游池，
        因此任何从 arena 分配的对象（含 header 字段节点、string_view、
        async_mutex 的 guard / waiter 等）都必须在 reset() 之前析构；不能在请求
        结束后继续被引用。不加锁：只在连接所属核执行器上访问，符合 request/response
        的线程模型契约。

        Debug 构建下通过重写 do_allocate / do_deallocate 维护活跃分配计数，
        reset() 与析构时断言计数归零，用于尽早暴露跨请求悬垂引用；Release 下直接
        使用 std::pmr::monotonic_buffer_resource，不保留计数与覆写开销。
    */
    class request_arena
    {
#ifndef NDEBUG
      private:
        /// 统计活跃分配数：monotonic_buffer_resource 自身不会逐个释放内存，
        /// 但所有从 arena 构造的对象析构时仍会经分配器调用 deallocate，
        /// 因此 allocate / deallocate 计数可以反映是否有对象越过 reset() 存活。
        class tracking_monotonic_resource : public std::pmr::monotonic_buffer_resource
        {
          public:
            using monotonic_buffer_resource::monotonic_buffer_resource;

            std::size_t
            active_allocations() const noexcept
            {
                return active_allocations_;
            }

          protected:
            void*
            do_allocate(std::size_t bytes, std::size_t alignment) override
            {
                void* p = monotonic_buffer_resource::do_allocate(bytes, alignment);
                ++active_allocations_;
                return p;
            }

            void
            do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
            {
                assert(active_allocations_ > 0 && "request_arena deallocate without matching allocate");
                if (active_allocations_ > 0)
                {
                    --active_allocations_;
                }
                monotonic_buffer_resource::do_deallocate(p, bytes, alignment);
            }

          private:
            std::size_t active_allocations_ = 0;
        };
#endif

      public:
        static constexpr std::size_t initial_buffer_size = 1024;

        request_arena() : resource_(initial_buffer_size, &pooled_block_resource::instance()) {}

        ~request_arena()
        {
#ifndef NDEBUG
            assert(resource_.active_allocations() == 0
                   && "request_arena destroyed while arena allocations are still alive");
#endif
        }

        request_arena(request_arena const&) = delete;
        request_arena& operator=(request_arena const&) = delete;
        request_arena(request_arena&&) = delete;
        request_arena& operator=(request_arena&&) = delete;

        std::pmr::memory_resource*
        resource() noexcept
        {
            return &resource_;
        }

        /// 释放上一次请求申请的内存块（归还给上游池）。
        /// 调用前必须确保上一请求从 arena 分配的所有对象都已析构。
        void
        reset()
        {
#ifndef NDEBUG
            assert(resource_.active_allocations() == 0
                   && "request_arena::reset() while arena allocations are still alive "
                      "(object escaped request lifetime)");
#endif
            resource_.release();
        }

      private:
#ifndef NDEBUG
        using resource_type = tracking_monotonic_resource;
#else
        using resource_type = std::pmr::monotonic_buffer_resource;
#endif

        resource_type resource_;
    };
} // namespace httplib::detail
