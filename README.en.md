# httplib

English | [简体中文](README.md)

A small, embeddable HTTP/1.1 & WebSocket server and client library for C++23, built on [Boost.Beast](https://boost.org) and [Boost.Asio](https://boost.org).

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
| Boost (asio, beast, json, url) | Yes | HTTP/WebSocket, JSON, URL parsing |
| spdlog | Yes | Logging |
| fmt | Yes | String formatting |
| OpenSSL | Optional | SSL/TLS (`HTTPLIB_ENABLED_SSL`) |
| Boost.Iostreams + Brotli | Optional | Compression (`HTTPLIB_ENABLED_COMPRESS`) |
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

Labels: `core`, `http`, `client`, `proxy`, `jwt`, `db`.

### CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `HTTPLIB_ENABLED_SSL` | OFF | Enable HTTPS/WSS (OpenSSL) |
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
#include <boost/asio/thread_pool.hpp>

using namespace httplib;

int main() {
    net::thread_pool pool(4);
    server::http_server svr(pool.get_executor());

    svr.router().set_http_handler<method::get>(
        "/api/hello",
        [](server::request&, server::response& resp) {
            resp.set_string_content("Hello, World!", "text/plain");
        });

    svr.listen("127.0.0.1", 8080);
    svr.run();        // returns a future; also async_run(ec)
    pool.join();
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

## Routing

```cpp
auto& router = svr.router();

// Fixed path
router.set_http_handler<method::get>("/api/hello", handler);

// Multiple verbs at once
router.set_http_handler<method::get, method::head>("/api/thing", handler);

// Named parameter (returns string_view by default; use path_param<int>("id") for other types)
router.set_http_handler<method::get>(
    "/api/user/:id", [](server::request& req, server::response& resp) {
        auto id = req.path_param("id");
    });

// Regex constraint
router.set_http_handler<method::get>("/api/item/{id:^\\d+$}", handler);

// Wildcard
router.set_http_handler<method::get>(
    "/api/files/*", [](server::request& req, server::response& resp) {
        auto path = req.path_param("*");
    });

// Member function handlers
router.set_http_handler<method::get>("/api/member", &MyClass::handler, my_instance);

// CONNECT is routed like any other verb
router.set_connect_handler("/tunnel", handler);

// Lazy handler: body is streamed, not materialized up front
router.set_lazy_http_handler<method::post>("/api/buffer", handler);

// Runs after every route handler (e.g. global response headers)
router.set_post_routing_handler([](server::request&, server::response& resp) {
    resp.set(httplib::field::server, "httplib");
});

// Custom 404: runs for unmatched routes and for any handler that produces a 404
// (405 and other statuses do not trigger it).
router.set_http_not_found_handler([](server::request& req, server::response& resp) {
    resp.set_string_content("Not found", "text/plain", httplib::status::not_found);
});

// Custom error response: catches exceptions thrown by the route handler.
// Without it the framework logs and returns 500.
router.set_exception_handler([](server::request&, server::response& resp,
                                std::exception_ptr eptr) {
    try {
        std::rethrow_exception(eptr);
    } catch (const std::invalid_argument& e) {
        resp.set_string_content(e.what(), "text/plain", httplib::status::bad_request);
    }
});
```

Routing splits the raw path on `/` first, then percent-decodes each segment:
`/a%2Fb` is one segment and `path_param()` returns `a/b`; it will not match `/a/b`.
`req.path()` returns the raw encoded path; `req.decoded_segments()` returns the
decoded segments with boundaries preserved (`["a/b"]`) and is suitable for routing,
authorization, or filesystem checks. `req.decoded_path()` returns the fully decoded
string (`%2F` becomes `/`), so it is for display/compatibility only.

Segmentation is strict: spaces inside a segment are preserved, consecutive `/`
produce empty segments, and `/a`, `/a/`, and `/a//b` are all different paths; the
root path `/` has exactly one empty segment. Dynamic routes match in the order
static segment > regex constraint > named parameter > wildcard, with registration
order inside each class. A wildcard `*` consumes at least one segment and preserves
empty segments in the remainder (`/files/*` matches `/files/`, not `/files`).

Note: the public API uses the library enums `httplib::method` and `httplib::status` (not `boost::beast::http`) and the `httplib::headers` / `httplib::field` types, so Boost types do not leak into user code.

## Response Types

```cpp
// Plain text
resp.set_string_content("Hello", "text/plain");

// JSON
resp.set_json_content({{"ok", true}, {"data", 42}});

// Empty (204 No Content)
resp.set_empty_content(httplib::status::no_content);

// Error (default HTML body)
resp.set_error_content(httplib::status::internal_server_error);

// Redirect (status defaults to moved_permanently)
resp.set_redirect("/new-location", httplib::status::moved_permanently);

// File serving (Range / ETag / If-Modified-Since aware)
resp.set_file_content("/path/to/file.pdf", req.base());

// Multipart form data
resp.set_form_data_content({
    form_data::field{ .name = "name", .content_type = "text/plain", .content = "value" }
});
```

### Chunked Streaming

```cpp
router.set_http_handler<method::get>(
    "/stream",
    [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto writer = resp.create_stream_writer();   // shared_ptr; holds response weakly
        httplib::headers headers;
        headers.set(httplib::field::content_type, "text/plain");
        co_await writer->write_header(httplib::status::ok, headers);
        for (int i = 0; i < 5; ++i) {
            co_await writer->write_body(net::buffer(std::format("chunk #{}\n", i)), i < 4);
        }
    });
```

### SSE (Server-Sent Events)

```cpp
router.set_http_handler<method::get>(
    "/api/sse", [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto sse = resp.create_sse_writer();
        co_await sse->begin();
        for (int i = 1; i <= 3; ++i) {
            co_await sse->send_event(std::format("event #{}", i), "tick",
                                     std::to_string(i), /*more=*/i < 3);
        }
    });
```

`create_sse_writer()` returns `unique_ptr<sse_writer>`. Methods: `begin()`, `send_event(data, event, id, more)`, `send_retry(ms, more)`, `send_comment(msg, more)`. Every method has an `error_code&` overload.

`stream_writer` / `sse_writer` / `ndjson_writer` only hold their creating response weakly: use them inside the handler coroutine while the response is alive. Writing after the response is destroyed returns `net::error::operation_aborted` instead of dangling.

### NDJSON (Newline Delimited JSON)

```cpp
router.set_http_handler<method::get>(
    "/api/ndjson", [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto w = resp.create_ndjson_writer();
        co_await w->begin();
        co_await w->write({{"seq", 1}, {"msg", "hello"}}, /*more=*/true);
        co_await w->write({{"seq", 2}, {"msg", "world"}}, /*more=*/false);
    });
```

## Body Types

The request body is materialized into a type-safe variant and exposed through typed accessors:

```cpp
std::string const& str = req.as_string();
boost::json::value const& json = req.as_json();
httplib::form_data const& fd = req.as_form_data();
httplib::query::params const& qp = req.as_form_urlencoded();
```

Failure throws `boost::system::system_error` with `error_code()` equal to `httplib::body_error::not_read` / `type_mismatch`. The `Content-Type` header selects the reader at runtime; `req.type()` returns an `httplib::body_type` (`none`, `empty`, `string`, `json`, `form_urlencoded`, `form_data`). An explicitly empty body is still treated as the empty value of the requested type.

For lazy handlers (body not read yet), read it explicitly:

```cpp
auto body = co_await req.read_string();                    // throws the same system_error on failure
// read_json / read_form_data / read_form_urlencoded behave the same way
// or stream decompressed bytes (incremental processing of large bodies):
std::size_t m = co_await req.read_some_body(buffer, ec);
co_await req.read_body();                      // materialize according to content-type
```

## WebSocket

### Server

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

`websocket_conn` also exposes `ping()` / `async_ping()`, `close()` / `async_close(reason)`, `abort()`, and `http_request()` for the handshake request. Middleware aspects are not applied to WebSocket handlers; authenticate inside the open handler using `conn->http_request()` if needed.

### Client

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
hdrs.set(httplib::field::authorization, "Bearer my-token");
ws.run("/ws", open, msg, close, hdrs);
```

Individual operations are also available: `async_connect(target, headers, timeout, ec)`,
`async_send(msg, ec)`, `async_read(msg, ec)`, `async_ping(msg, ec)`,
`async_pong(msg, ec)`, `async_close()`, plus non-blocking `send` / `ping`
returning `std::future<error_code>`; `close()` returns `std::future<void>`
(best-effort). `set_verify_ssl()` / `set_ca_cert()` are honored on the next connection.

A `websocket_message` owns its payload and carries the frame type
(`msg.is_text()` / `msg.is_binary()`, payload via `msg.data()` / `msg.view()`).

### Forwarding

```cpp
svr.set_ws_forward("/ws/proxy", "ws://upstream:8080/ws");
// or a dynamic/load-balanced upstream (see Reverse Proxy) with a ws_interceptor_factory
```

`location` uses route matching too: the `"/ws/proxy"` above matches only that exact
path; use `"/ws/*"` to forward its subpaths.

## Built-in Middleware

Middleware can be applied per-route (variadic arguments) or globally (`router::use()`). Each middleware provides `bool before(...)` and optionally `after(...)` (sync or coroutine).

### cors_middleware

```cpp
#include <httplib/server/middleware/cors.hpp>

router.set_http_handler<method::get>(
    "/api/data", handler,
    middleware::cors_middleware{}
        .allow_origin("https://example.com")
        .allow_methods({"GET", "POST"})
        .allow_headers({"Content-Type", "Authorization"})
        .allow_credentials(true)
        .max_age(3600));            // seconds
```

### Basic Auth

```cpp
#include <httplib/server/middleware/auth.hpp>

router.set_http_handler<method::get>(
    "/api/admin", handler,
    middleware::basic_auth_middleware(
        [](std::string_view user, std::string_view pass) {
            return user == "admin" && pass == "secret";
        }, "Admin Area"));
```

### Bearer Token Auth

```cpp
router.set_http_handler<method::get>(
    "/api/protected", handler,
    middleware::bearer_auth_middleware(
        [](std::string_view token) { return token == "my-secret-token"; }));
```

### JWT Auth

```cpp
#include <httplib/jwt.hpp>
#include <httplib/server/middleware/jwt_auth.hpp>

// Per-route
router.set_http_handler<method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_issuer("my-app")
        .with_audience("api.example.com"));

// Custom scheme / header name
router.set_http_handler<method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_scheme("ApiKey")
        .with_header_name("X-API-Key"));

