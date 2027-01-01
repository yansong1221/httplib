#pragma once
#include "httplib/forward.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <algorithm>
#include <array>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <cstddef>
#include <cstring>
#include <memory>

// 仅 SSL 构建包含：带共享 context 生命周期的 ssl::stream 包装。WebSocket
// 握手现在由自有 websocket::stream 完成，不再需要 Beast 的 ssl teardown 定制点。
namespace httplib::detail
{

    template <class NextLayer>
    struct ssl_stream : public net::ssl::stream<NextLayer>
    {
        using net::ssl::stream<NextLayer>::stream;

        template <typename Arg>
        ssl_stream(Arg&& arg, std::shared_ptr<net::ssl::context> ctx)
            : net::ssl::stream<NextLayer>(std::move(arg), *ctx)
            , ssl_ctx_(std::move(ctx))
        {
        }

        /**
         * @brief 以连续单缓冲调用底层 SSL，避免 Asio 对多 buffer 的 8KiB 线性化复制。
         *
         * 首个非空 buffer 足够大时直接交给 SSL，不产生额外复制；其余情况把前缀拼入
         * 连接级固定缓冲，尽量填满一个 TLS record 后一次写出。返回本次从原 buffer
         * 序列消费的字节数，调用方按返回值推进自身状态。
         */
        template <typename ConstBufferSequence>
        net::awaitable<std::size_t>
        async_write_some_gather(ConstBufferSequence const& buffers, boost::system::error_code& ec)
        {
            ec.clear();

            auto it = net::buffer_sequence_begin(buffers);
            auto const end = net::buffer_sequence_end(buffers);
            while (it != end && it->size() == 0)
            {
                ++it;
            }
            if (it == end)
            {
                co_return 0;
            }

            // 大块连续数据直接进入 SSL；OpenSSL 会按记录边界自行切分，不先把整块复制到
            // 暂存区。小前缀仍聚合，使响应头、分帧和短 body 共用一次 SSL_write。
            if (it->size() >= kDirectThreshold)
            {
                auto const n = co_await this->async_write_some(*it, util::net_awaitable[ec]);
                co_return n;
            }

            std::size_t gathered = 0;
            for (; it != end && gathered < kRecordSize; ++it)
            {
                auto const part = *it;
                auto const take = (std::min)(part.size(), kRecordSize - gathered);
                if (take != 0)
                {
                    std::memcpy(write_gather_.data() + gathered, part.data(), take);
                    gathered += take;
                }
            }
            auto const n
                = co_await this->async_write_some(net::buffer(write_gather_.data(), gathered), util::net_awaitable[ec]);
            co_return n;
        }

      private:
        static constexpr std::size_t kRecordSize = 16 * 1024;
        static constexpr std::size_t kDirectThreshold = kRecordSize / 2;

        std::shared_ptr<net::ssl::context> ssl_ctx_;
        // 同一连接任一时刻至多一个 TLS 写操作在途；读方向不使用该缓冲。
        std::array<char, kRecordSize> write_gather_ {};
    };

} // namespace httplib::detail
