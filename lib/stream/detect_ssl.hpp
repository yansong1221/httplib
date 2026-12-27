#pragma once

// 自写的 TLS 探测（替代 boost::beast::async_detect_ssl）：读取连接开头的若干字节，
// 按 RFC 2246 的 ClientHello 记录头格式判断对端是否在发起 TLS 握手。读到的字节留在
// 传入的 DynamicBuffer 里，随后可直接交给 TLS 握手复用。

#include "httplib/forward.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <boost/asio/compose.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>

namespace httplib::detail
{
    namespace detect_ssl_detail
    {
        /// 判定结果：1 = 是 ClientHello，0 = 否，-1 = 字节不足、需要继续读。
        inline int
        is_tls_client_hello(net::const_buffer buffers) noexcept
        {
            unsigned char buf[9] {};
            auto const n = net::buffer_copy(net::mutable_buffer(buf, sizeof(buf)), buffers);

            if (n < 1)
            {
                return -1;
            }
            // 记录类型必须是 handshake(0x16)
            if (buf[0] != 0x16)
            {
                return 0;
            }
            if (n < 5)
            {
                return -1;
            }
            std::uint32_t const length = (static_cast<std::uint32_t>(buf[3]) << 8) + buf[4];
            // ClientHello 的 payload 至少 34 字节，同一 record 里可能带多个 handshake 消息
            if (length < 34)
            {
                return 0;
            }
            if (n < 6)
            {
                return -1;
            }
            // handshake_type 必须是 client_hello(0x01)
            if (buf[5] != 0x01)
            {
                return 0;
            }
            if (n < 9)
            {
                return -1;
            }
            std::uint32_t const size = (static_cast<std::uint32_t>(buf[6]) << 16)
                                     + (static_cast<std::uint32_t>(buf[7]) << 8) + buf[8];
            // 消息长度不能超过外层 record 的长度
            if (size + 4 > length)
            {
                return 0;
            }
            return 1;
        }

        template <class Stream, class DynamicBuffer>
        struct detect_ssl_op
        {
            Stream& stream_;
            DynamicBuffer& buffer_;

            template <class Self>
            void
            operator()(Self& self, boost::system::error_code ec = {}, std::size_t bytes = 0)
            {
                if (bytes > 0)
                {
                    buffer_.commit(bytes);
                }
                if (ec)
                {
                    self.complete(ec, false);
                    return;
                }

                auto const result = is_tls_client_hello(buffer_.data());
                if (result >= 0)
                {
                    self.complete(boost::system::error_code {}, result == 1);
                    return;
                }

                auto const n = read_size(buffer_, std::size_t { 1536 });
                stream_.async_read_some(buffer_.prepare(n), std::move(self));
            }
        };
    } // namespace detect_ssl_detail

    template <class AsyncReadStream, class DynamicBuffer, class CompletionToken>
    auto
    async_detect_ssl(AsyncReadStream& stream, DynamicBuffer& buffer, CompletionToken&& token)
    {
        return net::async_compose<CompletionToken, void(boost::system::error_code, bool)>(
            detect_ssl_detail::detect_ssl_op<AsyncReadStream, DynamicBuffer> { stream, buffer },
            token,
            stream);
    }
} // namespace httplib::detail
