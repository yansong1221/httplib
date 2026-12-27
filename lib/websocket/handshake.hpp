#pragma once

// WebSocket 握手所需的纯计算工具：SHA-1（RFC 3174）、Base64 与
// Sec-WebSocket-Key / Sec-WebSocket-Accept（RFC 6455 §4.1）。不依赖 OpenSSL，
// 未启用 SSL 的构建同样可用。

#include <string>
#include <string_view>

namespace httplib::websocket
{
    /// 原始 20 字节 SHA-1 摘要。
    std::string sha1(std::string_view data);

    /// 标准 Base64（带 '=' 填充）。
    std::string base64_encode(std::string_view data);

    /// 由客户端 Sec-WebSocket-Key 计算服务端 Sec-WebSocket-Accept。
    std::string accept_key(std::string_view client_key);

    /// 生成随机 Sec-WebSocket-Key（16 随机字节的 Base64）。
    std::string make_key();

    /// 生成 n 字节密码学意义不必极强但足够不可预测的随机数据。
    std::string random_bytes(std::size_t n);
} // namespace httplib::websocket
