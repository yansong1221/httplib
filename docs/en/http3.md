# HTTP/3 (server / client)

> Back to [README](../../README.en.md)

Both server and client can optionally enable HTTP/3 (RFC 9114 over QUIC): the server accepts QUIC
connections on the same port (or a UDP-only port) via `listen_tls()`; the client connects to QUIC
endpoints with explicit **http3 prior-knowledge**. HTTP/1, HTTP/2 and HTTP/3 are three peer
frontends: routing, middleware, handlers, DTOs, streaming responses and timeout/size limits all
work unchanged. HTTP/3 is not compiled in by default.

```bash
cmake .. -DHTTPLIB_ENABLED_HTTP3=ON -DHTTPLIB_ENABLED_SSL=ON
# Requires OpenSSL (QUIC TLS backend) plus ngtcp2 / nghttp3 (vcpkg: ngtcp2[ssl], nghttp3)
```

```cpp
server::http_server svr;
svr.set_ssl_file("server.crt", "server.key", "password");

// HTTP/3 only: no TCP acceptor, just UDP/QUIC
svr.listen_tls("127.0.0.1", 8443, server::http_protocol::http3);

// TCP(TLS) + UDP(QUIC) on the same port: TCP side offers h2 / http/1.1 via ALPN,
// HTTP/1 and HTTP/2 responses automatically carry Alt-Svc pointing at the same port
svr.listen_tls("127.0.0.1", 8444,
               server::http_protocol::http1 | server::http_protocol::http3);
svr.listen_tls("127.0.0.1", 8445,
               server::http_protocol::http2 | server::http_protocol::http3);

// Client: explicit http3 prior-knowledge (on TLS endpoints http3 must be selected alone)
client::http_client c(ex, "example.com", 8443, url::scheme::tls);
c.set_verify_ssl(false);                          // or configure a CA
c.set_http_protocol(client::http_protocol::http3);
```

## Scope

- **Server**: the `http3` bit is only valid with `listen_tls()` (QUIC requires the TLS 1.3
  handshake); `listen()` (plaintext) with the `http3` bit throws `std::invalid_argument` at
  configuration time. When `http3` is combined with `http1`/`http2`, the TCP acceptor binds first
  and a UDP/QUIC listener opens on the same port; with only `http3` no TCP acceptor is created.
  With port 0 the TCP socket (or, for UDP-only, the first core) binds and the remaining cores
  reuse the same port. Without `HTTPLIB_ENABLED_HTTP3`, selecting `http3` throws
  `protocol_not_supported` at configuration time (`HTTPLIB_ENABLED_HTTP3` implies
  `HTTPLIB_ENABLED_SSL`).
- **Alt-Svc injection**: `set_alt_svc(bool)` defaults to enabled. When the listen protocol set
  contains `http3`, HTTP/1 and HTTP/2 responses automatically carry
  `Alt-Svc: h3=":<port>"; ma=86400` if the response head has not been sent yet and the user has
  not set `Alt-Svc` themselves; HTTP/3 responses never inject it. No injection happens when the
  switch is off or `http3` is not listened on.
- **Client**: explicit http3 prior-knowledge only — no Alt-Svc-based discovery or automatic
  upgrade; decide yourself whether to re-acquire the connection with `http3` after seeing the
  `Alt-Svc` header. Selecting `http3` on a plaintext endpoint, or mixing `http3` with
  `http1`/`http2` on a TLS endpoint, throws `std::invalid_argument`; without HTTP/3 support,
  selecting `http3` throws `protocol_not_supported`. The pool keys by protocol set, so the
  `http3` bit naturally owns its own route; handles switched via `set_http_protocol()` pick a
  TCP/TLS connection or a UDP QUIC connection according to the protocols.
- **Transport**: QUIC/UDP packet handling is driven by ngtcp2 and HTTP/3 framing by nghttp3;
  TLS 1.3 + ALPN `h3`. Certificates/keys are shared with the TCP TLS listener via `set_ssl`
  (a separate QUIC `SSL_CTX` is built internally).

## Semantics and limits

- Each QUIC bidirectional stream maps to one `request` / `response` with its own arena, request
  body buffer, read/write timeouts and error state; handlers dispatch through the same
  `dispatcher`. Streams multiplex concurrently without blocking each other.
- Request/response bodies flow through QUIC flow control: the receive side returns stream and
  connection credit only once the business code actually reads the body bytes; the send side
  back-pressures when the window runs out. `set_body_limit` / `set_header_limit` still apply:
  over-long declared lengths answer `413`, oversized headers `431`, malformed frames `400`
  (deferred until after the frame flush, honoring the "no packet writes inside callbacks"
  constraint).
- If the client ends its request before the server has read the whole body, the server sends
  `STOP_SENDING(NO_ERROR)` (rather than RESET_STREAM, which would discard unacknowledged
  response data); a per-stream read timeout resets only that stream and leaves the connection
  and other streams usable.
- A client `http3` connection is one connected UDP socket: the first request establishes it
  single-flight (the QUIC/TLS handshake plus HTTP/3 readiness complete before the first exchange
  returns). Once ready, concurrent requests on one `http_client` each get their own QUIC
  bidirectional stream and multiplex on that connection (e.g. via `httplib::util::when_all`);
  a per-stream timeout only cancels that stream while the connection and other streams stay
  usable. `async_is_alive()` is just `is_open()` (UDP has no TCP-style probe); QUIC congestion
  control lives inside ngtcp2, and application-level rate-limit setters are not supported in the
  first version (they are no-ops).
- Server threading: one UDP socket per core on POSIX (`SO_REUSEPORT`; the kernel hashes the
  4-tuple so datagrams of one connection always land on the same core); on Windows a single UDP
  socket on core 0 serves all HTTP/3 sessions. Sessions are routed by CID: datagrams look up the
  CID table first, and an acceptable Initial packet that misses creates a new session.
- Known limits (may follow later): no 0-RTT, no HTTP/3 datagrams, no WebSocket over h3
  (`CONNECT`/upgrade remains HTTP/1.1-only), no Alt-Svc-based automatic client upgrade.

## Implementation layout

- `lib/http/http3_bridge.*`: the ngtcp2/nghttp3 synchronous core shared by server and client
  (datagram send/receive, handshake progress, header/data callbacks, flow-control credit,
  request/response submission, connection close; `role::server` / `role::client`; ngtcp2,
  nghttp3 and OpenSSL types stay inside the `.cpp`).
- `lib/server/http3/quic_listener.*`: per-core UDP listeners (CID routing, Initial acceptance,
  send-buffer lifetime).
- `lib/server/http3/http3_session.*`: connection-level QUIC session frontend (expiry-timer
  driving, deferred action queue, read idle and shutdown); `http3_exchange.*` is the per-stream
  `http_exchange` implementation.
- `lib/client/http3/quic_connection.*`: the client's connected UDP socket (isomorphic to
  `client_connection`).
- `lib/client/http3/http3_frontend.*` / `http3_exchange.*`: the client frontend (one loop for
  receive/send plus a timer, single-flight connect with handshake wait) and the per-stream
  `client_exchange` implementation.
- `lib/server/core/alt_svc.hpp`: Alt-Svc injection rules shared by the HTTP/1 and HTTP/2
  frontends.
- `server_connection` (`lib/server/core/connection.hpp`) and
  `client_frontend_base<Derived, Connection>` (`lib/client/core/frontend_base.hpp`): the seams
  the three peer protocol frontends share with HTTP/1 and HTTP/2.
