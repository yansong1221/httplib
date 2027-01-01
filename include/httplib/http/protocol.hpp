#pragma once
#include <cstdint>

namespace httplib
{
    /**
     * @brief HTTP 协议集合（位枚举），服务端监听与客户端连接共用。
     *
     * 用位或组合多个协议。`http2` 表示 TLS + ALPN `h2`，`h2c` 表示明文 prior
     * knowledge，`http3` 表示 QUIC + TLS 1.3（ALPN `h3`，内置 TLS 协商），
     * `http1` 同时适用于明文与 TLS。`none` 作为未指定协议集合的默认
     * 占位符，由使用方决定兼容默认行为；它不能单独表示一个可用协议。
     *
     * 协议位与传输方式的组合约束：服务端 `listen_tls()` 接受 `http1`、`http2`、
     * `http3` 及其组合，`listen()` 明文监听只接受 `http1` 与/或 `h2c`；客户端
     * 明文端点只接受单独的 `http1` 或 `h2c`，TLS 端点接受 `http1`、`http2`、
     * `http1 | http2` 或单独的 `http3`（第一版不支持客户端协议混用/回落）。
     *
     * @par 可选特性
     * 选择 `http2`/`h2c` 需要库启用 `HTTPLIB_ENABLED_HTTP2`，选择 `http3` 需要库
     * 启用 `HTTPLIB_ENABLED_HTTP3`（且要求 `HTTPLIB_ENABLED_SSL`）；未启用时在配置
     * 阶段抛出 `protocol_not_supported`，不会静默降级。
     */
    enum class http_protocol : std::uint8_t
    {
        /// 空集合；作为未指定协议的占位符，使用方据此选择兼容默认行为。
        none = 0,
        /// HTTP/1.x，可用于明文与 TLS。
        http1 = 1u << 0,
        /// HTTP/2 over TLS（ALPN `h2`）。
        http2 = 1u << 1,
        /// HTTP/2 over cleartext（prior knowledge）。
        h2c = 1u << 2,
        /// HTTP/3 over QUIC（内置 TLS 1.3，ALPN `h3`）；仅用于 TLS 端点。
        http3 = 1u << 3,
    };

    /// 合并两个协议集合。
    constexpr http_protocol
    operator|(http_protocol a, http_protocol b) noexcept
    {
        return static_cast<http_protocol>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
    }

    /// 求两个协议集合的交集。
    constexpr http_protocol
    operator&(http_protocol a, http_protocol b) noexcept
    {
        return static_cast<http_protocol>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
    }

    /// @p set 是否包含 @p value 的全部协议位。
    constexpr bool
    has_protocol(http_protocol set, http_protocol value) noexcept
    {
        return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(value)) == static_cast<std::uint8_t>(value);
    }
} // namespace httplib
