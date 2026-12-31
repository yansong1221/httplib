#pragma once
#include "http/message.h"
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <llhttp.h>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::http
{
    /** HTTP/1 响应解析器（llhttp 驱动）。

        头部由 llhttp 解析并填充到私有 response_message；body 支持
        Content-Length / chunked / 连接关闭定界（HTTP/1.0 或未声明长度）三种模式：
          - Content-Length：调用方直接读入 response_message.body() 指定的目标缓冲；
          - chunked：llhttp 只负责分帧，on_body 把负载直接写入目标缓冲；
          - EOF 定界：逐块写入目标缓冲，finish_eof() 时标记完成。

        解析在 headers_complete 回调处暂停（HPE_PAUSED），头部之后的字节留给
        连接级读缓冲；后续 body 读取按模式推进。
    */
    class response_parser
    {
      public:
        using message_type = response_message;

        enum class body_mode
        {
            none,
            content_length,
            chunked,
            eof,
        };

        response_parser();
        ~response_parser();

        response_parser(response_parser const&) = delete;
        response_parser& operator=(response_parser const&) = delete;
        response_parser(response_parser&& other) noexcept;
        response_parser& operator=(response_parser&& other) noexcept;

        message_type&
        get() noexcept
        {
            return message_;
        }

        message_type const&
        get() const noexcept
        {
            return message_;
        }

        /// HEAD 响应：头部完成后直接视为消息结束（忽略 Content-Length 声明的 body）。
        void
        skip(bool value) noexcept
        {
            skip_ = value;
        }

        void
        header_limit(std::uint64_t value) noexcept
        {
            header_limit_ = value;
        }

        void
        body_limit(std::uint64_t value) noexcept
        {
            body_limit_ = value;
        }

        bool
        is_header_done() const noexcept
        {
            return headers_done_;
        }

        bool
        is_done() const noexcept
        {
            return body_done_;
        }

        /// 连接是否可复用：close 定界或 Connection: close / HTTP/1.0 无 keep-alive 时为 false。
        bool keep_alive() const noexcept;

        std::optional<std::uint64_t>
        content_length() const noexcept
        {
            return content_length_;
        }

        body_mode
        kind() const noexcept
        {
            return body_mode_;
        }

        std::uint64_t
        body_remaining() const noexcept
        {
            return remaining_;
        }

        /// 是否已收到过属于本消息的任何字节（EOF 时用于区分 end_of_stream / partial_message）。
        bool
        got_some() const noexcept
        {
            return header_bytes_ > 0 || body_bytes_ > 0;
        }

        /// 喂入原始头部字节；停在头部结束处，返回实际消费字节数。
        std::size_t feed_head(char const* data, std::size_t len, boost::system::error_code& ec);

        /// 喂入原始 body 字节（含 chunked 分帧字节），把负载写入 get().body() 指定的目标缓冲，
        /// 同时推进 body.data / body.size；返回实际消费的输入字节数。
        std::size_t feed_body(char const* data, std::size_t len, boost::system::error_code& ec);

        /// 对端关闭写方向（EOF）：close 定界模式标记完成；其余模式未完成时报错。
        void finish_eof(boost::system::error_code& ec) noexcept;

      private:
        static response_parser&
        from(llhttp_t* p) noexcept
        {
            return *static_cast<response_parser*>(p->data);
        }

        static llhttp_settings_t const& settings();

        static int on_status(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_field(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_value(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_value_complete(llhttp_t* p);
        static int on_headers_complete(llhttp_t* p);
        static int on_body(llhttp_t* p, char const* at, std::size_t len);
        static int on_message_complete(llhttp_t* p);

        static boost::system::error_code map_error(llhttp_errno_t err);

        std::size_t feed_chunked(char const* data, std::size_t len, boost::system::error_code& ec);
        void resume_chunked() noexcept;

        llhttp_t llhttp_ {};
        message_type message_;
        std::string reason_;
        std::string field_;
        std::string value_;

        std::uint64_t header_limit_ = 65536;
        std::uint64_t body_limit_ = 1024ULL * 1024 * 1024;
        std::uint64_t header_bytes_ = 0;
        std::uint64_t body_bytes_ = 0;
        std::uint64_t remaining_ = 0;
        std::optional<std::uint64_t> content_length_;
        bool headers_done_ = false;
        bool body_done_ = false;
        bool skip_ = false;
        bool chunk_resumed_ = false;
        bool body_limit_exceeded_ = false;
        body_mode body_mode_ = body_mode::none;

        // feed_chunked() 期间有效：on_body 回调的目标缓冲。
        char* out_ptr_ = nullptr;
        std::size_t out_capacity_ = 0;
        std::size_t out_produced_ = 0;
    };
} // namespace httplib::http
