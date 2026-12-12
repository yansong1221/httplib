# Reverse Proxy

> Back to [README](../../README.md)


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
