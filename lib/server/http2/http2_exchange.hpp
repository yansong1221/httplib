#pragma once
#include "http/http2_bridge.hpp"
#include "server/core/stream_exchange_base.hpp"

namespace httplib::server
{
    class http2_session;

    /// HTTP/2 协议契约（语义见 stream_exchange_base）。
    struct http2_stream_exchange_traits
    {
        using stream_id_t = std::int32_t;
        using reset_code_t = std::uint32_t;
        static constexpr unsigned protocol_version = 20;
        /// RFC 9113 §8.2.2：请求里的 TE 只允许 "trailers"。
        static constexpr bool allow_te_trailers = true;
        static constexpr std::ptrdiff_t data_deferred = http::http2_bridge::data_deferred;
        static constexpr std::uint32_t data_flag_eof = http::http2_bridge::data_flag_eof;
    };

    /**
     * @brief HTTP/2 单条 stream 上的请求/响应交换。
     *
     * 全部交换逻辑由共用基类 @ref stream_exchange_base 承载；本类型只提供
     * HTTP/2 协议契约（@ref http2_stream_exchange_traits）。请求头/请求体由
     * @ref http2_session 从 nghttp2 回调喂入，响应头/响应体经会话提交为
     * nghttp2 帧（带流控与反压）。每条 stream 持有独立的 request arena、
     * 请求/响应消息与等待事件，互不影响；所有成员只在所属核线程上访问。
     */
    class http2_exchange final
        : public stream_exchange_base<http2_exchange, http2_session, http2_stream_exchange_traits>
    {
      public:
        http2_exchange(http2_session& connection,
                       server_context const& context,
                       std::int32_t stream_id,
                       std::uint64_t header_limit,
                       std::uint64_t body_limit) noexcept
            : stream_exchange_base(connection, context, stream_id, header_limit, body_limit)
        {
        }

        ~http2_exchange() override = default;

        http2_exchange(http2_exchange const&) = delete;
        http2_exchange& operator=(http2_exchange const&) = delete;
    };
} // namespace httplib::server
