#pragma once
#include "http/chunked_decoder.h"
#include "http/head_parser.hpp"
#include "http/message.h"
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <string>

namespace httplib::http
{
    /** HTTP/1 请求解析器（picohttpparser 驱动）。

        头部由 picohttpparser 解析并填充到私有 HTTP 消息模型（字段集合按请求 arena 分配），
        与既有 request 接口保持同一数据形态；body 不再经过 flat_buffer 中转：
          - Content-Length：由调用方直接从流读入目标缓冲；
          - chunked：内部分帧状态机把负载直接写入调用方目标缓冲。

        解析在头部结束处停止，头部之后的字节原样留给连接级读缓冲：它们可能是
        body 前缀，也可能是管道化的下一个请求。头部跨多次 feed 时在内部缓冲拼接，
        直到凑齐完整头部再解析。
    */
    class request_parser : public detail::head_parser<request_parser>
    {
      public:
        using message_type = httplib::http::request_message;

        enum class body_mode
        {
            none,
            content_length,
            chunked,
        };

        request_parser(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit);
        ~request_parser();

        request_parser(request_parser const&) = delete;
        request_parser& operator=(request_parser const&) = delete;
        request_parser(request_parser&& other) noexcept;

        /// 原地重置到下一条请求；保留 message_ 字段集合与暂存字符串的容量。
        void restart(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit);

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

        body_mode
        kind() const noexcept
        {
            return body_mode_;
        }

        /// Content-Length body：由调用方直接读入目标缓冲后递减剩余长度。
        void consume_content_body(std::size_t n) noexcept;

        /// 兼容旧接口：chunked 模式由内部状态机直接驱动，无需显式恢复。
        void
        resume_chunked() noexcept
        {
        }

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
        template <class>
        friend class detail::head_parser;

        /// 尝试从完整（或部分）头部缓冲解析请求；成功时填充 message_ 与 body 状态。
        /// 返回 true 表示解析成功；返回 false 时若 incomplete 为 true 表示字节还不够，
        /// 否则 ec 带解析错误。allow_borrow 为 true 时头值直接借用缓冲，调用方保证缓冲稳定。
        bool try_parse_head(char const* data,
                            std::size_t len,
                            bool allow_borrow,
                            std::size_t last_len,
                            std::size_t& consumed,
                            bool& incomplete,
                            boost::system::error_code& ec);

        /// 头部解析成功后检查声明的 Content-Length 是否超过 body_limit。
        void check_head_body_limit_impl(boost::system::error_code& ec);

        std::pmr::memory_resource* arena_ = nullptr;
        std::uint64_t content_length_value_ = 0;
        body_mode body_mode_ = body_mode::none;
        message_type message_;
    };
} // namespace httplib::http
