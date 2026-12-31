# HTTP/2（服务端）

> 返回 [README](../../README.md)

服务端可选启用 HTTP/2：支持明文 **h2c prior-knowledge**（`PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n`）
与 **TLS ALPN `h2`**。同一个监听端口上，协商 `h2` 的连接进入 HTTP/2 前端，其余仍由 HTTP/1.1
前端处理；路由、中间件、handler、DTO、流式响应与超时/大小限制等业务层代码无需改动。

```bash
cmake .. -DHTTPLIB_ENABLED_HTTP2=ON -DHTTPLIB_ENABLED_SSL=ON   # 需要 nghttp2（vcpkg: nghttp2）
```

```cpp
server::http_server svr;

// 兼容默认：明文监听自动区分 h2c prior-knowledge 与 HTTP/1.1，TLS 监听 ALPN 提供 h2 与 http/1.1
svr.listen("127.0.0.1", 8080);
svr.set_ssl_file("server.crt", "server.key", "password");
svr.listen_tls(8443);

// 显式选择监听协议（传输方式仍由 listen / listen_tls 决定；h2 用于 TLS，h2c 用于明文）
svr.listen("127.0.0.1", 8081, server::http_protocol::http1);                          // 仅明文 HTTP/1
svr.listen("127.0.0.1", 8082, server::http_protocol::h2c);                            // 仅明文 h2c prior-knowledge
svr.listen("127.0.0.1", 8083, server::http_protocol::http1 | server::http_protocol::h2c); // 明文自动识别 h2c / h1
svr.listen_tls("127.0.0.1", 8444, server::http_protocol::http2);                      // TLS 仅 ALPN h2
svr.listen_tls("127.0.0.1", 8445, server::http_protocol::http1);                      // TLS 仅 HTTP/1.1
```

## 范围

- **仅服务端**：客户端 `client::http_client` 仍使用 HTTP/1.1；第一阶段不做客户端 HTTP/2。
- **协商方式**：明文只有 prior-knowledge（不实现 `Upgrade: h2c`）；TLS 走 ALPN。显式选择
  `http1 | http2`（或使用旧 `listen_tls()` 默认集合）时，未提供 ALPN 或未协商出 `h2` 的客户端
  回落到 HTTP/1.1；显式选择仅 `http2` 时，未协商出 `h2` 的 TLS 连接直接关闭。选择 `h2c`/`http2`
  但库未启用 `HTTPLIB_ENABLED_HTTP2` 时，监听见配置期抛 `protocol_not_supported`。
- **不支持的逐跳语义**：HTTP/2 上没有 `Connection` / `Keep-Alive` / `Transfer-Encoding` /
  `Upgrade` 等逐跳头（响应方向会被过滤），因此 WebSocket 升级与 `CONNECT` 隧道仍只适用于
  HTTP/1.1 连接；`HTTPLIB_ENABLED_HTTP2=ON` 时仍建议为 TLS 客户端协商 `http/1.1`。

## 语义与限制

- 每条 stream 独立映射为一个 `request` / `response`，拥有独立的 arena、请求体缓冲、读/写超时
  与错误状态；handler 经同一个 `dispatcher` 分发。多路复用并发执行，互不阻塞。
- 请求 / 响应体经 HTTP/2 流控窗口传输：接收窗口只在业务真正读走请求体字节后归还，发送方向
  在窗口耗尽时反压挂起，不会把未消费 body 无界堆在内存里。`set_body_limit` /
  `set_header_limit` 同样生效：声明长度超限回 `413`，头部超限回 `431`，格式错误回 `400`。
- `HEAD`、`204`、`304` 等无体响应直接把 `END_STREAM` 放在响应 HEADERS 上；`100-continue`
  走 informational HEADERS。响应逐跳头按 RFC 9113 过滤。
- 单流读超时（`set_read_timeout`）到期只对该 stream 发 `RST_STREAM(CANCEL)`，连接与其他流保持
  可用；连接空闲超时与写超时仍沿用服务端配置。
- 停机时先发送 `GOAWAY` 并把待发帧冲刷完再关闭连接；在途 handler 随后收敛退出。
- 已知限制（后续可补）：不做服务端推送、不做响应 trailers、不支持 HTTP/2 上的 WebSocket
  扩展 CONNECT、不做客户端 HTTP/2。

## 实现位置

- `lib/server/core/connection.hpp`：`server_connection` 协议无关连接接缝（`run()` / `abort()` /
  `check_read_idle()`），HTTP/1 与 HTTP/2 两条平级前端共同继承，为后续 HTTP/3 预留。
- `lib/server/core/protocol_detector.*`：中立的接入探测连接，按监听协议集合负责传输协商（混合
  监听的明文/TLS 探测、TLS 握手与 ALPN、h2c 前导字节判定），随后通过 `handoff_connection()` 把同一条
  已注册连接交给 `http1_session` 或 `http2_session`（`active_sessions` 计数不变）。
- `lib/server/core/content_negotiation.hpp`：两个前端共用的压缩内容协商 / Range 判定。
- `lib/server/http1/http1_session.*`：HTTP/1 连接前端，与 `http2_session` 平级；同时承担
  连接级写超时、请求/响应复用槽位以及 WebSocket 升级 / CONNECT 隧道。
- `lib/server/http1/http1_exchange.*`：单请求/响应的 `http_exchange` 实现，只经 `http1_session`
  的公开传输接口交互。
- `lib/server/http2/http2_bridge.*`：nghttp2 同步封装（帧收发、流控归还、提交响应/信息响应/
  RST/GOAWAY）。
- `lib/server/http2/http2_exchange.*`：单 stream 的 `http_exchange` 实现。
- `lib/server/http2/http2_session.*`：连接级读写循环、每流 `co_spawn`、超时与优雅关闭。
