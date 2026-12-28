# WebSocket

> 返回 [README](../../README.md)

## 服务端

```cpp
router.set_ws_handler(
    "/ws",
    [](server::websocket_conn::weak_ptr hdl) -> net::awaitable<void> {
        if (auto conn = hdl.lock()) conn->send(websocket_message("Welcome!", false));
        co_return;
    },
    [](server::websocket_conn::weak_ptr hdl, websocket_message msg) -> net::awaitable<void> {
        if (auto conn = hdl.lock()) {
            conn->send(websocket_message(std::format("Echo: {}", msg.view()), msg.is_binary()));
        }
        co_return;
    },
    [](server::websocket_conn::weak_ptr) -> net::awaitable<void> { co_return; });
```

`websocket_conn` 还提供 `ping()` / `async_ping()`、`close()` / `async_close(reason)`、`abort()`，以及用于握手请求的 `http_request()`。WebSocket 处理器不接受中间件 aspect；如需鉴权，可在 open 回调里读取 `conn->http_request()` 自行校验。在 `router.group()` 子路由上注册时只继承路径前缀，不经过组中间件。

## 客户端

```cpp
#include <httplib/client/ws_client.hpp>

client::ws_client ws(ex, "127.0.0.1", 8080, url::scheme::plain);

ws.run(
    "/ws",
    [](boost::system::error_code ec) -> net::awaitable<void> { co_return; },
    [](websocket_message msg) -> net::awaitable<void> { co_return; },
    []() -> net::awaitable<void> { co_return; });

// 自定义握手头
httplib::headers hdrs;
hdrs.set(httplib::http::field::authorization, "Bearer my-token");
ws.run("/ws", open, msg, close, hdrs);
```

也可单独调用各操作：`async_connect(target, headers, timeout, ec)`、
`async_send(msg, ec)`、`async_read(msg, ec)`、`async_ping(msg, ec)`、
`async_pong(msg, ec)`、`async_close()`，以及返回 `std::future<error_code>` 的
非阻塞版本 `send` / `ping`；`close()` 返回 `std::future<void>`（best-effort）。
`set_verify_ssl()` / `set_ca_cert()` 在下次连接时生效。

`websocket_message` 拥有自身负载并携带帧类型
（`msg.is_text()` / `msg.is_binary()`，负载通过 `msg.data()` / `msg.view()` 获取）。

## 转发

```cpp
svr.set_ws_forward("/ws/proxy", "ws://upstream:8080/ws");
// 或使用动态 / 负载均衡上游（见"反向代理"），配合 ws_interceptor_factory
```

`location` 同样按路由模式匹配：上面的 `"/ws/proxy"` 只匹配精确路径，要转发其下
子路径请写 `"/ws/*"`。
