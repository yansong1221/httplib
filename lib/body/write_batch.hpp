#pragma once
#include "http/body_segment.hpp"
#include <array>
#include <cstddef>
#include <span>
#include <utility>

namespace httplib::detail
{
    /**
     * @brief 有界、有序的 body 写批次。
     *
     * 整消息响应在非流式路径上把多个 source 块聚合成一个批次，交给协议前端按自己的
     * 分帧规则一次写出：明文 HTTP/1 走 scatter-gather，TLS 走连接级聚合缓冲，HTTP/2
     * 拆成 DATA 帧后进入连接输出队列。批次大小同时限制段数和总字节数，避免把小响应或
     * 慢连接上的源端内存压到无界。
     */
    class write_batch
    {
      public:
        static constexpr std::size_t max_segments = 8;
        /// 单批总字节上限（64KiB）：整批共用一个写超时作用域，批次过大
        /// 会让慢但持续有进度的连接在被杀前拿不到一次超时刷新。
        static constexpr std::size_t max_bytes = 64 * 1024;

        bool
        can_append(std::size_t bytes) const noexcept
        {
            if (count_ >= max_segments)
            {
                return false;
            }
            return count_ == 0 || bytes_ + bytes <= max_bytes;
        }

        bool
        append(net::const_buffer data, std::shared_ptr<void> keep_alive = {})
        {
            if (!can_append(data.size()))
            {
                return false;
            }
            segments_[count_].data = data;
            segments_[count_].keep_alive = std::move(keep_alive);
            ++count_;
            bytes_ += data.size();
            return true;
        }

        bool
        empty() const noexcept
        {
            return count_ == 0;
        }

        std::size_t
        bytes() const noexcept
        {
            return bytes_;
        }

        std::span<http::body_segment const>
        segments() const noexcept
        {
            return { segments_.data(), count_ };
        }

        void
        clear() noexcept
        {
            for (std::size_t i = 0; i < count_; ++i)
            {
                segments_[i] = {};
            }
            count_ = 0;
            bytes_ = 0;
        }

      private:
        std::array<http::body_segment, max_segments> segments_ {};
        std::size_t count_ = 0;
        std::size_t bytes_ = 0;
    };
} // namespace httplib::detail
