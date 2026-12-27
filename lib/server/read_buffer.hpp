#pragma once
#include "httplib/forward.hpp"
#include <algorithm>
#include <array>
#include <boost/asio/buffer.hpp>
#include <cstddef>
#include <cstring>

namespace httplib::detail
{
    /** 固定容量连接读缓冲。

        同时满足 Asio DynamicBuffer_v1 概念，供 `beast::async_detect_ssl` 与 TLS
        握手复用；HTTP 请求解析阶段则直接在其上读写、消费，避免动态扩容与二次拷贝。
    */
    class fixed_read_buffer
    {
      public:
        using const_buffers_type = net::const_buffer;
        using mutable_buffers_type = net::mutable_buffer;

        static constexpr std::size_t capacity_value = 16 * 1024;

        std::size_t
        size() const noexcept
        {
            return size_;
        }

        std::size_t
        max_size() const noexcept
        {
            return data_.size();
        }

        std::size_t
        capacity() const noexcept
        {
            return data_.size();
        }

        const_buffers_type
        data() const noexcept
        {
            return net::const_buffer(data_.data() + head_, size_);
        }

        mutable_buffers_type
        prepare(std::size_t n) noexcept
        {
            compact();
            auto const available = data_.size() - size_;
            if (n > available)
            {
                n = available;
            }
            return net::mutable_buffer(data_.data() + size_, n);
        }

        void
        commit(std::size_t n) noexcept
        {
            size_ += n;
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

      private:
        void
        compact() noexcept
        {
            if (head_ == 0)
            {
                return;
            }
            if (size_ != 0)
            {
                std::memmove(data_.data(), data_.data() + head_, size_);
            }
            head_ = 0;
        }

        std::array<char, capacity_value> data_ {};
        std::size_t head_ = 0;
        std::size_t size_ = 0;
    };

    /// ADL 钩子：`beast::read_size` 通过 `read_size_helper(buffer, max_size)` 计算读块大小。
    inline std::size_t
    read_size_helper(fixed_read_buffer& buffer, std::size_t max_size) noexcept
    {
        auto const size = buffer.size();
        auto const limit = buffer.max_size() - size;
        return std::min<std::size_t>(std::max<std::size_t>(512, buffer.capacity() - size),
                                     std::min<std::size_t>(max_size, limit));
    }

    /// `beast::async_detect_ssl` 内部以无限定名调用 `read_size(buffer, max_size)`，
    /// 依赖 ADL 找到与缓冲同命名空间的入口。
    inline std::size_t
    read_size(fixed_read_buffer& buffer, std::size_t max_size) noexcept
    {
        return read_size_helper(buffer, max_size);
    }
} // namespace httplib::detail