// Access the verified JWT in the handler
router.set_http_handler<method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto jwt = middleware::fetch<middleware::jwt_auth_middleware>(req);
        auto sub = jwt.get_subject();
        bool has_exp = jwt.has_expires_at();
    },
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")});
```

#### JWT Builder & Verifier

```cpp
// Create & sign
auto token = jwt::create()
    .set_subject("alice")
    .set_issuer("my-app")
    .set_expires_in(std::chrono::hours(1))
    .sign(jwt::hs256("secret")).value();

// Decode (returns a result)
auto result = jwt::decode(token);
if (result.has_error()) return;

auto& decoded = result.value();
auto sub = decoded.get_subject();
auto iss = decoded.get_issuer();

// Verify with claims
auto verifier = jwt::verify(jwt::hs256("secret"))
    .with_issuer("my-app")
    .with_subject("alice")
    .with_claim("role", [](boost::json::value const& v) { return v == "admin"; });

boost::system::error_code ec;
verifier.verify(decoded, ec);
if (ec) { /* verification failed */ }
```

### Rate Limiting

```cpp
#include <httplib/server/middleware/rate_limit.hpp>

router.set_http_handler<method::get>(
    "/api/limited", handler,
    middleware::rate_limit_middleware(100, std::chrono::seconds(60)));
```

### Session (cookie-based)

```cpp
#include <httplib/server/middleware/session.hpp>

middleware::session_middleware sm;                 // default cookie name: "session_id"
sm.cookie_name("SID")
  .max_age(std::chrono::hours(24))
  .http_only(true)
  .secure(true)
  .same_site_lax();

router.set_http_handler<method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto sess = middleware::fetch<middleware::session_middleware>(req);  // shared_ptr<session>
        sess->set("user", "alice");
        auto user = sess->get("user");
    }, sm);
