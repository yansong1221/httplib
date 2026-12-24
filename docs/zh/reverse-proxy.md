# 反向代理

> 返回 [README](../../README.md)

```cpp
// 简单的 URL 代理
svr.set_reverse_proxy("/api/*", "http://upstream:8080");

// 带每请求拦截器（改写头、观察 body 等）
svr.set_reverse_proxy("/api/*", "http://upstream:8080",
    [](server::request& req) -> std::shared_ptr<server::proxy_interceptor> {
        return nullptr;   // 或自定义拦截器
    });

// 动态选择上游
struct pick_upstream : server::upstream_provider {
    net::awaitable<std::string> url(server::request& req) override {
        co_return req.target().starts_with("/v1/") ? "http://a:8080" : "http://b:8080";
    }
};
svr.set_reverse_proxy("/api/*", std::make_shared<pick_upstream>());

// 负载均衡后端组
svr.set_reverse_proxy("/api/*",
    std::vector<server::upstream_backend>{ {"http://a:8080"}, {"http://b:8080", 2} },
    server::upstream_locator::least_connections);
```

`location` 是路由模式而非裸前缀：`"/api"` 只匹配精确路径 `/api`，要覆盖 `/api`
下所有子路径必须写 `"/api/*"`（`*` 至少消费一个段，不匹配 `/api` 本身）。该位置
只支持静态前缀，不支持 `:param` 或 `{name:regex}` 等动态段；上游路径按字面前缀重写。

`server::proxy_interceptor` 钩子：`on_upstream_request`、`on_upstream_request_body`、`on_upstream_response`、`on_upstream_response_body`。全局中间件同样作用于代理路由。

上游交换按**空闲**超时而不是总时长收敛：只要上游还在产出（或接收）字节，中继就会继续转发，流式响应（SSE、分块下载）与慢上传因此不会被中途掐断；两次读/写之间停顿超过 60 秒才断开，语义等价 nginx 的 `proxy_read_timeout` / `proxy_send_timeout`。
