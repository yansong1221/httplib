#pragma once
#include "http/message.h"
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <llhttp.h>
#include <memory_resource>
#include <optional>
#include <string>

namespace httplib::server
{
    /** 服务端请求解析器（llhttp 驱动）。

        头部由 llhttp 解析并填充到私有 HTTP 消息模型（字段集合按请求 arena 分配），
        与既有 request 接口保持同一数据形态；body 不再经过 flat_buffer 中转：
          - Content-Length：由 session 直接从流读入调用方目标缓冲；
          - chunked：llhttp 只负责分帧，on_body 把负载直接写入调用方目标缓冲。

        解析在 headers_complete 回调处暂停（HPE_PAUSED），以便把头部之后的字节
        原样留给 session 的连接级读缓冲：它们可能是 body 前缀，也可能是管道化的
        下一个请求。
    */
    class server_request_parser
    {
      public:
        using message_type = httplib::http::message;

        enum class body_mode
        {
            none,
            content_length,
            chunked,
        };

        server_request_parser(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit);
        ~server_request_parser();

        server_request_parser(server_request_parser const&) = delete;
        server_request_parser& operator=(server_request_parser const&) = delete;
        server_request_parser(server_request_parser&& other) noexcept;

        /// 原地重置到下一条请求；保留 message_ 字段集合与暂存字符串的容量。
        void
        restart(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit);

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

        std::optional<std::uint64_t>
        content_length() const noexcept
        {
            return content_length_;
        }

        bool
        headers_done() const noexcept
        {
            return headers_done_;
        }

        bool
        is_done() const noexcept
        {
            return body_done_;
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

        /// 喂入原始头部字节；停在头部结束处，返回实际消费字节数。
        std::size_t feed_head(char const* data, std::size_t len, boost::system::error_code& ec);

        /// Content-Length body：由调用方直接读入目标缓冲后递减剩余长度。
        void consume_content_body(std::size_t n) noexcept;

        /// chunked body：首次喂入前解除头部暂停。
        void resume_chunked() noexcept;

        struct chunk_result
        {
            std::size_t consumed = 0;
            std::size_t produced = 0;
        };

        /// 喂入 chunked 原始字节，把解帧后的负载直接写入 out。
        /// 调用方保证 len <= out_capacity（负载产出不会超过输入长度）。
        chunk_result feed_chunked(char const* data,
                                  std::size_t len,
                                  char* out,
                                  std::size_t out_capacity,
                                  boost::system::error_code& ec);

      private:
        static server_request_parser&
        from(llhttp_t* p) noexcept
        {
            return *static_cast<server_request_parser*>(p->data);
        }

        static llhttp_settings_t const& settings();

        static int on_url(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_field(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_field_complete(llhttp_t* p);
        static int on_header_value(llhttp_t* p, char const* at, std::size_t len);
        static int on_header_value_complete(llhttp_t* p);
        static int on_headers_complete(llhttp_t* p);
        static int on_body(llhttp_t* p, char const* at, std::size_t len);
        static int on_message_complete(llhttp_t* p);

        static boost::system::error_code map_error(llhttp_errno_t err);

        /// 整块规范化请求头直写快路径；成功时更新状态并返回 true，否则不改任何状态。
        bool try_parse_head_fast(char const* data,
                                 std::size_t len,
                                 std::size_t& consumed,
                                 boost::system::error_code& ec);

        std::pmr::memory_resource* arena_ = nullptr;
        std::uint64_t header_limit_ = 0;
        std::uint64_t body_limit_ = 0;
        std::uint64_t header_bytes_ = 0;
        std::uint64_t body_bytes_ = 0;
        std::uint64_t remaining_ = 0;
        std::uint64_t content_length_value_ = 0;
        std::optional<std::uint64_t> content_length_;
        bool headers_done_ = false;
        bool body_done_ = false;
        bool chunk_resumed_ = false;
        bool body_limit_exceeded_ = false;
        bool llhttp_used_ = false;
        body_mode body_mode_ = body_mode::none;

        // feed_chunked() 期间有效：on_body 回调的目标缓冲。
        char* out_ptr_ = nullptr;
        std::size_t out_capacity_ = 0;
        std::size_t out_produced_ = 0;

        llhttp_t llhttp_ {};
        message_type message_;
        std::pmr::string url_;
        std::pmr::string field_;
        // 当前头字段的值缓冲（在 message_ 的 entry 内）：on_header_field_complete
        // 之后到下一次修改 message_ 之前有效，避免把 value 先收进暂存串再复制一遍。
        std::pmr::string* value_sink_ = nullptr;
    };
} // namespace httplib::server
