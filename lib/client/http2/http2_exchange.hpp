#pragma once
#include "client/core/stream_exchange_base.hpp"
#include "client/http2/http2_bridge.hpp"
#include "client/http2/http2_frontend.hpp"

namespace httplib::client
{
    class http2_frontend;

    /// HTTP/2 协议契约（语义见 stream_exchange_base）。
    struct http2_stream_exchange_traits
    {
        using stream_id_t = std::int32_t;
        using reset_code_t = std::uint32_t;
        /// HTTP/2 流 ID 从 1 开始，0 是合法的「未提交」哨兵。
        static constexpr std::int32_t no_stream_id = 0;
        /// RFC 9113：HTTP/2 连接上 101 升级是协议错误。
        static constexpr bool forbid_101_upgrade = true;
        static constexpr std::uint32_t cancel_code = http2_bridge::cancel;
        static constexpr std::ptrdiff_t data_deferred = http2_bridge::data_deferred;
        static constexpr std::uint32_t data_flag_eof = http2_bridge::data_flag_eof;
    };

    /**
     * @brief HTTP/2 单条 stream 上的客户端请求/响应交换。
     *
     * 全部交换逻辑由共用基类 @ref stream_exchange_base 承载；本类型只提供
     * HTTP/2 协议契约（@ref http2_stream_exchange_traits）和复位错误码到客户端
     * 错误码的映射。每条 stream 独立计时：超时只对本流提交 RST_STREAM(CANCEL)，
     * 不影响同连接其他流。
     */
    class http2_exchange final
        : public stream_exchange_base<http2_exchange, http2_frontend, http2_stream_exchange_traits>
    {
      public:
        http2_exchange(std::shared_ptr<http2_frontend> frontend,
                       std::shared_ptr<client_config> config,
                       net::any_io_executor executor) noexcept
            : stream_exchange_base(std::move(frontend), std::move(config), std::move(executor))
        {
        }

        /// @brief 对端 RST_STREAM 错误码 → 客户端错误码。
        static boost::system::error_code stream_error(std::uint32_t code) noexcept;
    };
} // namespace httplib::client
