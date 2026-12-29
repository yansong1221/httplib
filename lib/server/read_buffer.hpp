#pragma once
#include "httplib/forward.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <new>
#include <vector>

namespace httplib::detail
{
    inline constexpr std::size_t fixed_read_buffer_capacity = 16 * 1024;

    /// 每线程固定读缓冲块池：session 只在需要时借、空闲时还，避免百万空闲连接
    /// 各持有一个 16KB 缓冲；常驻活跃连接则复用池中块，不产生额外 malloc/free。
    struct read_buffer_block_pool
    {
        std::vector<char*> blocks;

        ~read_buffer_block_pool()
        {
            for (char* block : blocks)
            {
                delete[] block;
            }
        }
    };

    inline read_buffer_block_pool&
    thread_read_buffer_block_pool() noexcept
    {
        static thread_local read_buffer_block_pool pool;
        return pool;
    }

    inline char*
    acquire_read_buffer_block() noexcept
    {
        auto& pool = thread_read_buffer_block_pool();
        if (!pool.blocks.empty())
        {
            char* block = pool.blocks.back();
            pool.blocks.pop_back();
            return block;
        }
        return new (std::nothrow) char[fixed_read_buffer_capacity];
    }

    inline void
    release_read_buffer_block(char* block) noexcept
    {
        if (!block)
        {
            return;
        }
        auto& pool = thread_read_buffer_block_pool();
        constexpr std::size_t max_pooled_blocks = 32;
        if (pool.blocks.size() < max_pooled_blocks)
        {
            pool.blocks.push_back(block);
            return;
        }
        delete[] block;
    }

    /** 固定容量连接读缓冲（存储按需申请、可归还池）。

        同时满足 Asio DynamicBuffer_v1 概念，供 `httplib::detail::async_detect_ssl`
        与 TLS 握手复用；HTTP 请求解析阶段则直接在其上读写、消费。
    */
    class fixed_read_buffer
    {
      public:
        using const_buffers_type = net::const_buffer;
        using mutable_buffers_type = net::mutable_buffer;

        static constexpr std::size_t capacity_value = fixed_read_buffer_capacity;

        fixed_read_buffer() = default;
        ~fixed_read_buffer()
        {
            release_storage();
        }
        fixed_read_buffer(fixed_read_buffer const&) = delete;
        fixed_read_buffer& operator=(fixed_read_buffer const&) = delete;

        std::size_t
        size() const noexcept
        {
            return size_;
        }

        std::size_t
        max_size() const noexcept
        {
            return capacity_value;
        }

        std::size_t
        capacity() const noexcept
        {
            return capacity_value;
        }

        bool
        allocated() const noexcept
        {
            return data_ != nullptr;
        }

        const_buffers_type
        data() const noexcept
        {
            if (!data_)
            {
                return net::const_buffer {};
            }
            return net::const_buffer(data_ + head_, size_);
        }

        mutable_buffers_type
        prepare(std::size_t n) noexcept
        {
            ensure_storage();
            if (!data_)
            {
                return net::mutable_buffer {};
            }
            // 有借用请求头值指向本缓冲已消费区间时禁止 compact，避免 memmove 覆写。
            if (pinned_ && head_ != 0)
            {
                auto const base = head_ + size_;
                auto const available = capacity_value > base ? capacity_value - base : 0;
                if (n > available)
                {
                    n = available;
                }
                return net::mutable_buffer(data_ + base, n);
            }
            compact();
            auto const available = capacity_value - size_;
            if (n > available)
            {
                n = available;
            }
            return net::mutable_buffer(data_ + size_, n);
        }

        /// 标记当前请求头值借用了本缓冲的字节；借用期间 prepare() 不 compact。
        void
        pin() noexcept
        {
            pinned_ = true;
        }

        void
        unpin() noexcept
        {
            pinned_ = false;
        }

        void
        commit(std::size_t n) noexcept
        {
            size_ += n;
        }

        void
        append(char const* p, std::size_t n) noexcept
        {
            if (n == 0)
            {
                return;
            }
            auto mb = prepare(n);
            assert(mb.size() >= n);
            auto const take = (std::min)(n, mb.size());
            std::memcpy(mb.data(), p, take);
            commit(take);
        }

        void
        consume(std::size_t n) noexcept
        {
            head_ += n;
            size_ -= n;
            if (size_ == 0)
            {
                head_ = 0;
            }
        }

        void
        clear() noexcept
        {
            head_ = 0;
            size_ = 0;
        }

        /// 缓冲为空时把存储归还线程本地池（非空 no-op，由调用方保证不再需要）。
        void
        release() noexcept
        {
            if (size_ != 0)
            {
                return;
            }
            release_storage();
        }

      private:
        void
        ensure_storage() noexcept
        {
            if (!data_)
            {
                data_ = acquire_read_buffer_block();
            }
        }

        void
        release_storage() noexcept
        {
            if (data_)
            {
                release_read_buffer_block(data_);
                data_ = nullptr;
            }
            head_ = 0;
            size_ = 0;
        }

        void
        compact() noexcept
        {
            if (head_ == 0)
            {
                return;
            }
            if (size_ != 0)
            {
                std::memmove(data_, data_ + head_, size_);
            }
            head_ = 0;
        }

        char* data_ = nullptr;
        std::size_t head_ = 0;
        std::size_t size_ = 0;
        bool pinned_ = false;
    };

    /// 读块大小计算：`async_detect_ssl` 每次读取的字节数上限。
    inline std::size_t
    read_size_helper(fixed_read_buffer& buffer, std::size_t max_size) noexcept
    {
        auto const size = buffer.size();
        auto const limit = buffer.max_size() - size;
        return std::min<std::size_t>(std::max<std::size_t>(512, buffer.capacity() - size),
                                     std::min<std::size_t>(max_size, limit));
    }

    /// `httplib::detail::async_detect_ssl` 内部以无限定名调用 `read_size(buffer, max_size)`，
    /// 依赖 ADL 找到与缓冲同命名空间的入口。
    inline std::size_t
    read_size(fixed_read_buffer& buffer, std::size_t max_size) noexcept
    {
        return read_size_helper(buffer, max_size);
    }
} // namespace httplib::detail
