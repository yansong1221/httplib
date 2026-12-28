# WebSocket

> Back to [README](../../README.md)


## Server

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

`websocket_conn` also exposes `ping()` / `async_ping()`, `close()` / `async_close(reason)`, `abort()`, and `http_request()` for the handshake request. Middleware aspects are not applied to WebSocket handlers; authenticate inside the open handler using `conn->http_request()` if needed. When registered on a `router.group()` child handle, the route inherits only the path prefix and bypasses group middleware.

## Client

```cpp
#include <httplib/client/ws_client.hpp>

client::ws_client ws(ex, "127.0.0.1", 8080, url::scheme::plain);

ws.run(
    "/ws",
    [](boost::system::error_code ec) -> net::awaitable<void> { co_return; },
    [](websocket_message msg) -> net::awaitable<void> { co_return; },
    []() -> net::awaitable<void> { co_return; });

// With custom handshake headers
httplib::headers hdrs;
hdrs.set(httplib::http::field::authorization, "Bearer my-token");
ws.run("/ws", open, msg, close, hdrs);
```

Individual operations are also available: `async_connect(target, headers, timeout, ec)`,
`async_send(msg, ec)`, `async_read(msg, ec)`, `async_ping(msg, ec)`,
`async_pong(msg, ec)`, `async_close()`, plus non-blocking `send` / `ping`
returning `std::future<error_code>`; `close()` returns `std::future<void>`
(best-effort). `set_verify_ssl()` / `set_ca_cert()` are honored on the next connection.

A `websocket_message` owns its payload and carries the frame type
(`msg.is_text()` / `msg.is_binary()`, payload via `msg.data()` / `msg.view()`).

## Forwarding

```cpp
svr.set_ws_forward("/ws/proxy", "ws://upstream:8080/ws");
// or a dynamic/load-balanced upstream (see Reverse Proxy) with a ws_interceptor_factory
```

`location` uses route matching too: the `"/ws/proxy"` above matches only that exact
path; use `"/ws/*"` to forward its subpaths.