```

A custom backing store can be supplied via `session_middleware(std::shared_ptr<session_store>)`.
`session_store` has three pure virtuals and a small contract:

- `load(id)` returns `std::optional<session>` — a **value snapshot** of the stored session, or
  `nullopt` when it is missing or expired. Returning by value is mandatory: handing out a reference
  or alias to internal state would let two concurrent requests carrying the same session_id mutate
  the same data.
- `save(id, writes)` applies the `session_writes` patch **atomically, key by key** to `id` (creating
  it when absent). The patch holds only the keys this request actually `set`/`remove`d, so two
  concurrent requests starting from the same baseline snapshot cannot overwrite each other — that is
  why commits are incremental rather than whole-session replacements. A deletion is expressed as
  `nullopt`, so `session::remove()` is never silently mistaken for "never existed".
- `destroy(id)` removes the session. It is not sticky: the store keeps no record of the deletion, so
  any later commit carrying a patch recreates the session.

The patch is recorded by `session` itself (`pending_writes()` / `take_pending_writes()`); the store
never sees or needs any of `session`'s internal state.

### Global Middleware

Apply middleware to every route at once:

```cpp
router.use(
    middleware::cors_middleware{}.allow_origin("https://example.com"),
    middleware::basic_auth_middleware{[](auto...) { return true; }});

router.set_http_handler<method::get>("/api/a", handler_a);
router.set_http_handler<method::get>("/api/b", handler_b);
```

Execution order: `global_before -> route_before -> handler -> route_after -> global_after -> post_routing`.

`set_post_routing_handler()` is the last global hook, running after `global_after` for every request, including unmatched routes (404/405). `set_http_not_found_handler()` runs before `global_after`, for unmatched routes and for any handler that returns 404.

### Custom Middleware

```cpp
struct logging_aspect {
    bool before(server::request& req, server::response&) {
        spdlog::info("[{}] {}", req.method_string(), req.path());
        return true;
    }
    bool after(server::request& req, server::response&) {
        spdlog::info("[{}] {} done", req.method_string(), req.path());
        return true;
    }
};

router.set_http_handler<method::get>("/api/logged", handler, logging_aspect{});
```

Both sync (`bool`) and coroutine (`net::awaitable<bool>`) return types are supported for `before`/`after`.

### Middleware Data Access

Middleware that stores data on the request (like `jwt_auth_middleware`, `session_middleware`) exposes a `value_type`. Read it with the generic `middleware::fetch<>()` template:

```cpp
#include <httplib/server/middleware/data.hpp>

auto jwt  = middleware::fetch<middleware::jwt_auth_middleware>(req);   // jwt::decoded_jwt
auto sess = middleware::fetch<middleware::session_middleware>(req);   // shared_ptr<session>
```

The generic helpers are `middleware::fetch<MW>(req)`, `middleware::store<MW>(req, value)`, `middleware::has<MW>(req)` and `middleware::erase<MW>(req)`. They wrap the raw request-scoped storage:

```cpp
req.data().store(my_tag{42});                       // keyed by value type
auto v = req.data().fetch<my_tag>();           // std::optional<my_tag>
bool exists = req.data().has<my_tag>();            // predicate only, no copy
req.data().erase<my_tag>();
```

## Reverse Proxy

```cpp
// Simple URL proxy
svr.set_reverse_proxy("/api/*", "http://upstream:8080");

// With a per-request interceptor (rewrite headers, observe bodies, ...)
svr.set_reverse_proxy("/api/*", "http://upstream:8080",
    [](server::request& req) -> std::shared_ptr<server::proxy_interceptor> {
        return nullptr;   // or a custom interceptor
    });

// Dynamic upstream selection
struct pick_upstream : server::upstream_provider {
    net::awaitable<std::string> url(server::request& req) override {
        co_return req.target().starts_with("/v1/") ? "http://a:8080" : "http://b:8080";
    }
};
svr.set_reverse_proxy("/api/*", std::make_shared<pick_upstream>());

// Load-balanced backend group
svr.set_reverse_proxy("/api/*",
    std::vector<server::upstream_backend>{ {"http://a:8080"}, {"http://b:8080", 2} },
    server::upstream_locator::least_connections);
```

`location` is a route pattern, not a bare prefix: `"/api"` matches only the exact
path `/api`; use `"/api/*"` to cover its subpaths (`*` consumes at least one segment
and does not match `/api` itself). Only a static prefix is supported; do not use
`:param` or `{name:regex}` dynamic segments, because the upstream path is rewritten
from the literal prefix.

`server::proxy_interceptor` hooks: `on_upstream_request`, `on_upstream_request_body`, `on_upstream_response`, `on_upstream_response_body`. Global middleware applies to proxy routes as well.

Upstream exchanges are bounded by an **idle** timeout, not a total one: as long as the upstream keeps producing (or accepting) bytes, the relay continues — streaming responses (SSE, chunked downloads) and slow uploads are not cut off. A pause longer than 60 seconds between two reads/writes tears the exchange down (the equivalent of nginx's `proxy_read_timeout` / `proxy_send_timeout`).

## Server Configuration

```cpp
svr.set_read_timeout(std::chrono::seconds(10));
svr.set_write_timeout(std::chrono::seconds(10));
svr.set_header_limit(16 * 1024);        // max request header bytes
svr.set_body_limit(100 * 1024 * 1024);  // max request body bytes
svr.set_logger(my_spdlog_logger);

svr.set_form_data_config(httplib::form_data::param{
    .save_dir = "/tmp/uploads",
    .max_file_size = 10 * 1024 * 1024,   // per part; 0 = unlimited
    .max_fields = 128,
    .remove_uploaded_files = true });    // delete temp parts after the request

svr.set_compress_content_types([](std::string_view ct) {
    return ct.starts_with("text/") || ct.starts_with("application/json");
});
```

Uploaded parts are written as `<16 hex>_<client filename>` so concurrent requests never overwrite each other; read the real path from `field::file_path` (i.e. `form_data::field::file_path`). With `remove_uploaded_files` the server deletes each part once the response has been sent; move the file inside the handler to keep it.

The local endpoint (useful after `listen(port=0)`) is available via `svr.local_endpoint()`.

## SSL/TLS

```cpp
#ifdef HTTPLIB_ENABLED_SSL
server::http_server svr(ex);

