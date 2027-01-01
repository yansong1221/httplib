# 客户端功能

> 返回 [README](../../README.md)

```cpp
// 异步请求快捷方法
auto r1 = co_await client.async_get("/api/data");
auto r2 = co_await client.async_post("/api/json", boost::json::value{{"ok", true}});
auto r3 = co_await client.async_put("/api/data", "text", "text/plain");
auto r4 = co_await client.async_del("/api/data/1");
auto r5 = co_await client.async_options("/api/data");

// 以对象形式构造请求（方法 + target + 头 + body）
client::request req{httplib::http::method::post, "/upload"};
req.set(httplib::http::field::content_type, "application/json");
req.set_body(boost::json::value{{"k", "v"}});
auto r6 = co_await client.async_send_request(req);

// 惰性请求：自行流式写请求体
auto lr = client.create_lazy_request();
co_await lr->write_header(httplib::http::method::post, "/stream", headers);
co_await lr->write_body(net::buffer(chunk), /*more=*/true);
auto lresp = co_await lr->read_response_lazy();     // body 稍后再读

// 惰性响应：按需读取 body
auto resp = co_await client.async_send_request(req, client::http_client::body_mode::lazy);
if (resp) {
    auto body = co_await resp.value().read_string();   // std::string，失败抛 system_error
    // 或直接流式写入文件（失败抛 system_error）：
    // co_await resp.value().read_to_file("download.bin");
}

// 文件下载到磁盘（自动处理 chunked 与 content-encoding）
co_await client.async_download(httplib::http::method::get, "/files/large.bin", "local_copy.bin");

// 超时与重定向策略
client.set_timeout(std::chrono::seconds(5));
client.set_timeout_policy(client::http_client::timeout_policy::overall);   // 或 step / never
client.set_max_redirects(5);         // 0 = 不跟随重定向
client.set_download_rate_limit(1024 * 1024);
```

## HTTP/2

默认客户端保持 HTTP/1.1；通过 `set_http_protocol()` 显式选择协议集合（详见 [HTTP/2](http2.md)；
TLS 端点上的 HTTP/3 见 [HTTP/3](http3.md)）。
连接池按 `(host, port, scheme, protocols)` 分组复用连接：通过 `async_acquire()` 的协议参数指定
策略（默认 HTTP/1.1），池在新建与归还连接时按该策略配置连接；不合法组合通过句柄错误返回。

```cpp
client.set_http_protocol(client::http_protocol::h2c);                                 // 明文 h2c prior-knowledge
tls_client.set_http_protocol(client::http_protocol::http2);                           // TLS 仅 ALPN h2
tls_client.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2); // ALPN 优先 h2，回落 HTTP/1.1

auto handle = co_await pool.async_acquire("http://127.0.0.1:8080", client::http_protocol::h2c);
```

HTTP/2 与 HTTP/3 前端均支持同一 `http_client` 上的并发多路复用（每个请求一条独立流），
可直接在同一个 client 上并发 `co_await` 多个请求（例如 `httplib::util::when_all`）：
`tls_client.set_http_protocol(client::http_protocol::http3)` 后用同一句柄并发发起多条
`async_get`。逐流超时只取消该流（HTTP/2 发 `RST_STREAM(CANCEL)`，HTTP/3 重置该 QUIC 流），
连接与其他流保持可用。不合法组合抛 `std::invalid_argument`，未编译进库的能力抛
`protocol_not_supported`。

## Downloader

```cpp
#include <httplib/client/downloader.hpp>

client::downloader dl(ex, pool);   // pool 为 shared_ptr<client::http_client_pool>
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

## Proxy Client（原始隧道）

```cpp
#include <httplib/client/proxy_client.hpp>

client::proxy_client pc(ex, "proxy.internal", 3128);
boost::system::error_code ec;
co_await pc.async_connect("example.com:443", {}, ec);
```
