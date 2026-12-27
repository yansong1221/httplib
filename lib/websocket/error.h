#pragma once

// lib 私有的 WebSocket 协议层错误码与错误条件。
//
// 错误码取值、消息文本与 error_condition 归类复刻自 Boost.Beast
// （boost/beast/websocket/error.hpp 与 impl/error.ipp，Boost Software License 1.0），
// 使原有 boost::beast::websocket::error / condition 的比对语义保持不变。

#include <boost/system/error_code.hpp>
#include <type_traits>

namespace httplib::websocket
{
    enum class error
    {
        // The WebSocket stream was gracefully closed at both endpoints
        closed = 1,

        unused1 = 2, // failed
        unused2 = 3, // handshake_failed

        buffer_overflow,
        partial_deflate_block,
        message_too_big,

        // Handshake failure errors (compare equal to condition::handshake_failed)
        bad_http_version,
        bad_method,
        no_host,
        no_connection,
        no_connection_upgrade,
        no_upgrade,
        no_upgrade_websocket,
        no_sec_key,
        bad_sec_key,
        no_sec_version,
        bad_sec_version,
        no_sec_accept,
        bad_sec_accept,
        upgrade_declined,

        // Protocol errors (compare equal to condition::protocol_violation)
        bad_opcode,
        bad_data_frame,
        bad_continuation,
        bad_reserved_bits,
        bad_control_fragment,
        bad_control_size,
        bad_unmasked_frame,
        bad_masked_frame,
        bad_size,
        bad_frame_payload,
        bad_close_code,
        bad_close_size,
        bad_close_payload
    };

    enum class condition
    {
        handshake_failed = 1,
        protocol_violation
    };

    boost::system::error_code
    make_error_code(error e);

    boost::system::error_condition
    make_error_condition(condition c);
} // namespace httplib::websocket

namespace boost::system
{
    template <>
    struct is_error_code_enum<httplib::websocket::error> : std::true_type
    {
    };

    template <>
    struct is_error_condition_enum<httplib::websocket::condition> : std::true_type
    {
    };
} // namespace boost::system