// From memory (PEM contents)
svr.set_ssl(cert_pem, key_pem, "password");

// From files
svr.set_ssl_file("server.crt", "server.key", "password");

// Client
client::http_client client(ex, "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM-encoded CA contents
#endif
```

## Static File Serving

```cpp
#include <httplib/server/mount_point_entry.hpp>

server::mount_point_entry mp("/static", "/var/www");
mp.set_enabled_directory(true);
mp.set_directory_format(server::mount_point_entry::dir_format_type::html);   // or json
mp.set_default_document_name({ "index.html" });
router.set_static_mount_point(std::move(mp));

// Or mount a directory with middleware
router.set_static_mount_point("/secure-storage", "/data",
    middleware::basic_auth_middleware{...});
```

A URL without a trailing `/` is redirected with 301 only when the directory exists. If directory
listing is disabled and the directory has no default document, no redirect is issued and the request
fails with 404 (the slash-less URL does not name a servable file, and this also avoids revealing the
directory's existence). A trailing `/` always means a directory request (default document or
listing); when listing is disabled and there is no default document it returns 403, and a file
followed by `/` returns 404.
A decoded `%2F` inside a segment is rejected with 400 instead of becoming a filesystem separator.

## Threading Model

This library is built on Boost.Asio coroutines. The constraints most easily tripped over:

- **Coroutines are not serialization.** Two coroutines spawned onto the same strand still
  interleave at every `co_await`. strand guarantees "never simultaneously", not
  "never interleaved". Invariants that span an `co_await` must be protected by a mutex or
  atomic; strand alone is not enough.
- **Socket I/O is serialized by strand, not by mutex.** Every `async_read` / `async_write`
  entry point hops onto the target strand first and holds no mutex during the socket
  operation. Re-snapshot `stream_` before each operation: a concurrent `async_close()` only
  makes in-flight operations return an error code, never a null dereference.
- **At most one request in flight per client** (single-flight). This is not enforced at
  runtime; violating it interleaves reads and writes on the same socket, which is undefined.
- **Routes are configuration-time only.** `httplib::server::router` has no internal locking;
  registering routes while serving is undefined behavior.
- **Scalar configuration is changeable at runtime**: always via `std::atomic`; pointer-shaped
  configuration via `std::atomic<std::shared_ptr<T>>` snapshots.

For the full picture (per-component strand topology, `sessions_` ownership, the shutdown
sequence that makes `router_.reset()` lock-free, and the list of APIs that require an idle
connection) see [THREAD_MODEL.md](THREAD_MODEL.md).

## Client Features

```cpp
// Async request shorthands
auto r1 = co_await client.async_get("/api/data");
auto r2 = co_await client.async_post("/api/json", boost::json::value{{"ok", true}});
auto r3 = co_await client.async_put("/api/data", "text", "text/plain");
auto r4 = co_await client.async_del("/api/data/1");
auto r5 = co_await client.async_options("/api/data");

// Request as an object (method + target + headers + body)
client::request req{httplib::method::post, "/upload"};
req.set(httplib::field::content_type, "application/json");
req.set_body(boost::json::value{{"k", "v"}});
auto r6 = co_await client.async_send_request(req);

// Lazy request: stream the request body yourself
auto lr = client.create_lazy_request();
co_await lr->write_header(httplib::method::post, "/stream", headers);
co_await lr->write_body(net::buffer(chunk), /*more=*/true);
auto lresp = co_await lr->read_response_lazy();     // body read later

// Lazy response: read the body on demand
auto resp = co_await client.async_send_request(req, client::http_client::body_mode::lazy);
if (resp) {
    auto body = co_await resp.value().read_string();   // std::string, throws system_error on failure
    // or stream it straight to a file (throws system_error on failure):
    // co_await resp.value().read_to_file("download.bin");
}

// File download to disk (auto chunked + content-encoding)
co_await client.async_download(httplib::method::get, "/files/large.bin", "local_copy.bin");

// Timeout and redirect policies
client.set_timeout(std::chrono::seconds(5));
client.set_timeout_policy(client::http_client::timeout_policy::overall);   // or step / never
client.set_max_redirects(5);         // 0 = do not follow redirects
client.set_download_rate_limit(1024 * 1024);
```

### Downloader

```cpp
#include <httplib/client/downloader.hpp>

client::downloader dl(ex, pool);   // pool is shared_ptr<client::http_client_pool>
dl.set_config({ .resume = true });
dl.set_progress_callback([](client::downloader::progress_info const& p) { /* ... */ });
co_await dl.async_download("https://example.com/big.iso", "big.iso");
```

### Disk Cache

```cpp
#include <httplib/client/disk_cache.hpp>

auto cache = std::make_shared<client::disk_cache>("/tmp/httplib-cache");
cache->set_max_size(512ull * 1024 * 1024);
cache->set_max_age(std::chrono::hours(24));
dl.set_cache(cache);
```

### Proxy Client (raw tunnel)

```cpp
#include <httplib/client/proxy_client.hpp>

client::proxy_client pc(ex, "proxy.internal", 3128);
boost::system::error_code ec;
co_await pc.async_connect("example.com:443", {}, ec);
```

## Database

The database core (`session`, pooling, binding, result decoding) is always built and needs no
switch. Enable backends individually:

```bash
# SQLite only
cmake .. -DHTTPLIB_ENABLED_DATABASE_SQLITE=ON
# Other backend options: HTTPLIB_ENABLED_DATABASE_MYSQL / HTTPLIB_ENABLED_DATABASE_ODBC
```

Backend names: `"sqlite"`, `"mysql"`, `"odbc"`. A backend that was not enabled is not registered,
so `connect()` / `make_pool()` fail with the `unknown_backend` error code.

```cpp
#include <httplib/db/runtime/session.hpp>
#include <httplib/db/config.hpp>
#include <httplib/db/sql/bind.hpp>
#include <httplib/db/value/into.hpp>
#include <httplib/db/retry.hpp>
#include <httplib/db/runtime/pool.hpp>

namespace db = httplib::db;

// Connect with a backend name + connection string
auto sess = co_await db::session::connect(ex, "sqlite", "db=:memory:");
// MySQL: "host=127.0.0.1 port=3306 user=root password=... db=main"
// Configs: db::mysql_config / db::sqlite_config / db::odbc_config, each with to_connection_string()

co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

// Parameterized query with named binds; NULL via nullptr / std::nullopt
// query() prepares/executes/closes each time and is never cached; use sess.stmt(...) to reuse
co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                    db::bind("id", 1),
                    db::bind("name", std::string("alice")),
                    db::bind("n", 42));

