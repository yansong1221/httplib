#pragma once
#include <array>
#include <cassert>
#include <cstddef>
#include <memory_resource>

namespace httplib::detail
{
    /** 请求级单调 arena。

        由 session 持有并在每个 HTTP 请求开始前 reset()，供请求生命周期内的
        纯内部容器/对象分配使用。reset() 会释放上一请求的全部分配，并在下一请求中
        复用同一块内存，因此任何从 arena 分配的对象（含借用的 header 节点、
        string_view、async_mutex 的 guard / waiter 等）都必须在 reset() 之前析构；
        不能在请求结束后继续被引用。不加锁：只在连接 strand 上访问，符合
        request/response 的线程模型契约。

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

        request_arena() : resource_(buffer_.data(), buffer_.size()) {}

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

        /// 释放上一次请求从上游申请的内存，复用内联初始缓冲。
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

        // 内联缓冲不需要清零：monotonic_buffer_resource 只往其中写入分配结果。
        std::array<std::byte, initial_buffer_size> buffer_;
        resource_type resource_;
    };
} // namespace httplib::detail
