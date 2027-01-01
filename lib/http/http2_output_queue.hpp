#pragma once
#include "httplib/forward.hpp"
#include <array>
#include <boost/asio/buffer.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace httplib::http
{
    /**
     * @brief HTTP/2 连接的有序待写队列。
     *
     * nghttp2 序列化出的控制帧被复制进所有权条目；启用 NO_COPY 后的 DATA 帧只记录
     * 9 字节帧头和指向调用方缓冲的引用，负载本身零拷贝进入队列。条目严格保持
     * nghttp2 生成顺序；数据帧条目在真正写出或丢弃时释放持有的 owner，并通知所属
     * 连接该流的排队字节已经写出。
     */
    class http2_output_queue
    {
      public:
        using data_consumed_fn = std::function<void(std::int32_t, std::size_t)>;

        /// 注册数据帧写出完成回调（stream_id, payload_len）；同一连接上至多一个。
        void
        set_on_data_consumed(data_consumed_fn fn)
        {
            on_data_consumed_ = std::move(fn);
        }

        /// 追加 nghttp2 生成的非 DATA 帧字节（客户端连接前言也走这里）。
        void
        append_control(unsigned char const* data, std::size_t len)
        {
            if (len == 0)
            {
                return;
            }
            if (!entries_.empty())
            {
                auto& back = entries_.back();
                if (!back.is_data && back.offset == 0 && back.control.size() + len <= kControlMergeLimit)
                {
                    back.control.append(reinterpret_cast<char const*>(data), len);
                    back.total_len = back.control.size();
                    pending_bytes_ += len;
                    return;
                }
            }
            entry e;
            e.control.assign(reinterpret_cast<char const*>(data), len);
            e.total_len = len;
            entries_.push_back(std::move(e));
            pending_bytes_ += len;
        }

        /// 追加一个完整 DATA 帧（9 字节帧头 + 负载视图）；owner 生命周期延续到该帧写出。
        void
        append_data_frame(std::int32_t stream_id,
                          unsigned char const* header,
                          unsigned char const* payload,
                          std::size_t len,
                          std::shared_ptr<void> owner)
        {
            entry e;
            e.is_data = true;
            e.stream_id = stream_id;
            if (header)
            {
                for (std::size_t i = 0; i < e.header.size(); ++i)
                {
                    e.header[i] = header[i];
                }
            }
            e.payload = payload;
            e.payload_len = len;
            e.total_len = e.header.size() + len;
            e.owner = std::move(owner);
            entries_.push_back(std::move(e));
            pending_bytes_ += 9 + len;
        }

        bool
        empty() const noexcept
        {
            return entries_.empty();
        }

        /// 当前待写总字节数（含帧头）。
        std::size_t
        pending_bytes() const noexcept
        {
            return pending_bytes_;
        }

        /// 收集当前待写前缀的 scatter-gather 视图；每个条目最多贡献两个 buffer。
        void
        collect_buffers(std::vector<net::const_buffer>& out, std::size_t max_entries = 256) const
        {
            out.clear();
            std::size_t count = 0;
            for (auto const& e : entries_)
            {
                if (count >= max_entries)
                {
                    break;
                }
                if (e.is_data)
                {
                    if (e.offset < 9)
                    {
                        out.emplace_back(e.header.data() + e.offset, 9 - e.offset);
                    }
                    auto const payload_off = e.offset > 9 ? e.offset - 9 : std::size_t { 0 };
                    if (payload_off < e.payload_len && e.payload != nullptr)
                    {
                        out.emplace_back(e.payload + payload_off, e.payload_len - payload_off);
                    }
                }
                else if (e.offset < e.control.size())
                {
                    out.emplace_back(e.control.data() + e.offset, e.control.size() - e.offset);
                }
                ++count;
            }
        }

        /// 消费已写出的前缀；完成的数据帧条目在此释放 owner 并回报消费字节数。
        void
        consume(std::size_t n)
        {
            while (n > 0 && !entries_.empty())
            {
                auto& front = entries_.front();
                auto const remaining = front.total_len - front.offset;
                if (remaining == 0)
                {
                    entries_.pop_front();
                    continue;
                }
                auto const take = (remaining < n) ? remaining : n;
                front.offset += take;
                pending_bytes_ -= take;
                n -= take;
                if (front.offset == front.total_len)
                {
                    bool const was_data = front.is_data;
                    auto const stream_id = front.stream_id;
                    auto const payload_len = front.payload_len;
                    entries_.pop_front();
                    if (was_data && on_data_consumed_)
                    {
                        on_data_consumed_(stream_id, payload_len);
                    }
                }
            }
        }

        /// 清空全部条目并释放所有数据帧 owner（连接关闭/重试路径，不再逐个回报）。
        void
        clear() noexcept
        {
            entries_.clear();
            pending_bytes_ = 0;
        }

      private:
        static constexpr std::size_t kControlMergeLimit = 16 * 1024;

        struct entry
        {
            bool is_data = false;
            std::int32_t stream_id = 0;
            std::string control;
            std::array<unsigned char, 9> header {};
            unsigned char const* payload = nullptr;
            std::size_t payload_len = 0;
            std::size_t total_len = 0;
            std::size_t offset = 0;
            std::shared_ptr<void> owner;
        };

        std::deque<entry> entries_;
        std::size_t pending_bytes_ = 0;
        data_consumed_fn on_data_consumed_;
    };
} // namespace httplib::http
