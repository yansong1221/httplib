#pragma once
#include "http/body_segment.hpp"
#include "http/message.h"
#include "httplib/forward.hpp"
#include <array>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <string>
#include <type_traits>

namespace httplib::detail
{
    class http_stream;
}

namespace httplib::http
{
    using httplib::detail::http_stream;

    /// HTTP/1.x 消息序列化器（Message 为 request_message 请求或 response_message 响应）。
    ///
    /// 一次 prepare() 准备「头剩余 + 分帧前缀 + body 数据 + 分帧后缀 + 终止块」
    /// 的 scatter-gather 缓冲序列，body 字节直接引用消息的 buffer_body 数据
    /// 零拷贝落地；consume(n) 推进状态。write 驱动循环把头部、分帧与整批 body
    /// 段放进同一次写出。
    template <class Message>
    class serializer
    {
      public:
        explicit serializer(Message& msg);

        Message&
        get() noexcept
        {
            return msg_;
        }
        Message const&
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

        /// split(true) 时 prepare() 在头部写完前只产出头部字节（客户端头/体分步写）。
        void
        split(bool value) noexcept
        {
            split_ = value;
        }

        /// 原地重置到下一条消息；保留 header_buf_ 容量供连接级复用。
        void
        reset() noexcept
        {
            header_buf_.clear();
            header_off_ = 0;
            header_built_ = false;
            header_done_ = false;
            done_ = false;
            chunked_ = false;
            complete_pending_ = false;
            split_ = false;
            chunk_prefix_len_ = 0;
            piece_head_ = 0;
            piece_count_ = 0;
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

        /// 响应头稳定前缀缓存（起始行 + 前两个字段）；同形态 keep-alive 响应直接
        /// memcpy 前缀，省去每请求重复的 to_chars 与逐字段拼装。
        struct response_header_cache
        {
            std::pmr::string prefix;
            std::array<std::pmr::string, 2> names;
            std::array<std::pmr::string, 2> values;
            std::size_t count = 0;
            unsigned version = 0;
            int result = 0;
            std::string reason;

            explicit response_header_cache(std::pmr::memory_resource* mr)
                : prefix(mr)
                , names { std::pmr::string(mr), std::pmr::string(mr) }
                , values { std::pmr::string(mr), std::pmr::string(mr) }
            {
            }
        };
        struct empty_header_cache
        {
        };

        static auto
        init_cache(std::pmr::memory_resource* mr)
        {
            if constexpr (std::is_same_v<Message, response_message>)
            {
                return response_header_cache(mr);
            }
            else
            {
                (void)mr;
                return empty_header_cache {};
            }
        }

        void ensure_header_built();
        void build_header();
        void add_body_pieces(typename Message::body_value_type& body);
        void add_piece(net::const_buffer buf, piece_kind kind);
        void format_chunk_prefix(std::size_t size);

        Message& msg_;
        std::pmr::string header_buf_;
        [[no_unique_address]] std::conditional_t<std::is_same_v<Message, response_message>,
                                                 response_header_cache,
                                                 empty_header_cache> header_cache_;
        std::size_t header_off_ = 0;
        bool header_built_ = false;
        bool header_done_ = false;
        bool done_ = false;
        bool chunked_ = false;
        bool complete_pending_ = false;
        bool split_ = false;

        char chunk_prefix_[24] = {};
        std::size_t chunk_prefix_len_ = 0;

        // 头部/分帧前缀/多段 body/CRLF/终止块：最多 8 段 body + 4 个框架片段。
        std::array<net::const_buffer, 16> bufs_ {};
        std::array<piece_kind, 16> kinds_ {};
        std::size_t piece_head_ = 0;
        std::size_t piece_count_ = 0;
    };

    using request_serializer = serializer<request_message>;
    using response_serializer = serializer<response_message>;

    /// 把一批有序 body 段绑定成消息 body 的 parts 视图（最多 @ref max_parts 段），
    /// 让 serializer 在一次写出中做 scatter-gather。析构时清空视图，避免悬垂的
    /// parts 指针留在消息上。段数超过上限时由调用方事先退回逐段写出。
    class body_parts_binding
    {
      public:
        static constexpr std::size_t max_parts = 8;

        body_parts_binding(buffer_body::value_type& body,
                           std::span<httplib::http::body_segment const> segments,
                           bool more) noexcept
            : body_(body)
        {
            assert(segments.size() <= max_parts);
            std::size_t total = 0;
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                parts_[i] = segments[i].data;
                total += parts_[i].size();
            }
            body_.data = nullptr;
            body_.size = total;
            body_.more = more;
            body_.parts = std::span<net::const_buffer const>(parts_.data(), segments.size());
        }

        ~body_parts_binding() noexcept
        {
            body_.parts = {};
            body_.data = nullptr;
            body_.size = 0;
        }

        body_parts_binding(body_parts_binding const&) = delete;
        body_parts_binding& operator=(body_parts_binding const&) = delete;

      private:
        buffer_body::value_type& body_;
        std::array<net::const_buffer, max_parts> parts_ {};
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

    /// 驱动 request_serializer 把头部写完。
    net::awaitable<void> async_write_request_header(http_stream& stream,
                                                    request_serializer& sr,
                                                    boost::system::error_code& ec);

    /// 驱动 request_serializer 写出直到完成或需要新的 body 输入。
    net::awaitable<void> async_write_request(http_stream& stream,
                                             request_serializer& sr,
                                             boost::system::error_code& ec);

    /// 单步写出（客户端 strand 驱动的一轮 prepare + write_some + consume）。
    /// @return 本次消费的字节数；已结束、需要输入或出错时为 0（出错见 @p ec）。
    net::awaitable<std::size_t> async_write_request_some(http_stream& stream,
                                                         request_serializer& sr,
                                                         boost::system::error_code& ec);
} // namespace httplib::http
