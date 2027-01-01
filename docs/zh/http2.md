# HTTP/2（服务端 / 客户端）

> 返回 [README](../../README.md)

服务端与客户端都可选启用 HTTP/2：支持明文 **h2c prior-knowledge**（`PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n`）
与 **TLS ALPN `h2`**。同一个监听端口上，协商 `h2` 的连接进入 HTTP/2 前端，其余仍由 HTTP/1.1
前端处理；路由、中间件、handler、DTO、流式响应与超时/大小限制等业务层代码无需改动。
客户端默认保持 HTTP/1.1，按需显式开启 HTTP/2 或多路复用。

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

// 客户端（配置期接口，与 server 共用 httplib::http_protocol 位枚举）
client::http_client c(ex, "127.0.0.1", 8082);
c.set_http_protocol(client::http_protocol::h2c);                                       // 明文 h2c prior-knowledge
client::http_client tls(ex, "example.com", 8444, url::scheme::tls);
tls.set_http_protocol(client::http_protocol::http2);                                  // TLS 仅 ALPN h2
tls.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2);   // ALPN 优先 h2，回落 HTTP/1.1
```

## 范围

- **服务端与客户端均支持**：`client::http_client` 默认仍为 HTTP/1.1（`none` 等价于 `http1`）；
  通过 `set_http_protocol()` 显式选择协议集合；连接池按 `(host, port, scheme, protocols)`
  分组复用，协议策略作为 `async_acquire()` 参数传入（不合法组合通过句柄错误返回）。明文仅允许
  `http1` 或 `h2c`（不能同时选）；TLS 允许 `http1`、`http2`、`http1 | http2`（ALPN 优先 `h2`，
  未协商出 `h2` 时回落 HTTP/1.1）。配置不合法抛 `std::invalid_argument`；请求了未编译进库的
  能力（`h2c`/`http2` 且未启用 `HTTPLIB_ENABLED_HTTP2`，TLS `http2` 且未启用 SSL）抛
  `protocol_not_supported`。跨 origin 重定向继承原协议集合并重新校验，不合法时请求返回错误。
- **协商方式**：明文只有 prior-knowledge（不实现 `Upgrade: h2c`）；TLS 走 ALPN。服务端显式选择
  `http1 | http2`（或使用旧 `listen_tls()` 默认集合）时，未提供 ALPN 或未协商出 `h2` 的客户端
  回落到 HTTP/1.1；显式选择仅 `http2` 时，未协商出 `h2` 的 TLS 连接直接关闭。选择 `h2c`/`http2`
  但库未启用 `HTTPLIB_ENABLED_HTTP2` 时，监听见配置期抛 `protocol_not_supported`。
- **不支持的逐跳语义**：HTTP/2 上没有 `Connection` / `Keep-Alive` / `Transfer-Encoding` /
  `Upgrade` 等逐跳头（请求与响应方向都会被过滤），因此 WebSocket 升级与 `CONNECT` 隧道仍只适用于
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
- 客户端 HTTP/2 支持同一 `http_client` 上的并发多路复用（每次 `begin_exchange` 分配独立流）、
  eager / lazy 请求与响应流式读写、逐流超时（到期只 `RST_STREAM(CANCEL)` 该流，连接与其他流
  继续可用）、流控窗口背压以及 `close()` 后重连；连接在 `HTTP/2` 会话关闭或出错时统一以错误
  通知在途交换。
- 已知限制（后续可补）：不做服务端推送、不做响应 trailers、不支持 HTTP/2 上的 WebSocket
  扩展 CONNECT、不做 `Upgrade: h2c`（仅 prior-knowledge）。

## 实现位置

- `lib/server/core/connection.hpp`：`server_connection` 协议无关连接接缝（`run()` / `abort()` /
  `check_read_idle()`），HTTP/1、HTTP/2 与 HTTP/3 三条平级前端共同继承（HTTP/3 见 [HTTP/3](http3.md)）。
- `lib/server/core/protocol_detector.*`：中立的接入探测连接，按监听协议集合负责传输协商（混合
  监听的明文/TLS 探测、TLS 握手与 ALPN、h2c 前导字节判定），随后通过 `handoff_connection()` 把同一条
  已注册连接交给 `http1_session` 或 `http2_session`（`active_sessions` 计数不变）。
- `lib/server/core/content_negotiation.hpp`：两个前端共用的压缩内容协商 / Range 判定。
- `lib/server/http1/http1_session.*`：HTTP/1 连接前端，与 `http2_session` 平级；同时承担
  连接级写超时、请求/响应复用槽位以及 WebSocket 升级 / CONNECT 隧道。
- `lib/server/http1/http1_exchange.*`：单请求/响应的 `http_exchange` 实现，只经 `http1_session`
  的公开传输接口交互。
- `lib/http/http2_bridge.*`：服务端与客户端共用的 nghttp2 同步核心（帧收发、流控归还、请求/响应
  头提交、RST/GOAWAY；`role::server` / `role::client`，nghttp2 类型只留在 `.cpp`）。
- `lib/http/http2_util.hpp`：两端共用的 `parse_content_length` / `parse_status` 解析。
- `lib/server/http2/http2_bridge.*`：薄派生，只暴露服务端的提交响应/信息响应/仅状态行接口。
- `lib/server/http2/http2_exchange.*`：单 stream 的 `http_exchange` 实现。
- `lib/server/http2/http2_session.*`：连接级读写循环、每流 `co_spawn`、超时与优雅关闭。
- `lib/client/core/connection.*`：`client_connection` 协议无关客户端连接（strand、resolver、
  host/port/scheme、惰性 TCP/TLS 建连与可选 ALPN、关闭、存活探测、限速、连接阶段超时）。
- `lib/client/core/frontend_base.hpp`：三个客户端前端共用的 `client_frontend_base<Derived>`
  （连接委托、关闭、限速、writer 计数）。
- `lib/client/core/protocol_selector.*`：`validate_client_protocols()` 与 `protocol_selector`
  前端（TLS `http1 | http2` 时按 ALPN 在 `http1_frontend` / `http2_frontend` 间分流）。
- `lib/client/http1/http1_frontend.*` / `http1_exchange.*`：HTTP/1 客户端前端与单飞交换。
- `lib/client/http2/http2_bridge.*`：薄派生，只暴露客户端的 `submit_request`。
- `lib/client/http2/http2_exchange.*`：单流 `client_exchange` 实现（请求体 deferred data
  provider、响应缓冲与流控归还、逐流超时只 RST）。
- `lib/client/http2/http2_frontend.*`：HTTP/2 客户端前端（会话建立与 ALPN 校验、读写循环、
  流表与连接关闭通知、多路复用交换分配）。
- `lib/http/hop_by_hop.hpp`：服务端与客户端共用的逐跳头判定与请求禁止头判断。
