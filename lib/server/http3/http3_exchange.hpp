#pragma once
#include "http/http3_bridge.hpp"
#include "server/core/stream_exchange_base.hpp"

namespace httplib::server
{
    class http3_session;

    /// HTTP/3 协议契约（语义见 stream_exchange_base）。
    struct http3_stream_exchange_traits
    {
        using stream_id_t = std::int64_t;
        using reset_code_t = std::uint64_t;
        static constexpr unsigned protocol_version = 30;
        /// RFC 9114 §4.2：HTTP/3 请求不得携带 TE 头。
        static constexpr bool allow_te_trailers = false;
        static constexpr std::ptrdiff_t data_deferred = http::http3_bridge::data_deferred;
        static constexpr std::uint32_t data_flag_eof = http::http3_bridge::data_flag_eof;
    };

    /**
     * @brief HTTP/3 单条双向流上的请求/响应交换。
     *
     * 全部交换逻辑由共用基类 @ref stream_exchange_base 承载；本类型只提供
     * HTTP/3 协议契约（@ref http3_stream_exchange_traits）。请求头/请求体由
     * @ref http3_session 从 nghttp3 回调喂入，响应头/响应体经会话提交为
     * HTTP/3 帧（带 QUIC 流控与反压）。每条流持有独立的 request arena、
     * 请求/响应消息与等待事件，互不影响；所有成员只在所属核线程上访问。
     */
    class http3_exchange final
        : public stream_exchange_base<http3_exchange, http3_session, http3_stream_exchange_traits>
    {
      public:
        http3_exchange(http3_session& connection,
                       server_context const& context,
                       std::int64_t stream_id,
                       std::uint64_t header_limit,
                       std::uint64_t body_limit) noexcept
            : stream_exchange_base(connection, context, stream_id, header_limit, body_limit)
        {
        }

        ~http3_exchange() override = default;

        http3_exchange(http3_exchange const&) = delete;
        http3_exchange& operator=(http3_exchange const&) = delete;
    };
} // namespace httplib::server
