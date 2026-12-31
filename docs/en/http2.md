# HTTP/2 (server)

> Back to [README](../../README.md)

HTTP/2 can be enabled on the server: plaintext **h2c prior-knowledge**
(`PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n`) and **TLS ALPN `h2`** are supported. On the same listening
port, connections that negotiate `h2` enter the HTTP/2 frontend while the rest stay on HTTP/1.1;
routing, middleware, handlers, DTOs, streaming responses and timeout/size limits need no changes.

```bash
cmake .. -DHTTPLIB_ENABLED_HTTP2=ON -DHTTPLIB_ENABLED_SSL=ON   # requires nghttp2 (vcpkg: nghttp2)
```

```cpp
server::http_server svr;

// Compatibility defaults: plaintext listener distinguishes h2c prior-knowledge from HTTP/1.1;
// TLS listener offers both h2 and http/1.1 via ALPN.
svr.listen("127.0.0.1", 8080);
svr.set_ssl_file("server.crt", "server.key", "password");
svr.listen_tls(8443);

// Explicit protocol selection (transport still comes from listen / listen_tls; h2 is TLS, h2c is plaintext)
svr.listen("127.0.0.1", 8081, server::http_protocol::http1);                          // plaintext HTTP/1 only
svr.listen("127.0.0.1", 8082, server::http_protocol::h2c);                            // plaintext h2c prior-knowledge only
svr.listen("127.0.0.1", 8083, server::http_protocol::http1 | server::http_protocol::h2c); // plaintext auto h2c / h1
svr.listen_tls("127.0.0.1", 8444, server::http_protocol::http2);                      // TLS with ALPN h2 only
svr.listen_tls("127.0.0.1", 8445, server::http_protocol::http1);                      // TLS with HTTP/1.1 only
```

## Scope

- **Server only**: `client::http_client` still speaks HTTP/1.1; HTTP/2 on the client is out of scope
  for this first stage.
- **Negotiation**: plaintext uses prior-knowledge only (no `Upgrade: h2c`); TLS uses ALPN. With
  the explicit `http1 | http2` set (or the legacy `listen_tls()` default set), clients that do not
  offer ALPN or do not select `h2` fall back to HTTP/1.1; with `http2` only, a TLS connection that
  does not negotiate `h2` is closed. Requesting `h2c`/`http2` when `HTTPLIB_ENABLED_HTTP2` is off
  throws `protocol_not_supported` at listen configuration time.
- **Hop-by-hop semantics**: HTTP/2 has no `Connection` / `Keep-Alive` / `Transfer-Encoding` /
  `Upgrade` headers (they are stripped from responses), so WebSocket upgrades and `CONNECT` tunnels
  remain HTTP/1.1 only. With `HTTPLIB_ENABLED_HTTP2=ON`, keep offering `http/1.1` to TLS clients.

## Semantics and limits

- Each stream maps to its own `request` / `response` with an independent arena, request-body buffer,
  read/write timeouts and error state; handlers are dispatched through the same `dispatcher`.
  Streams run concurrently without blocking each other.
- Request and response bodies travel through HTTP/2 flow-control windows: receive window credit is
  returned only after the application actually consumes request-body bytes, and sending suspends with
  backpressure when the window is exhausted, so unconsumed bodies are not buffered without bound.
  `set_body_limit` / `set_header_limit` apply the same way: an oversized declared length gets `413`,
  oversized headers get `431`, malformed requests get `400`.
- Bodyless responses (`HEAD`, `204`, `304`) put `END_STREAM` on the response HEADERS; `100-continue`
  is sent as informational HEADERS. Hop-by-hop response headers are filtered per RFC 9113.
- A per-stream read timeout (`set_read_timeout`) resets only that stream with
  `RST_STREAM(CANCEL)`; the connection and other streams stay usable. The connection idle timeout
  and write timeout keep using the server settings.
- On shutdown the server sends `GOAWAY`, flushes pending frames, and then closes the connection;
  in-flight handlers converge and exit afterwards.
- Known limitations (possible follow-ups): no server push, no response trailers, no extended CONNECT
  WebSockets over HTTP/2, no client HTTP/2.

## Implementation layout

- `lib/server/core/connection.hpp`: protocol-agnostic `server_connection` seam (`run()` / `abort()` /
  `check_read_idle()`); the sibling HTTP/1 and HTTP/2 frontends both inherit it, leaving room for
  HTTP/3.
- `lib/server/core/protocol_detector.*`: neutral ingress negotiation connection driven by the
  listener's protocol set (mixed-listener plaintext/TLS probe, TLS handshake + ALPN, h2c preface
  sniff); it then hands the already-registered connection to `http1_session` or `http2_session` via
  `handoff_connection()` (the `active_sessions` count is unchanged).
- `lib/server/core/content_negotiation.hpp`: compression/Range helper shared by both frontends.
- `lib/server/http1/http1_session.*`: HTTP/1 connection frontend, peer to `http2_session`; owns
  connection-level write timeout, request/response reuse slots, WebSocket upgrade and CONNECT
  tunnels.
- `lib/server/http1/http1_exchange.*`: per-request/response `http_exchange` implementation that only
  talks to `http1_session` through its public transport interface.
- `lib/server/http2/http2_bridge.*`: synchronous nghttp2 wrapper (frame I/O, flow-control credit
  return, response/informational/RST/GOAWAY submission).
- `lib/server/http2/http2_exchange.*`: per-stream `http_exchange` implementation.
- `lib/server/http2/http2_session.*`: connection-level read/write loops, per-stream `co_spawn`,
  timeouts and graceful close.
