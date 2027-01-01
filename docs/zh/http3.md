# HTTP/3（服务端 / 客户端）

> 返回 [README](../../README.md)

服务端与客户端都可选启用 HTTP/3（RFC 9114，基于 QUIC）：服务端经 `listen_tls()` 在同一端口
（或仅 UDP 端口）上接受 QUIC 连接；客户端使用显式 **http3 prior-knowledge** 直连 QUIC 端点。
HTTP/1、HTTP/2、HTTP/3 是三个平级前端：路由、中间件、handler、DTO、流式响应与超时/大小限制等
业务层代码无需改动。默认编译不包含 HTTP/3，需显式开启。

```bash
cmake .. -DHTTPLIB_ENABLED_HTTP3=ON -DHTTPLIB_ENABLED_SSL=ON
# 需要 OpenSSL（QUIC TLS 后端）与 ngtcp2 / nghttp3（vcpkg: ngtcp2[ssl], nghttp3）
```

```cpp
server::http_server svr;
svr.set_ssl_file("server.crt", "server.key", "password");

// 仅 HTTP/3：不创建 TCP acceptor，只监听 UDP/QUIC
svr.listen_tls("127.0.0.1", 8443, server::http_protocol::http3);

// 同端口 TCP(TLS) + UDP(QUIC) 并存：TCP 侧按 ALPN 提供 h2 / http/1.1，
// HTTP/1 与 HTTP/2 响应自动携带 Alt-Svc 指向同一端口
svr.listen_tls("127.0.0.1", 8444,
               server::http_protocol::http1 | server::http_protocol::http3);
svr.listen_tls("127.0.0.1", 8445,
               server::http_protocol::http2 | server::http_protocol::http3);

// 客户端：显式 http3 prior-knowledge（TLS 端点上 http3 只能单独选择）
client::http_client c(ex, "example.com", 8443, url::scheme::tls);
c.set_verify_ssl(false);                          // 或配置 CA
c.set_http_protocol(client::http_protocol::http3);
```

## 范围

- **服务端**：`http3` 位只能随 `listen_tls()` 使用（QUIC 强依赖 TLS 1.3 握手）；`listen()`
  （明文监听）携带 `http3` 位在配置期抛 `std::invalid_argument`。包含 `http3` 且同时含
  `http1`/`http2` 时，同一端口先绑 TCP acceptor，再在相同端口打开 UDP/QUIC 监听；仅 `http3`
  时只开 UDP。端口为 0 时由 TCP（或仅 UDP 时首个核）绑定后各核复用同一端口。未启用
  `HTTPLIB_ENABLED_HTTP3` 时选择 `http3` 在配置期抛 `protocol_not_supported`（`HTTPLIB_ENABLED_HTTP3`
  隐含要求 `HTTPLIB_ENABLED_SSL`）。
- **Alt-Svc 注入**：`set_alt_svc(bool)` 默认开启。监听协议集合包含 `http3` 时，HTTP/1 与 HTTP/2
  响应在响应头尚未发送且用户未自行设置 `Alt-Svc` 的前提下自动携带 `Alt-Svc: h3=":<port>"; ma=86400`；
  HTTP/3 响应自身不再注入。关闭开关或未监听 `http3` 时完全不注入。
- **客户端**：仅支持显式 http3 prior-knowledge，不做 Alt-Svc 自动发现与升级——拿到 `Alt-Svc`
  头后自行决定是否以 `http3` 重建/获取连接。明文端点选择 `http3`、TLS 端点将 `http3` 与
  `http1`/`http2` 混选都抛 `std::invalid_argument`；未启用 HTTP/3 时选择 `http3` 抛
  `protocol_not_supported`。连接池按协议集合分组，`http3` 位天然独占一条路由；借出句柄经
  `set_http_protocol()` 切换时按协议选择 TCP/TLS 连接或 UDP QUIC 连接。
