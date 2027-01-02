# httplib

English | [简体中文](README.md)

A small, embeddable HTTP/1.1, optional HTTP/2 (server and client) & WebSocket server and client library for C++23, built on [Boost.Asio](https://boost.org) (HTTP parsing via bundled picohttpparser, WebSocket is an in-house RFC 6455 implementation).

Version: see `httplib::version()` (`<httplib/version.hpp>`).

## Features

- **Full HTTP/1.1 support** - GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS, CONNECT, TRACE
- **Coroutine-first** - all I/O operations are `boost::asio::awaitable` based; a request handler may be a plain callable or a coroutine
- **Async client** - `async_*` methods plus a connection pool, lazy streaming requests and ranged downloads
- **WebSocket** - server and client with text/binary messaging, ping/pong, disconnect callbacks
- **WebSocket forwarding** - reverse-proxy live WebSocket sessions with interceptors
- **Flexible routing** - fixed paths, `:named` parameters, `{param:regex}` constraints, `*` wildcard, member-function handlers, multi-verb registration
- **Multiple body types** - string, JSON (Boost.JSON), multipart form-data, URL-encoded forms, file bodies, empty
- **Streaming bodies** - `set_lazy_http_handler` + `request::read_some_body()` / `read_string()` / `read_json()` for request streaming; `stream_writer` for responses
- **SSE (Server-Sent Events)** - `create_sse_writer()` (server) / `create_sse_reader()` (client)
- **NDJSON** - `create_ndjson_writer()` (server) / `create_ndjson_reader()` (client)
- **Redirects** - `resp.set_redirect(url, status)`, client-side redirect following
- **Compression** - Brotli content-encoding (optional, `-DHTTPLIB_ENABLED_COMPRESS=ON`)
- **SSL/TLS** - HTTPS and WSS via OpenSSL (optional, `-DHTTPLIB_ENABLED_SSL=ON`)
- **HTTP/2 (server and client)** - h2c prior-knowledge and TLS ALPN `h2`, coexisting with HTTP/1.1 on the same port; the client defaults to HTTP/1.1 and can opt into HTTP/2 multiplexing (optional, `-DHTTPLIB_ENABLED_HTTP2=ON`, requires nghttp2)
- **JWT** - HS256/HS384/HS512 signing, verification, builder API, `boost::system::result` error handling
- **Built-in middleware** - CORS, Basic Auth, Bearer Auth, JWT Auth, Rate Limiting, Session (cookie-based), DB access / query logging
- **Global middleware** - `router::use()` applies middleware to all routes; `set_post_routing_handler()` runs after every handler
- **Custom middleware** - per-route `before`/`after` aspects, sync (`bool`) or coroutine (`awaitable<bool>`) returns
- **Reverse proxy** - static or dynamic upstreams, weighted/least-connections load balancing, cookie/referer rewriting, `X-Forwarded-*` headers, request/response interceptors
- **Client download stack** - `downloader` (resume, progress), `disk_cache` (size/TTL eviction)
- **Database** - backend-agnostic `session` with parameter binding, prepared statements, transactions and pooling; the core is always built, while SQLite / MySQL / ODBC backends are opt-in (`HTTPLIB_ENABLED_DATABASE_*`)
- **URL utilities** - parsing, resolution, percent encoding, Host/URL assembly
- **Logging** - integrated spdlog, configurable per-component loggers

## Platform Support

| Platform | Compiler |
|----------|----------|
| Windows  | MSVC, MinGW |
| Linux    | GCC, Clang |
| macOS    | GCC, Clang |
| FreeBSD  | Clang |

## Dependencies

| Library | Required | Notes |
|---------|----------|-------|
| Boost (asio, json, url) | Yes | Networking I/O, JSON, URL parsing |
| spdlog | Yes | Logging |
| fmt | Yes | String formatting |
| OpenSSL | Optional | SSL/TLS (`HTTPLIB_ENABLED_SSL`) |
| nghttp2 | Optional | HTTP/2 server and client (`HTTPLIB_ENABLED_HTTP2`) |
| zlib + zstd + Brotli | Optional | Compression (`HTTPLIB_ENABLED_COMPRESS`, per-backend via `HTTPLIB_ENABLED_COMPRESS_{ZLIB,ZSTD,BROTLI}`) |
| Boost.MySQL (1.85+), Boost.Charconv | Optional | MySQL backend (`HTTPLIB_ENABLED_DATABASE_MYSQL`) |
| SQLite3 | Optional | SQLite backend (`HTTPLIB_ENABLED_DATABASE_SQLITE`) |
| ODBC (unixODBC / `odbc32`) | Optional | ODBC backend (`HTTPLIB_ENABLED_DATABASE_ODBC`) |
| Catch2, jwt-cpp | Tests only | Test suite |

## Quick Start

```bash
mkdir build && cd build
cmake .. -DHTTPLIB_ENABLED_TESTS=ON
cmake --build .
```

Build output goes to `bin/x64/[Debug|Release]/` (or `bin/x86/` on 32-bit).

### Tests

```bash
ctest --test-dir build -C Debug          # all tests
ctest --test-dir build -C Debug -L http  # filter by label
```

Labels: `core`, `http`, `http2`, `client`, `proxy`, `jwt`, `db`.

### CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `HTTPLIB_ENABLED_SSL` | OFF | Enable HTTPS/WSS (OpenSSL) |
| `HTTPLIB_ENABLED_HTTP2` | OFF | Enable HTTP/2 server and client (nghttp2) |
| `HTTPLIB_ENABLED_COMPRESS` | OFF | Enable Brotli compression |
| `HTTPLIB_ENABLED_DATABASE_MYSQL` | OFF | Enable the MySQL backend (Boost.MySQL 1.85+, Boost.Charconv) |
| `HTTPLIB_ENABLED_DATABASE_SQLITE` | OFF | Enable the SQLite backend (SQLite3) |
| `HTTPLIB_ENABLED_DATABASE_ODBC` | OFF | Enable the ODBC backend (unixODBC / `odbc32`) |
| `HTTPLIB_ENABLED_EXAMPLES` | ON (root project) | Build examples |
| `HTTPLIB_ENABLED_TESTS` | ON (root project) | Build test suite |
| `HTTPLIB_SHARED_LIBRARY` | OFF | Build as a shared library |
| `HTTPLIB_ENABLED_UNITY_BUILD` | OFF | Enable unity/jumbo builds (tests stay TU-isolated) |

## Usage

### Server

```cpp
#include <httplib/server/server.hpp>
#include <httplib/server/router.hpp>
#include <httplib/server/response.hpp>

using namespace httplib;

int main() {
    server::http_server svr(0);  // 0 = auto-detect CPU cores, default 1

    svr.router().set_http_handler<http::method::get>(
        "/api/hello",
        [](server::request&, server::response& resp) {
            resp.set_string_content("Hello, World!", "text/plain");
        });

    svr.listen("127.0.0.1", 8080);
    svr.run().wait();  // returns a future; also async_run(ec)
}
```

### Client

The client is asynchronous; every request returns a `net::awaitable<boost::system::result<client::response>>`.

```cpp
#include <httplib/client/client.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <spdlog/spdlog.h>

using namespace httplib;

net::awaitable<void> run(net::any_io_executor ex) {
    client::http_client client(ex, "127.0.0.1", 8080);   // or url::scheme::tls
    client.set_timeout(std::chrono::seconds(5));

    auto resp = co_await client.async_get("/api/hello");
    if (resp) {
        spdlog::info("{} {}", resp->result_int(), resp->as_string());
    }
}
```

### URL-Based Client

```cpp
client::http_client client(ex, "http://127.0.0.1:8080");
client::http_client secure(ex, "https://example.com");   // TLS inferred from scheme
```

### Client Connection Pool

```cpp
#include <httplib/client/client_pool.hpp>

client::http_client_pool pool(ex, { .max_size = 4 });   // 4 connections per host

net::co_spawn(ex, [&]() -> net::awaitable<void> {
    auto handle = co_await pool.async_acquire("127.0.0.1", 8080, url::scheme::plain);
    if (handle) {
        auto resp = co_await handle->async_get("/api/hello");
    }
    co_return;   // handle returns the connection on destruction
}, net::detached);
```

`async_acquire` also accepts a full URL: `co_await pool.async_acquire("http://host:8080")`.
The pool keys connections by `(host, port, scheme, protocols)`: pass the protocol policy to `async_acquire(host, port, scheme, protocols)` (or the URL overload); the default is HTTP/1.1 (see [HTTP/2](docs/en/http2.md)).

## Documentation

Per-topic docs live under `docs/en/`; this file keeps only what is needed to get started. Chinese docs are under `docs/zh/`.

| Doc | Contents |
| --- | --- |
| [Routing & Responses](docs/en/routing.md) | route registration and matching, path params, chunked / SSE / NDJSON responses |
| [Body Types](docs/en/body.md) | materialized request bodies, typed accessors, lazy reading |
| [WebSocket](docs/en/websocket.md) | server / client / forwarding |
| [Built-in Middleware](docs/en/middleware.md) | CORS, Basic / Bearer / JWT auth, rate limiting, sessions, global and custom middleware |
| [Reverse Proxy](docs/en/reverse-proxy.md) | `set_reverse_proxy`, upstream selection, idle timeout |
| [Server Configuration](docs/en/server-config.md) | timeouts, size limits, `form_data`, compression |
| [SSL/TLS](docs/en/tls.md) | server certificates, client verification, CA |
| [HTTP/2 (server and client)](docs/en/http2.md) | h2c / TLS ALPN h2, coexistence with HTTP/1.1 on one port, client multiplexing, scope and limits |
| [HTTP/3 (server and client)](docs/en/http3.md) | QUIC/UDP listeners, Alt-Svc injection, explicit http3 prior-knowledge, scope and limits |
| [Static File Serving](docs/en/static-files.md) | mount points, directory listing, default documents, trailing-slash rules |
| [Client Features](docs/en/client.md) | downloader, disk cache, proxy client |
| [Database](docs/en/db.md) | connection pool, SQL building, row mapping, DTOs |
| [JSON Utilities](docs/en/json.md) | DTO ↔ `boost::json::value` |
| [Query Parameters](docs/en/query.md) | the `query::params` container and query string ↔ DTO |
| [URL Utilities](docs/en/url.md) | parsing, decoding, encoders |
| [Include Layout](docs/en/include-layout.md) | what belongs at the top of `include/httplib/`, which base header to include (contributors) |
| [Threading Model](docs/en/thread-model.md) | strand / mutex topology and concurrency contracts (full version) |

The archived design review (`docs/zh/design-review.md`) is currently Chinese-only; the summary below is the English entry point.

## Threading Model

This library is built on Boost.Asio coroutines. The constraints most easily tripped over:

- **Coroutines are not serialization.** Two coroutines spawned onto the same strand still
  interleave at every `co_await`. strand guarantees "never simultaneously", not
  "never interleaved". Invariants that span an `co_await` must be protected by a mutex or
  atomic; strand alone is not enough.
- **Socket I/O is serialized by the owning executor, not by mutex.** Client entry points hop
  onto the connection strand; server helpers run directly on the core's single-threaded
  executor. Neither holds a mutex during the socket operation. Re-snapshot `stream_` before each
  operation: a concurrent `async_close()` only makes in-flight operations return an error code,
  never a null dereference.
- **Concurrency is decided by the protocol frontend**: the HTTP/1 frontend is single-flight
  (at most one exchange per client; conflicts return `client::error::already_in_use`), while a
  multiplexed HTTP/2 or HTTP/3 frontend can run streams concurrently. The business and shared
  layers do not depend on a specific protocol.
- **Routes are configuration-time only.** `httplib::server::router` has no internal locking;
  registering routes while serving is undefined behavior.
- **Runtime-mutable configuration**: scalars always use `std::atomic`; unrelated pointer/structured
  configuration each uses an immutable snapshot slot, read lock-free as a raw pointer, with the
  write side replacing it and retaining old versions.

For the full picture (per-component executor / strand topology, `sessions_` ownership, the shutdown
sequence that makes `router_.reset()` lock-free, and the list of APIs that require an idle
connection) see [docs/en/thread-model.md](docs/en/thread-model.md) (also available in Chinese at
[docs/zh/thread-model.md](docs/zh/thread-model.md)).


## Examples

All examples are built when `HTTPLIB_ENABLED_EXAMPLES=ON` (default for root builds):

- `examples/demo` - server + client + WebSocket demo covering routing, middleware, streaming, SSE/NDJSON and the connection pool
- `examples/db_dto_demo` - read result rows into structs (single row / `vector` / `optional` / fixed array)
- `examples/download_demo` - downloader demo
- `examples/stress_test` - wrk-like benchmark (`--url`, `-c`, `-d`, `-X`, `--body`)

## License

This project is distributed under the Boost Software License, Version 1.0. See `LICENSE`.
