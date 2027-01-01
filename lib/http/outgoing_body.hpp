#pragma once
#include "http/body_segment.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <span>

namespace httplib::http
{
    /**
     * @brief 待交给协议前端的响应/请求体有序段队列。
     *
     * 语义写层把一批 body_segment（携带各自 keep_alive 租约）交给交换对象，桥接器
     * 再从数据回调按流控窗口逐段拉取：拷贝模式把字节抄进 nghttp2/nghttp3 提供的
     * 缓冲，零拷贝模式只返回段内指针并把租约转交给帧队列。协议前端在帧真正写出
     * 或丢弃时回报已排队字节数，交换对象据此决定何时唤醒写入协程。
     */
    class outgoing_body
    {
      public:
        /// 追加一批有序段；空段不参与分帧（其租约也无字节需要保持）。
        void
        append(std::span<body_segment const> segments)
        {
            for (auto const& segment : segments)
            {
                if (segment.data.size() == 0)
                {
                    continue;
                }
                chunks_.push_back(chunk { segment.data, segment.keep_alive, 0 });
                remaining_ += segment.data.size();
            }
        }

        /// 标记响应/请求体结束；EOF 标志要等剩余字节取尽后随最后一个 DATA 帧发布。
        void
        mark_eof() noexcept
        {
            eof_ = true;
        }

        bool
        eof() const noexcept
        {
            return eof_;
        }

        bool
        has_pending() const noexcept
        {
            return remaining_ != 0;
        }

        /// 拷贝模式：把至多 length 字节写入 buf，返回写入字节数；若这次取尽最后
        /// 一段且已置 EOF，则 at_eof 为真。
        std::size_t
        copy_to(unsigned char* buf, std::size_t length, bool& at_eof) noexcept
        {
            at_eof = false;
            std::size_t copied = 0;
            while (copied < length && !chunks_.empty())
            {
                auto& front = chunks_.front();
                auto const avail = front.data.size() - front.offset;
                auto const take = (std::min)(avail, length - copied);
                std::memcpy(buf + copied, static_cast<char const*>(front.data.data()) + front.offset, take);
                front.offset += take;
                copied += take;
                remaining_ -= take;
                if (front.offset == front.data.size())
                {
                    chunks_.pop_front();
                }
            }
            if (remaining_ == 0 && eof_)
            {
                at_eof = true;
            }
            return copied;
        }

        /// 零拷贝模式：返回当前段内至多 length 字节的指针并把该前缀标记为已取出；
        /// owner 接收该段租约的副本（可能为空，表示借用缓冲由调用方保持到写出完成）。
        std::size_t
        direct_view(std::size_t length, unsigned char const** data, std::shared_ptr<void>& owner, bool& at_eof) noexcept
        {
            at_eof = false;
            if (chunks_.empty())
            {
                return 0;
            }
            auto& front = chunks_.front();
            auto const avail = front.data.size() - front.offset;
            auto const take = (std::min)(avail, length);
            *data = static_cast<unsigned char const*>(front.data.data()) + front.offset;
            owner = front.keep_alive;
            front.offset += take;
            remaining_ -= take;
            if (front.offset == front.data.size())
            {
                chunks_.pop_front();
            }
            if (remaining_ == 0 && eof_)
            {
                at_eof = true;
            }
            return take;
        }

        /// 已交给协议帧队列但尚未真正写出/丢弃的字节数。
        void
        add_queued(std::size_t n) noexcept
        {
            queued_bytes_ += n;
        }

        void
        sub_queued(std::size_t n) noexcept
        {
            queued_bytes_ = n >= queued_bytes_ ? 0 : queued_bytes_ - n;
        }

        bool
        queued_empty() const noexcept
        {
            return queued_bytes_ == 0;
        }

        /// 队列已完全消费（拷贝模式没有排队字节）且已取尽当前所有字节。
        bool
        drained() const noexcept
        {
            return remaining_ == 0 && queued_bytes_ == 0;
        }

        void
        clear() noexcept
        {
            chunks_.clear();
            remaining_ = 0;
            queued_bytes_ = 0;
            eof_ = false;
        }

      private:
        struct chunk
        {
            net::const_buffer data;
            std::shared_ptr<void> keep_alive;
            std::size_t offset = 0;
        };

        std::deque<chunk> chunks_;
        std::size_t remaining_ = 0;
        std::size_t queued_bytes_ = 0;
        bool eof_ = false;
    };
} // namespace httplib::http
