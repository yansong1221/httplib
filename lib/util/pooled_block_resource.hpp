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
                if (bytes <= small_block_size)
                {
                    return acquire_block<small_block_size, 64>();
                }
                if (bytes <= medium_block_size)
                {
                    return acquire_block<medium_block_size, 8>();
                }
                if (bytes <= large_block_size)
                {
                    return acquire_block<large_block_size, 4>();
                }
            }
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }

        void
        do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
        {
            if (alignment <= block_alignment)
            {
                if (bytes <= small_block_size)
                {
                    release_block<small_block_size, 64>(p);
                    return;
                }
                if (bytes <= medium_block_size)
                {
                    release_block<medium_block_size, 8>(p);
                    return;
                }
                if (bytes <= large_block_size)
                {
                    release_block<large_block_size, 4>(p);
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
} // namespace httplib::detail
