#pragma once
#include "http/http2_bridge.hpp"

namespace httplib::client
{
    /**
     * @brief 客户端 nghttp2 桥接器：在共用核心上提供请求提交。
     *
     * 会话创建、帧收发、流控与回调转发由 @ref httplib::http::http2_bridge 统一实现，
     * 这里只补充客户端方向的请求提交方法。
     */
    class http2_bridge final : public httplib::http::http2_bridge
    {
      public:
        using host = httplib::http::http2_bridge::host;

        explicit http2_bridge(host& owner) noexcept;

        /// 提交请求 HEADERS 并返回分配的 stream id；失败返回负值。
        /// end_stream_with_headers 为真时 HEADERS 直接带 END_STREAM（无请求体的请求）。
        std::int32_t submit_request(httplib::http::request_message const& msg,
                                    std::string_view scheme,
                                    std::string_view authority,
                                    bool end_stream_with_headers) noexcept;
    };
} // namespace httplib::client
