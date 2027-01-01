#pragma once
#include "client/core/connection.hpp"
#include "client/core/frontend_base.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/protocol.hpp"
#include "httplib/url/scheme.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <future>
#include <memory>
#include <mutex>
#include <string_view>

namespace httplib::client
{
    class quic_connection;

    /**
     * @brief 校验客户端协议集合与端点传输方式是否匹配，并返回规范化集合。
     *
     * 不含抛异常路径，供 @ref http_client::set_http_protocol（据结果抛出）与跨
     * origin 重定向（把不兼容结果作为请求错误返回）共用。
     *
     * @param protocols 用户请求的协议集合；`none` 规范化为 `http1`。
     * @param scheme 端点传输方式。
     * @param normalized 输出规范化后的协议集合（即使失败也会写入规范化值）。
     * @return 成功为空；传输方式不匹配返回 `invalid_argument`（或 `errc` 对应码），
     *         所需特性未启用返回 `protocol_not_supported`。
     */
    boost::system::error_code validate_client_protocols(httplib::http_protocol protocols,
                                                        httplib::url::scheme scheme,
                                                        httplib::http_protocol& normalized) noexcept;

    /// 按规范化后的协议集合构造对应前端（http1 / http2 / 混合 TLS 选择器）。
    std::shared_ptr<client_frontend> make_client_frontend(std::shared_ptr<client_connection> connection,
                                                          httplib::http_protocol protocols,
                                                          httplib::url::scheme scheme);

    /// QUIC 形态重载：仅支持显式 `http_protocol::http3`（TLS 端点单独使用）。
    std::shared_ptr<client_frontend> make_client_frontend(std::shared_ptr<quic_connection> connection,
                                                          httplib::http_protocol protocols,
                                                          httplib::url::scheme scheme);

    /**
     * @brief 客户端版协议选择前端（对应服务端 protocol_detector）。
     *
     * 用于 TLS `http1 | http2` 混合集合：建连前设置 ALPN 列表（`h2` 优先、
     * `http/1.1` 次之），握手后按选中协议把已建立连接交给 http1_frontend 或
     * http2_frontend；未协商出 `h2` 且允许 http1 时回落 HTTP/1。首请求与断连后
     * 的重连都由本前端重新协商并替换活动前端。
     */
    class protocol_selector final : public client_frontend_base<protocol_selector>
    {
      public:
        protocol_selector(std::shared_ptr<client_connection> connection, httplib::http_protocol protocols);
        ~protocol_selector() override;

        protocol_selector(protocol_selector const&) = delete;
        protocol_selector& operator=(protocol_selector const&) = delete;

        // ---- client_frontend ----
        bool has_active_session() const override;
        net::awaitable<void> async_close() override;
        net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                        boost::system::error_code& ec) override;

      private:
        net::awaitable<void> ensure_active(boost::system::error_code& ec);
        std::shared_ptr<client_frontend> current_frontend() const;

        httplib::http_protocol protocols_;
        mutable std::mutex active_mutex_;
        std::shared_ptr<client_frontend> active_;
    };
} // namespace httplib::client
