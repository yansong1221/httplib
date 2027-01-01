#pragma once
#include "http/http2_bridge.hpp"

namespace httplib::server
{
    /**
     * @brief 服务端 nghttp2 桥接器：在共用核心上提供响应 / 信息响应 / 仅状态提交。
     *
     * 会话创建、帧收发、流控与回调转发由 @ref httplib::http::http2_bridge 统一实现，
     * 这里只补充服务端方向的提交方法。
     */
    class http2_bridge final : public httplib::http::http2_bridge
    {
      public:
        using host = httplib::http::http2_bridge::host;

        explicit http2_bridge(host& owner) noexcept;

        /// 提交响应 HEADERS（msg 中的逐跳头会按 RFC 9113 过滤）。
        /// end_stream_with_headers 为真时 HEADERS 直接带 END_STREAM（无响应体的响应/HEAD）。
        bool submit_response(std::int32_t stream_id,
                             httplib::http::response_message const& msg,
                             bool end_stream_with_headers) noexcept;
        /// 提交 1xx 信息响应 HEADERS（不带 END_STREAM，不关闭发送方向）。
        bool submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept;
        /// 提交仅含 :status 的空响应（用于协议级拒绝，如 400/431）。
        bool submit_status_only(std::int32_t stream_id, unsigned int status_code) noexcept;
    };
} // namespace httplib::server
