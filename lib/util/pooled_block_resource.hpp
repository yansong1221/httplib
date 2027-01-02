#pragma once
#include <array>
#include <cstddef>
#include <memory_resource>
#include <new>

namespace httplib::detail
{
    /** 按线程缓存固定尺寸块的 memory_resource。

        供请求 arena 与响应写缓冲（JSON 32 KiB / 文件读 64 KiB 级）复用，避免
        每次请求向全局分配器申请/归还大块。三档尺寸各自拥有独立的 thread_local
        缓存，超容或超尺寸时回落到默认资源；不加锁，只在所属执行器线程上分配与释放，
        符合 request/response 的线程模型契约。
    */
    class pooled_block_resource final : public std::pmr::memory_resource
    {
      public:
        static constexpr std::size_t small_block_size = 2048;
        // 32 KiB 序列化缓冲 + shared_ptr 控制块与对齐余量。
        static constexpr std::size_t medium_block_size = 32768 + 1024;
        // 64 KiB 级读缓冲（file_source_chunk_size）+ 控制块余量。
        static constexpr std::size_t large_block_size = 65535 + 1024;
        // 只有请求尺寸接近该档块大小（浪费不超过 1/4）才按档复用。request_arena 的
        // 单调缓冲按几何序列请求 2 KiB 到数十 KiB 的块；若 2 KiB 以上的任意尺寸都按
        // 33 KiB / 66 KiB 档发放，每条连接的高水位会被成倍放大（线性请求路径的内存
        // 实测曾因此上涨四成以上）。
        static constexpr std::size_t medium_min_block_size = medium_block_size - medium_block_size / 4;
        static constexpr std::size_t large_min_block_size = large_block_size - large_block_size / 4;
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

        enum class block_tier
        {
            none,
            small,
            medium,
            large,
        };

        /// 分配与释放共用的分档判定：同一 (bytes, alignment) 必须路由到同一档，
        /// 否则会把按精确尺寸分配的内存归还进错误尺寸的缓存。
        static block_tier
        tier_for(std::size_t bytes, std::size_t alignment) noexcept
        {
            if (alignment > block_alignment)
            {
                return block_tier::none;
            }
            if (bytes <= small_block_size)
            {
                return block_tier::small;
            }
            if (bytes >= medium_min_block_size && bytes <= medium_block_size)
            {
                return block_tier::medium;
            }
            if (bytes >= large_min_block_size && bytes <= large_block_size)
            {
                return block_tier::large;
            }
            return block_tier::none;
        }

        void*
        do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            switch (tier_for(bytes, alignment))
            {
                case block_tier::small:
                    return acquire_block<small_block_size, 64>();
                case block_tier::medium:
                    return acquire_block<medium_block_size, 8>();
                case block_tier::large:
                    return acquire_block<large_block_size, 4>();
                case block_tier::none:
                    break;
            }
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }

        void
        do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
        {
            switch (tier_for(bytes, alignment))
            {
                case block_tier::small:
                    release_block<small_block_size, 64>(p);
                    return;
                case block_tier::medium:
                    release_block<medium_block_size, 8>(p);
                    return;
                case block_tier::large:
                    release_block<large_block_size, 4>(p);
                    return;
                case block_tier::none:
                    break;
            }
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }

        bool
        do_is_equal(std::pmr::memory_resource const& other) const noexcept override
        {
            return this == &other;
        }
    };
} // namespace httplib::detail
