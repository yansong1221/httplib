#pragma once
#include "http/chunked_decoder.h"
#include "http/head_parser.hpp"
#include "http/message.h"
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::http
{
    /** HTTP/1 响应解析器（picohttpparser 驱动）。

        头部由 picohttpparser 解析并填充到私有 response_message；body 支持
        Content-Length / chunked / 连接关闭定界（HTTP/1.0 或未声明长度）三种模式：
          - Content-Length：调用方直接读入 response_message.body() 指定的目标缓冲；
          - chunked：内部分帧状态机把负载直接写入目标缓冲；
          - EOF 定界：逐块写入目标缓冲，finish_eof() 时标记完成。

        解析在头部结束处停止，头部之后的字节留给连接级读缓冲；后续 body 读取按模式推进。
    */
    class response_parser : public detail::head_parser<response_parser>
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

        /// 连接是否可复用：close 定界或 Connection: close / HTTP/1.0 无 keep-alive 时为 false。
        bool keep_alive() const noexcept;

        body_mode
        kind() const noexcept
        {
            return body_mode_;
        }

        /// 喂入原始 body 字节（含 chunked 分帧字节），把负载写入 get().body() 指定的目标缓冲，
        /// 同时推进 body.data / body.size；返回实际消费的输入字节数。
        std::size_t feed_body(char const* data, std::size_t len, boost::system::error_code& ec);

        /// 对端关闭写方向（EOF）：close 定界模式标记完成；其余模式未完成时报错。
        void finish_eof(boost::system::error_code& ec) noexcept;

      private:
        template <class>
        friend class detail::head_parser;

        bool try_parse_head(char const* data,
                            std::size_t len,
                            bool allow_borrow,
                            std::size_t last_len,
                            std::size_t& consumed,
                            bool& incomplete,
                            boost::system::error_code& ec);

        /// 头部解析成功后检查声明的 Content-Length 是否超过 body_limit。
        void check_head_body_limit_impl(boost::system::error_code& ec);

        std::size_t feed_chunked(char const* data, std::size_t len, boost::system::error_code& ec);

        message_type message_;
        bool skip_ = false;
        body_mode body_mode_ = body_mode::none;
    };
} // namespace httplib::http
