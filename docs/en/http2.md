# HTTP/2 (server and client)

> Back to [README](../../README.md)

HTTP/2 can be enabled on both server and client: plaintext **h2c prior-knowledge**
(`PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n`) and **TLS ALPN `h2`** are supported. On the same listening
port, connections that negotiate `h2` enter the HTTP/2 frontend while the rest stay on HTTP/1.1;
routing, middleware, handlers, DTOs, streaming responses and timeout/size limits need no changes.
The client stays on HTTP/1.1 by default and opts into HTTP/2 or multiplexing explicitly.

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

// Client (configuration-time API, sharing the httplib::http_protocol bit flags with the server)
client::http_client c(ex, "127.0.0.1", 8082);
c.set_http_protocol(client::http_protocol::h2c);                                       // plaintext h2c prior-knowledge
client::http_client tls(ex, "example.com", 8444, url::scheme::tls);
tls.set_http_protocol(client::http_protocol::http2);                                  // TLS ALPN h2 only
tls.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2);   // ALPN prefers h2, falls back to HTTP/1.1
```

## Scope

- **Both server and client**: `client::http_client` still defaults to HTTP/1.1 (`none` means
  `http1`); pick a protocol set explicitly via `set_http_protocol()`. The pool keys connections
  by `(host, port, scheme, protocols)` and takes the policy as an `async_acquire()` argument
  (invalid combinations are returned as handle errors). Plaintext allows only `http1` or `h2c` (not both together); TLS allows
  `http1`, `http2`, `http1 | http2` (ALPN prefers `h2`, falling back to HTTP/1.1 when `h2` is not
  negotiated). Invalid combinations throw `std::invalid_argument`; requesting a capability not
  compiled into the library (`h2c`/`http2` without `HTTPLIB_ENABLED_HTTP2`, TLS `http2` without
  SSL) throws `protocol_not_supported`. Cross-origin redirects inherit the protocol set and
  revalidate it, returning a request error when invalid.
- **Negotiation**: plaintext uses prior-knowledge only (no `Upgrade: h2c`); TLS uses ALPN. On the
  server, with the explicit `http1 | http2` set (or the legacy `listen_tls()` default set), clients
  that do not offer ALPN or do not select `h2` fall back to HTTP/1.1; with `http2` only, a TLS
  connection that does not negotiate `h2` is closed. Requesting `h2c`/`http2` when
  `HTTPLIB_ENABLED_HTTP2` is off throws `protocol_not_supported` at listen configuration time.
- **Hop-by-hop semantics**: HTTP/2 has no `Connection` / `Keep-Alive` / `Transfer-Encoding` /
  `Upgrade` headers (they are stripped from requests and responses), so WebSocket upgrades and
  `CONNECT` tunnels remain HTTP/1.1 only. With `HTTPLIB_ENABLED_HTTP2=ON`, keep offering `http/1.1`
  to TLS clients.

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
- The HTTP/2 client supports concurrent multiplexing on one `http_client` (each `begin_exchange`
  allocates its own stream), eager/lazy request and response streaming, per-stream timeouts (on
  expiry only that stream is reset with `RST_STREAM(CANCEL)`, keeping the connection and other
  streams usable), flow-control backpressure, and reconnecting after `close()`; closing or failing
  the HTTP/2 session notifies all in-flight exchanges with an error.
- Known limitations (possible follow-ups): no server push, no response trailers, no extended CONNECT
  WebSockets over HTTP/2, no `Upgrade: h2c` (prior-knowledge only).

## Implementation layout

- `lib/server/core/connection.hpp`: protocol-agnostic `server_connection` seam (`run()` / `abort()` /
  `check_read_idle()`); the peer HTTP/1, HTTP/2 and HTTP/3 frontends all inherit it (HTTP/3 see
  [HTTP/3](http3.md)).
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
- `lib/http/http2_bridge.*`: nghttp2 synchronous core shared by server and client (frame I/O,
  flow-control credit return, request/response header submission, RST/GOAWAY; `role::server` /
  `role::client`, nghttp2 types stay in the `.cpp`).
- `lib/http/http2_util.hpp`: shared `parse_content_length` / `parse_status` parsers.
- `lib/server/http2/http2_bridge.*`: thin derived wrapper exposing only the server response /
  informational / status-only submit methods.
- `lib/server/http2/http2_exchange.*`: per-stream `http_exchange` implementation.
- `lib/server/http2/http2_session.*`: connection-level read/write loops, per-stream `co_spawn`,
  timeouts and graceful close.
- `lib/client/core/connection.*`: `client_connection`, the protocol-agnostic client connection
  (strand, resolver, host/port/scheme, lazy TCP/TLS connect with optional ALPN, close, liveness
  probe, rate limits, connect-phase timeout).
- `lib/client/core/frontend_base.hpp`: CRTP `client_frontend_base<Derived>` shared by all three
  client frontends (connection delegation, close, rate limits, writer accounting).
- `lib/client/core/protocol_selector.*`: `validate_client_protocols()` and the `protocol_selector`
  frontend (for TLS `http1 | http2`, dispatches to `http1_frontend` / `http2_frontend` based on
  ALPN).
- `lib/client/http1/http1_frontend.*` / `http1_exchange.*`: HTTP/1 client frontend and
  single-flight exchange.
- `lib/client/http2/http2_bridge.*`: thin derived wrapper exposing only the client
  `submit_request`.
- `lib/client/http2/http2_exchange.*`: per-stream `client_exchange` implementation (deferred data
  provider for the request body, response buffering and flow-control return, per-stream timeout
  that only resets the stream).
- `lib/client/http2/http2_frontend.*`: HTTP/2 client frontend (session setup and ALPN check,
  read/write loops, stream table and connection-close notification, multiplexed exchange
  allocation).
- `lib/http/hop_by_hop.hpp`: hop-by-hop and forbidden-request-header checks shared by server and
  client.
