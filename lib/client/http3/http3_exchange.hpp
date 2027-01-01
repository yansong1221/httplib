#pragma once
#include "client/core/stream_exchange_base.hpp"
#include "client/http3/http3_frontend.hpp"
#include "http/http3_bridge.hpp"

namespace httplib::client
{
    class http3_frontend;

    /// HTTP/3 协议契约（语义见 stream_exchange_base）。
    struct http3_stream_exchange_traits
    {
        using stream_id_t = std::int64_t;
        using reset_code_t = std::uint64_t;
        /// 客户端首个双向流 ID 是 0，不能拿 0 当哨兵，未提交请求时为 -1。
        static constexpr std::int64_t no_stream_id = -1;
        /// HTTP/3 没有 101 升级；信息响应只要求不带 FIN。
        static constexpr bool forbid_101_upgrade = false;
        static constexpr std::uint64_t cancel_code = http::http3_bridge::request_cancelled;
        static constexpr std::ptrdiff_t data_deferred = http::http3_bridge::data_deferred;
        static constexpr std::uint32_t data_flag_eof = http::http3_bridge::data_flag_eof;
    };

    /**
     * @brief HTTP/3 单条双向流上的客户端请求/响应交换。
     *
     * 全部交换逻辑由共用基类 @ref stream_exchange_base 承载；本类型只提供
     * HTTP/3 协议契约（@ref http3_stream_exchange_traits）和复位错误码到客户端
     * 错误码的映射。超时策略与 HTTP/2 相同：超时只对本流提交
     * RESET_STREAM(CANCELLED)，不影响同连接其他流。
     */
    class http3_exchange final
        : public stream_exchange_base<http3_exchange, http3_frontend, http3_stream_exchange_traits>
    {
      public:
        http3_exchange(std::shared_ptr<http3_frontend> frontend,
                       std::shared_ptr<client_config> config,
                       net::any_io_executor executor) noexcept
            : stream_exchange_base(std::move(frontend), std::move(config), std::move(executor))
        {
        }

        /// @brief 对端 RESET_STREAM/STOP_SENDING 错误码 → 客户端错误码。
        static boost::system::error_code stream_error(std::uint64_t code) noexcept;
    };
} // namespace httplib::client