// Read rows
auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
for (std::size_t i = 0; i < r.row_count(); ++i) {
    auto id   = r[i].as_int64("id");     // std::optional
    auto name = r[i].as_string("name");
}

// Extract directly into variables (vector = all rows, optional = first row, scalar = first row)
std::vector<std::string> names;
co_await sess.query("SELECT name FROM t ORDER BY id", db::into(names));

// Read a whole row into a struct: describe public data members with BOOST_DESCRIBE and the
// member names default to the column names (single row / all rows / first row / fixed arrays /
// explicit mapping / JSON columns / inheritance -- see "Reading rows into structs (DTO)" below)
// #include <boost/describe/class.hpp>
struct User {
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
BOOST_DESCRIBE_STRUCT(User, (), (id, name, score))

auto rows = co_await sess.query("SELECT id, name, score FROM users ORDER BY id");
User one = rows[0].to<User>();                  // single row

std::vector<User> users;                        // all rows (dynamic array)
co_await sess.query("SELECT id, name, score FROM users", db::into(users));

// Prepared statements: only stmt()/execute() reuse the session's LRU cache; query() does not
// bind() sets reusable defaults; binds passed to execute(...) apply to that call only
auto stmt = sess.stmt("INSERT INTO t VALUES (:id, :name, :n)");
co_await stmt.bind("id", 2).bind("name", "bob").bind("n", 7).execute();
co_await stmt.execute(db::bind("id", 3)); // id overridden for this call; name/n keep defaults

// Composable SQL fragments: text and binds travel together; join() builds lists
// #include <httplib/db/sql/fragment.hpp> (text + binds); conditions live in <httplib/db/sql/expr.hpp>
using namespace httplib::db::literals;
auto cond = db::fragment { "id = :id" }.bind("id", 1);
auto tail = " AND name = :name"_sql;
tail.bind("name", "alice");
auto q = "SELECT * FROM t WHERE "_sql + db::sql::join(" AND ", { cond, tail });

// Conditions have exactly one type: eq / in_ / is_null / like / and_ all take and return
// db::sql::expr; placeholder names are generated at render time, so they plug straight
// into where(expr) / having(expr)
auto c1 = db::sql::eq(std::string("NG"), db::identifier_parts{"state"});
auto c2 = db::sql::eq(std::string("OK"), db::identifier_parts{"state"});

// and_/or_: skip empty conditions, wrap multiple ones in one pair of parens joined by AND / OR
auto where = db::sql::and_({ c1, c2 }); // ({col} = :v AND {col} = :v)
auto same = c1 && c2;                   // equivalent; c1 || c2 and c1 && (c2 || c3) also work
// note: && / || are overloaded operators and do not short-circuit

// in_: empty range -> '1 = 0', otherwise '{col} IN (:v, :v, ...)'
auto in = db::sql::in_(std::vector<int64_t> { 1, 2, 3 }, db::identifier_parts{"id"});
auto in2 = db::sql::in_(std::vector<int64_t> { 4 }, db::identifier_parts{"t", "id"});

// values_clause: bulk INSERT VALUES from std::tuple rows; empty range returns an empty fragment
// one identifier_parts per column, and the count must match the tuple size
std::vector<std::tuple<int64_t, std::string>> rows { { 1, "a" }, { 2, "b" } };
auto values = db::sql::values_clause(
    rows, db::identifier_parts{"id"}, db::identifier_parts{"name"});
auto ins = "INSERT INTO t"_sql + values;

// placeholders are resolved with the backend's lexical rules before execution:
// a missing bind throws, unused named binds are ignored (no DB access)
co_await sess.query(q);                         // text and binds take effect together

auto s2 = sess.stmt(std::move(q));              // rvalue overload takes the fragment over, no copy
co_await s2.execute();

// Table/column identifiers use {name} placeholders via bind_ident(parts) / bind_ident(name, parts);
// each part is validated at bind time (letters/digits/underscore, not starting with a digit)
// and quoted by the backend instead of being pasted verbatim; invalid parts throw
// db::error::invalid_identifier.
// bind_ident only takes identifier_parts; build the list with db::identifier_parts{"a", "b"}.
co_await sess.query("SELECT {col} FROM {tbl} WHERE id = :id",
                    db::bind_ident("col", db::identifier_parts{"name"}),
                    db::bind_ident("tbl", db::identifier_parts{"t"}),
                    db::bind("id", 1));

// Transactions
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (3, 'carol', 9)");
});

// Retry is opt-in at the call site (the library never retries implicitly).
// Single statement: pass a retry policy among the variadic args.
co_await sess.query("UPDATE t SET n = :n WHERE id = :id",
                    db::bind("n", 10), db::bind("id", 3),
                    db::retry_deadlock());

// Transaction-level retry: rolls back and re-runs the whole callback.
// The callback must be safe to execute more than once.
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (4, 'dave', 1)");
}, db::retry_deadlock());

// Connection pool (hand out sessions; returned on handle destruction)
db::pool_params p;
p.min_connections = 2;
p.max_connections = 8;
auto pool = std::make_shared<db::connection_pool>(
    db::make_pool(ex, "sqlite", "db=app.db", p));
