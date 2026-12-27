#pragma once
#include "http/message.h"
#include "httplib/forward.hpp"
#include <array>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace httplib::detail
{
    class http_stream;

    /// 服务端响应的 HTTP/1.1 序列化器（替代 Beast message_serializer）。
    ///
    /// 一次 prepare() 准备「头剩余 + 分帧前缀 + body 数据 + 分帧后缀 + 终止块」
    /// 的 scatter-gather 缓冲序列，body 字节直接引用 message 的 buffer_body 数据
    /// 零拷贝落地；consume(n) 推进状态。write 驱动循环在头部与首块 body 同时就绪
    /// 时（合并写路径）一次写出全部字节，与 Beast serializer 的合并写语义一致。
    class response_serializer
    {
      public:
        explicit response_serializer(response_message& msg);

        response_message&
        get() noexcept
        {
            return msg_;
        }
        response_message const&
        get() const noexcept
        {
            return msg_;
        }

        bool
        is_header_done() const noexcept
        {
            return header_done_;
        }
        bool
        is_done() const noexcept
        {
            return done_;
        }

        /// 只准备头部字节（供 write_header 使用）。
        void prepare_header();
        /// 准备下一批待写字节；需要新的 body 输入时 ec 置为 need_buffer。
        void prepare(boost::system::error_code& ec);

        std::span<net::const_buffer const> buffers() const noexcept;
        void consume(std::size_t n);

      private:
        enum class piece_kind : std::uint8_t
        {
            header,
            body,
            other,
        };

        void ensure_header_built();
        void build_header();
        void add_piece(net::const_buffer buf, piece_kind kind);
        void format_chunk_prefix(std::size_t size);

        response_message& msg_;
        std::pmr::string header_buf_;
        std::size_t header_off_ = 0;
        bool header_built_ = false;
        bool header_done_ = false;
        bool done_ = false;
        bool chunked_ = false;
        bool complete_pending_ = false;

        char chunk_prefix_[24] = {};
        std::size_t chunk_prefix_len_ = 0;

        std::array<net::const_buffer, 6> bufs_ {};
        std::array<piece_kind, 6> kinds_ {};
        std::size_t piece_head_ = 0;
        std::size_t piece_count_ = 0;
    };

    /// 驱动 response_serializer 把头部写完（等价 http::async_write_header）。
    net::awaitable<void> async_write_response_header(http_stream& stream,
                                                     response_serializer& sr,
                                                     boost::system::error_code& ec);

    /// 驱动 response_serializer 写出直到完成或需要新的 body 输入
    /// （等价 http::async_write；需要输入时 ec 为 need_buffer）。
    net::awaitable<void> async_write_response(http_stream& stream,
                                              response_serializer& sr,
                                              boost::system::error_code& ec);
} // namespace httplib::detail