- **传输**：QUIC/UDP 收发由 ngtcp2 驱动，HTTP/3 帧化由 nghttp3 驱动；TLS 1.3 + ALPN `h3`，
  证书/私钥与 TCP TLS 监听共用 `set_ssl` 配置（内部另建一份 QUIC 专用 `SSL_CTX`）。

## 语义与限制

- 每条 QUIC 双向 stream 独立映射为一个 `request` / `response`，拥有独立的 arena、请求体缓冲、
  读/写超时与错误状态；handler 经同一个 `dispatcher` 分发。多路复用并发执行，互不阻塞。
- 请求 / 响应体经 QUIC 流控传输：接收侧在业务真正读走请求体字节后归还流/连接窗口，发送方向
  窗口耗尽时反压挂起；`set_body_limit` / `set_header_limit` 同样生效，声明长度超限回 `413`、
  头部超限回 `431`、格式错误回 `400`（延迟到帧 flush 后提交，遵守「回调内不写包」约束）。
- 客户端请求结束后若服务端尚未读尽请求体，服务端以 `STOP_SENDING(NO_ERROR)` 停止读取（避免
  RESET 丢弃未确认的响应数据）；单流读超时到期只重置该 stream，连接与其他流保持可用。
- 客户端 `http3` 连接是一条已连接的 UDP socket：建连在首次请求时单飞完成（QUIC/TLS 握手 +
  HTTP/3 就绪后返回首个交换），握手完成后同一 `http_client` 上的并发请求各占一条 QUIC 双向流，
  可经 `httplib::util::when_all` 等在同连接上多路复用；单流超时只取消该 stream，连接与其他流
  保持可用。`async_is_alive()` 即 `is_open()`（UDP 无 TCP 式探活）；QUIC 拥塞控制由 ngtcp2 处理，
  第一版不支持应用层限速 setter（调用为空操作）。
- 服务端线程模型：POSIX 上每核一个 UDP socket（`SO_REUSEPORT`，内核按四元组把同一连接的
  数据报固定到同一核）；Windows 上仅 core 0 一个 UDP socket，全部 HTTP/3 会话落在 core 0。
  会话由 CID 路由：数据报先查 CID 表，未命中且为可接受的 Initial 包时新建会话。
- 已知限制（后续可补）：不支持 0-RTT、不做 HTTP/3 datagrams、不做 WebSocket over h3
  （`CONNECT`/升级仍是 HTTP/1.1 专属）、客户端不做基于 Alt-Svc 的自动协议升级。

## 实现位置

- `lib/http/http3_bridge.*`：服务端与客户端共用的 ngtcp2/nghttp3 同步核心（数据报收发、握手
  推进、头/数据回调、流控归还、请求/响应提交、连接关闭；`role::server` / `role::client`，
  ngtcp2/nghttp3/OpenSSL 类型只留在 `.cpp`）。
- `lib/server/http3/quic_listener.*`：每核 UDP 监听（CID 路由、Initial 接受、发送缓冲保活）。
- `lib/server/http3/http3_session.*`：连接级 QUIC 会话前端（ expiry 定时驱动、延迟动作队列、
  读空闲与停机），`http3_exchange.*` 为单 stream 的 `http_exchange` 实现。
- `lib/client/http3/quic_connection.*`：客户端已连接 UDP socket（与 `client_connection` 同构）。
- `lib/client/http3/http3_frontend.*` / `http3_exchange.*`：客户端前端（单循环收发 + 定时器、
  单飞建连与握手等待）与单流 `client_exchange` 实现。
- `lib/server/core/alt_svc.hpp`：HTTP/1 与 HTTP/2 前端共用的 Alt-Svc 注入判定。
- `lib/server/core/connection.hpp` 的 `server_connection` / `lib/client/core/frontend_base.hpp`
  的 `client_frontend_base<Derived, Connection>`：三个协议前端与 HTTP/1、HTTP/2 平级共用的接缝。