auto handle = co_await pool->async_acquire();
co_await handle->query("SELECT 1");
```

`sess.set_query_logger(cb)` receives a `db::query_log_entry` (SQL, duration, affected rows, ...) per statement, for slow-query metrics and auditing.

**Retries are off by default and only happen where the caller asks for them**: `db::retry_deadlock()` retries deadlocks / serialization failures only (MySQL 1213, SQL Server 1205, SQLSTATE 40001, SQLite BUSY), `db::retry_transient()` additionally retries lost connections (at-least-once, so the statement may run twice), and `retry_policy` exposes `max_attempts` / backoff / total time budget / `observer`. Statement-level retry inside a transaction throws `error::invalid_retry_scope`; use `with_transaction(f, db::retry_deadlock())` to re-run the whole transaction. Multi-statement text SQL is never replayed, and a lost connection during COMMIT raises `error::outcome_unknown` without retrying.

Errors are thrown as `db::db_exception` carrying a `boost::system::error_code`. Deadlocks, lock-wait timeouts, lost connections and unknown commit outcomes are normalized to `db::error::deadlock` / `lock_timeout` / `connection_lost` / `outcome_unknown`.

### Reading rows into structs (DTO)

One `HTTPLIB_DTO` line both describes the public data members and registers the type; the **member names then default to the column names** -- no hand-written `db::map_columns(...)` mapping needed. The whole DTO mapping only needs two macros:

| Macro | Purpose | Where to write it |
| --- | --- | --- |
| `HTTPLIB_DTO(type, bases, members)` | describe + register (shared by the database and JSON) | the type's namespace |
| `HTTPLIB_DTO_ALIAS(type, member, "name")` | alias (optional; the database column name and the JSON field name share one name) | the namespace that declares the type (same place as `HTTPLIB_DTO`) |

```cpp
#include <httplib/db.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;   // use optional for nullable columns
};
// Equivalent to BOOST_DESCRIBE_STRUCT(user, (), (id, name, score)) + registration;
// a missing registration is a compile error in row::to / db::into
HTTPLIB_DTO(user, (), (id, name, score))
```

Member types must be ones `row::get` supports: scalars / text / temporal / `boost::json::value`. A member cannot itself be another struct (see the JSON section below -- interpreting a JSON column is up to you, via Boost.JSON).

#### Single row: `row::to`

```cpp
db::result res = co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 1));

user u = res[0].to<user>();                     // member name = column name

// Explicit mapping when the column names differ
user u2 = res[0].to<user>(db::map_columns(
    db::map_column<&user::id>("user_id"),
    db::map_column<&user::name>("nick"),
    db::map_column<&user::score>("points")));
```

#### Batch: `db::into`

| Target variable | Call | Rows read |
| --- | --- | --- |
| `std::vector<T>` | `db::into(v)` | all rows (cleared first) |
| `std::optional<T>` | `db::into(v)` | first row |
| `T` (plain object) | `db::into(v)` | first row |
| `std::array<T, N>` | `db::into(v)` | at most N rows |
| `T[N]` (C array) | `db::into(v)` | at most N rows |

```cpp
std::vector<user> users;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(users));

std::optional<user> one;
co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 2), db::into(one));

user bare;
co_await sess.query("SELECT id, name, score FROM users LIMIT 1", db::into(bare));

std::array<user, 100> page;                     // paginate a fixed number of rows
co_await sess.query("SELECT id, name, score FROM users LIMIT 100", db::into(page));

user top3[3];                                   // C arrays work too
co_await sess.query("SELECT id, name, score FROM users LIMIT 3", db::into(top3));

// Multiple extractors share a single pass over the result set
std::optional<user> first;
std::vector<user> all;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(first), db::into(all));
```

Batch read with an explicit mapping:

```cpp
std::vector<user> users;
co_await sess.query("SELECT user_id, nick, points FROM users",
                    db::into(users, db::map_columns(db::map_column<&user::id>("user_id"),
                                                    db::map_column<&user::name>("nick"),
                                                    db::map_column<&user::score>("points"))));
```

#### Single-column reads

There are three ways to address a column, and they apply only to single-column extractors (the whole-row DTO overloads take no column name/index):

```cpp
std::vector<int64_t> ids;
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, "id")); // by name
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, 0));    // by index
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids));       // by declaration order (column 0)

std::optional<std::string> name;
co_await sess.query("SELECT name FROM users WHERE id = 1", db::into(name, "name"));
```

#### JSON columns: delegated to Boost.JSON

The database layer reads a column as a value and never interprets JSON content. Convert it yourself when you need a struct:

```cpp
// Read: column -> boost::json::value -> struct (same BOOST_DESCRIBE)
auto jv = res[0].get<boost::json::value>("data"); // std::optional; NULL -> nullopt
if (jv)
{
    user u = boost::json::value_to<user>(*jv);    // or try_value_to for a result instead of throwing
}

// Batch: value_to the same column for each row
for (std::size_t i = 0; i < res.row_count(); ++i)
{
    if (auto v = res[i].get<boost::json::value>("data"))
    {
        auto u = boost::json::value_to<user>(*v);
    }
}

// Write: db::bind(boost::json::value_from(u))
co_await sess.query("INSERT INTO t(data) VALUES (:d)", db::bind("d", boost::json::value_from(u)));
```

`row::as_json(size_t)` / `as_json(name)` are equivalent to `get<boost::json::value>`. For field-name aliases, use `httplib::json::value_from` / `value_to<T>` (see "JSON Utilities").

#### Inherited members

Describe the base with `HTTPLIB_DTO` too and list it in the derived type; base public members map automatically:

```cpp
struct base { int64_t id = 0; std::string name; };
HTTPLIB_DTO(base, (), (id, name))

struct derived : base { double score = 0.0; };
HTTPLIB_DTO(derived, (base), (score))

auto d = res[0].to<derived>();   // id / name / score all map automatically
```

#### Field aliases (`HTTPLIB_DTO_ALIAS`)

When a database column name differs from the member name, you can bind an alias to the member **once** with `HTTPLIB_DTO_ALIAS` instead of repeating `db::map_columns(...)` at every call site. `row::to<T>()` / `db::into(...)` then use it automatically. The same name is also used as the JSON field name (there is no second alias mechanism):

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
// Describe + register in one line; a missing registration is a compile error
HTTPLIB_DTO(user, (), (id, name, score))

// The database column name and the JSON field name share this one; same place as HTTPLIB_DTO (global for a global type)
HTTPLIB_DTO_ALIAS(user, id, "user_id")
HTTPLIB_DTO_ALIAS(user, name, "nick")

user u = res[0].to<user>();                     // id reads user_id, name reads nick
std::vector<user> v;
co_await sess.query("SELECT user_id, nick, score FROM users", db::into(v));
```

Rules and edge cases:

