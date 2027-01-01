# Client Features

> Back to [README](../../README.md)


```cpp
// Async request shorthands
auto r1 = co_await client.async_get("/api/data");
auto r2 = co_await client.async_post("/api/json", boost::json::value{{"ok", true}});
auto r3 = co_await client.async_put("/api/data", "text", "text/plain");
auto r4 = co_await client.async_del("/api/data/1");
auto r5 = co_await client.async_options("/api/data");

// Request as an object (method + target + headers + body)
client::request req{httplib::http::method::post, "/upload"};
req.set(httplib::http::field::content_type, "application/json");
req.set_body(boost::json::value{{"k", "v"}});
auto r6 = co_await client.async_send_request(req);

// Lazy request: stream the request body yourself
auto lr = client.create_lazy_request();
co_await lr->write_header(httplib::http::method::post, "/stream", headers);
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
co_await client.async_download(httplib::http::method::get, "/files/large.bin", "local_copy.bin");

// Timeout and redirect policies
client.set_timeout(std::chrono::seconds(5));
client.set_timeout_policy(client::http_client::timeout_policy::overall);   // or step / never
client.set_max_redirects(5);         // 0 = do not follow redirects
client.set_download_rate_limit(1024 * 1024);
```

## HTTP/2

The client stays on HTTP/1.1 by default; opt into a protocol set with `set_http_protocol()`
(see [HTTP/2](http2.md); for HTTP/3 on TLS endpoints see [HTTP/3](http3.md)). The pool keys connections by `(host, port, scheme, protocols)`: pass
the policy to `async_acquire()` (HTTP/1.1 by default); the pool applies it when creating and
returning connections, and invalid combinations are returned as handle errors.

```cpp
client.set_http_protocol(client::http_protocol::h2c);                                 // plaintext h2c prior-knowledge
tls_client.set_http_protocol(client::http_protocol::http2);                           // TLS ALPN h2 only
tls_client.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2); // ALPN prefers h2, falls back to HTTP/1.1

auto handle = co_await pool.async_acquire("http://127.0.0.1:8080", client::http_protocol::h2c);
```

Both the HTTP/2 and HTTP/3 frontends multiplex concurrent requests on one `http_client` (one
stream each): `co_await` multiple requests on the same client (for example with
`httplib::util::when_all`). After
`tls_client.set_http_protocol(client::http_protocol::http3)`, several `async_get` calls on that
same handle share one QUIC connection concurrently. A per-stream timeout only cancels that stream
(`RST_STREAM(CANCEL)` for HTTP/2, resetting the QUIC stream for HTTP/3), keeping the connection
and other streams usable. Invalid combinations throw `std::invalid_argument`; capabilities not
compiled into the library throw `protocol_not_supported`.

## Downloader

```cpp
#include <httplib/client/downloader.hpp>

client::downloader dl(ex, pool);   // pool is shared_ptr<client::http_client_pool>
dl.set_config({ .resume = true });
dl.set_progress_callback([](client::downloader::progress_info const& p) { /* ... */ });
co_await dl.async_download("https://example.com/big.iso", "big.iso");
```

## Disk Cache

```cpp
#include <httplib/client/disk_cache.hpp>

auto cache = std::make_shared<client::disk_cache>("/tmp/httplib-cache");
cache->set_max_size(512ull * 1024 * 1024);
cache->set_max_age(std::chrono::hours(24));
dl.set_cache(cache);
```

## Proxy Client (raw tunnel)

```cpp
#include <httplib/client/proxy_client.hpp>

client::proxy_client pc(ex, "proxy.internal", 3128);
boost::system::error_code ec;
co_await pc.async_connect("example.com:443", {}, ec);
```