- `HTTPLIB_DTO(type, bases, members)` expands to `BOOST_DESCRIBE_STRUCT` plus the registration and **must be written in the namespace that declares the type** (global scope for global types). When the type can only be described with `BOOST_DESCRIBE_CLASS` (inside the class body), register it separately with `HTTPLIB_DTO_REGISTER(type)`. The database and JSON **share this registration**.
- `HTTPLIB_DTO_ALIAS(type, member, "name")` expands to a `constexpr` `httplib_dto_alias(...)` overload bound by ADL to the member pointer, so it is written **in the namespace that declares the type, like `HTTPLIB_DTO`**. Placed elsewhere (for example at global scope for a namespaced type) the alias is invisible to ADL and the macro's `static_assert` stops the build instead of silently falling back to the member name. The name must be a string literal; members without an alias keep using the member name.
- The alias is used for both the database column name and the JSON field name; they **can no longer differ**. When a particular query needs a different database column name, override it with an explicit `db::map_columns(...)`.
- The registration must live in a **header visible to every translation unit that uses `row::to<T>()` / `db::into(...)` / `value_from` / `value_to`** (usually the type's own declaration). A missing registration is a **compile-time `static_assert`**, never a silent fallback to member names - this ODR guard turns "the alias is visible in some TUs only" from silent undefined behavior into a compile error. Explicit column maps (`row::to<T>(db::map_columns(...))` / `db::into(v, db::map_columns(...))`) do not derive names from members and therefore need **no registration**.
- Column name precedence: explicit `db::map_columns(...)` > `HTTPLIB_DTO_ALIAS` > member name.
- An alias must not collide with another member name or alias of the same level (two members would resolve to the same column/key) - that is a **compile-time error whose diagnostic names the colliding member**.

#### Semantics and edge cases

| Case | Behavior |
| --- | --- |
| Member is `std::optional<U>`, column is NULL | -> `nullopt` |
| Member is plain `U`, column is NULL | keeps the `T{}` default, not overwritten |
| Member name not found in the result set | `db_exception` with `error::column_not_found` (also on empty results, since columns are resolved up front) |
| Array too small (rows > N) | `db_exception` with `error::too_many_rows` (no silent truncation); the first N rows were written |
| Fewer rows than N | remaining elements keep their previous value |
| Empty result + `vector<T>` | cleared first, ends up empty |
| Empty result + `optional<T>` / plain `T` / array | keeps its previous value (not `nullopt`) |
| Single-column `vector<T>` / plain `T` hits NULL | throws `error::null_value` |
| Single-column `optional<T>` hits NULL | -> `nullopt` |
| Unsupported DTO member type | compile-time `static_assert`, not a runtime error |

A full runnable version lives in `examples/db_dto_demo` (build with `-DHTTPLIB_ENABLED_EXAMPLES=ON` and `-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON`).

## JSON Utilities

JSON field-name customization is a **standalone module** (`#include <httplib/json.hpp>`, namespace `httplib::json`) that does not depend on the database. The shared `HTTPLIB_DTO` describes and registers the type, the shared `HTTPLIB_DTO_ALIAS` binds a member name, and `value_from` / `value_to` apply the aliases; all other conversion still delegates to Boost.JSON (the names follow Boost.JSON's `value_from` / `value_to` order so the two are drop-in interchangeable):

```cpp
#include <httplib/json.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
};
// Equivalent to BOOST_DESCRIBE_STRUCT(user, (), (id, name)) + registration; omitting it is a compile error
HTTPLIB_DTO(user, (), (id, name))

// Field aliases: written in the type's namespace, same place as HTTPLIB_DTO; the database column name uses the same name
HTTPLIB_DTO_ALIAS(user, id, "user_id")
HTTPLIB_DTO_ALIAS(user, name, "user_name")

auto jv = httplib::json::value_from(u);          // {"user_id":...,"user_name":...}
user u2 = httplib::json::value_to<user>(jv);     // read back via the aliases
```

Rules and edge cases:

- Only `httplib::json::value_from` / `value_to` consult it; calling `boost::json::value_from` / `value_to` directly still uses member names.
- Members without an alias fall back to the member name, so alias only the ones that differ; only public data members participate.
- `T` may be a described type itself, or an `std::optional` / sequence container / string-keyed map / `pair` / `tuple` whose leaf is a described type (e.g. `value_from(users)` serializes a `vector<user>` directly).
- `HTTPLIB_DTO(type, bases, members)` expands to `BOOST_DESCRIBE_STRUCT` plus the registration and **must be written in the namespace that declares the type** (global scope for global types); when the type can only be described with `BOOST_DESCRIBE_CLASS`, register it separately with `HTTPLIB_DTO_REGISTER(type)`. The database's whole-row mapping **shares this registration**.
- `HTTPLIB_DTO_ALIAS` expands to a `constexpr` `httplib_dto_alias(...)` overload and is written **in the namespace that declares the type**; a misplaced alias is a `static_assert` failure, not a silent fallback to the member name. The name must be a string literal. The same name is both the database column name and the JSON field name.
- Every type that takes part in the mapping (including nested DTO types) must first be **registered**; the registration and the aliases must live in a **header visible to every translation unit that uses `value_from` / `value_to`** (usually the type's own declaration). A missing registration is a **compile-time `static_assert`**, never a silent fallback to member names - this ODR guard turns "the alias is visible in some TUs only" from silent undefined behavior into a compile error. Writing `HTTPLIB_DTO_ALIAS` without registering the type is a compile error too. When the whole type tree has no aliases the adapters pass through without a copy, but the registration check is **not** skipped.
- Inherited public members are covered too (describe the base and list it in the derived type). An alias is keyed by the **class that declares the member**: a base-class alias applies to derived types, but a derived type **cannot** give an inherited member a different alias (it is the same key, so writing it again is a redefinition).
- **Aliases apply recursively**, following Boost.JSON's own conversion model: nested described types, `std::optional`, sequence-like containers (`is_sequence_like`, e.g. `vector` / `array` / `deque` / `list` / `set` / custom containers), string-keyed maps (`is_map_like`, e.g. `map` / `unordered_map`) and tuple-like types (`pair` / `tuple`), in any nesting; an empty `optional` (JSON `null`) stops the recursion and map **keys are data** (never renamed).
- Aliases do not descend into `std::variant` (JSON carries no branch tag) or types with a custom `tag_invoke` conversion (whose keys may not be member names); those members keep Boost.JSON's behavior.
- Aliases are bound per type, so a **template type must be aliased per instantiation** (`HTTPLIB_DTO_ALIAS(box<int>, value, "v")`).
- An alias must not collide with another member name (or another alias) of the same level - that is a **compile-time error whose diagnostic names the colliding member** (e.g. `dto_alias_conflicts_with_another_field<&app::user::id>`), instead of silently overwriting data; key order is also not guaranteed to match declaration order.
- `value_to` takes whatever shape `T` expects (object / array / `null`), accepts both the alias and the member name (**alias wins**), and otherwise follows Boost.JSON's missing-field rules.
- Renaming needs a mutable copy: `value_to(value const&)` deep-copies the whole JSON tree **for types that actually have aliases** (a tree without any alias is passed through untouched). When you own the value, call `value_to<T>(std::move(jv))` to rewrite in place and skip that copy (a 1 MB aliased payload measured ~3.8x down to ~1.7x the cost of `boost::json::value_to`).

## Query Parameters

`httplib::query::params` is the shared type for URL query strings and `application/x-www-form-urlencoded` bodies (`req.query_params()` / `req.as_form_urlencoded()`), with typed access and encoding built in:

```cpp
auto page  = qp.at<int64_t>("page", 1);    // default when the key is missing; still throws on bad values
auto size  = qp.try_at<int64_t>("size");   // non-throwing: not_found for a missing key, invalid_value for a bad one
auto tags  = qp.all("tag");                // all values of a repeated key; throws on a bad one
auto checked = qp.try_all<int64_t>("id");  // non-throwing variant: a missing key yields an empty list
bool has_page = qp.has("page");
std::string body = qp.encoded();           // a=1&b=2 (form-urlencoded, space becomes +)
```

A whole group of parameters can be read into a struct at once, reusing the same `HTTPLIB_DTO` + `HTTPLIB_DTO_ALIAS` as the database and JSON adapters (an alias is at the same time the database column name, the JSON field name and the query key):

```cpp
#include <httplib/query.hpp>

struct page_query
{
    int64_t index = 0;
    std::optional<int64_t> size;
    std::vector<std::string> tags;
};
HTTPLIB_DTO(page_query, (), (index, size, tags))
HTTPLIB_DTO_ALIAS(page_query, index, "page")                     // read ?page=2 instead of ?index=2

auto q = httplib::query::from<page_query>(req.query_params());   // ?page=2&size=20&tags=a&tags=b
httplib::query::params p = httplib::query::to(q);                // the other direction: build a client query
```

Semantics and edge cases:

| Case | Behavior |
| --- | --- |
| Missing key | Not an error: a `std::optional` member becomes `nullopt`, other members keep the struct default |
| Unknown key | Ignored (there is no "unknown parameter" check) |
| Repeated key + `std::vector<T>` member | Collects every value in order; a missing key yields an empty list |
| Repeated key + scalar member | Takes the first value (same as `at`) |
| Value cannot be converted | `try_from` returns `error::invalid_value`; `from` throws `boost::system::system_error` (same as `at`) |
| Unsupported member shape | Compile-time `static_assert`, never a runtime error |
| Type not registered with `HTTPLIB_DTO` | Compile-time `static_assert` (the same ODR guard that keeps an alias from being visible in only some TUs) |

- Only three member shapes are supported: a scalar (integer / floating-point / `bool` / `std::string`), `std::optional<scalar>` and `std::vector<scalar>`. **Nested described structs are not supported** (a query string is a flat key/value table, there is no `a.b` syntax), and neither are **`std::string_view` members** (the view points into `params`' storage, so a DTO that outlives the request would dangle).
- `query::to(obj)` writes back: a null `optional` and an empty `vector` **produce no key at all**, a `bool` becomes `true` / `false`, integers and floating-point numbers go through `std::to_string`; percent-encoding is left to `encoded()`.
- Only public data members participate (whatever `BOOST_DESCRIBE` exposes). Inherited members work too, and a base-class alias applies to derived types (see the alias rules above).
- Keys are case-sensitive with no `kebab-case` normalization: `?Page=1` and `?page=1` are two different keys. To rename one, bind an alias (which then also becomes the database column name and the JSON field name).
- A form body is the same type, so the same mapping applies directly: `auto form = co_await req.read_form_urlencoded(); auto q = httplib::query::from<page_query>(form);`
- `#include <httplib/query.hpp>` pulls in both `params` and `httplib::query`; include `httplib/query/conversion.hpp` alone for DTO mapping only (it drags in Boost.Describe), or `httplib/query/params.hpp` for `params` alone.

## URL Utilities

```cpp
#include <httplib/url/url.hpp>

auto parsed = url::parse_url("https://example.com:8443/api?x=1");
if (parsed) {
    parsed->host;             // "example.com"
    parsed->effective_port(); // 8443
    parsed->is_ssl();         // true
    parsed->target();         // "/api?x=1"
    parsed->to_url();
}

auto target = url::resolve("/a/b", "../c");           // "/c"
auto host_hdr = url::make_host_value("example.com", 443, url::scheme::tls);
auto url_str  = url::make_url_value("example.com", 443, url::scheme::tls, "/api");
auto encoded  = url::url_encode("a b/c");        // "a%20b%2Fc" (RFC 3986)
auto decoded  = url::url_decode("a%20b%2Fc");    // "a b/c", '+' stays literal
auto form_enc = url::form_urlencode("a b/c");    // "a+b%2Fc" (form-urlencoded)
auto form_dec = url::form_urldecode("a+b%2Fc");  // "a b/c", '+' becomes space
```

## Examples

All examples are built when `HTTPLIB_ENABLED_EXAMPLES=ON` (default for root builds):

- `examples/demo` - server + client + WebSocket demo covering routing, middleware, streaming, SSE/NDJSON and the connection pool
- `examples/db_dto_demo` - read result rows into structs (single row / `vector` / `optional` / fixed array)
- `examples/download_demo` - downloader demo
- `examples/stress_test` - wrk-like benchmark (`--url`, `-c`, `-d`, `-X`, `--body`)

## License

This project is distributed under the Boost Software License, Version 1.0. See `LICENSE`.
