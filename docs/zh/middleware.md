# 内置中间件

> 返回 [README](../../README.md)

中间件可按路由应用（以变参形式传入），也可全局应用（`router::use()`）。每个中间件提供 `bool before(...)`，以及可选的 `after(...)`（同步或协程）。

## cors_middleware

```cpp
#include <httplib/server/middleware/cors.hpp>

router.set_http_handler<http::method::get>(
    "/api/data", handler,
    middleware::cors_middleware{}
        .allow_origin("https://example.com")
        .allow_methods({"GET", "POST"})
        .allow_headers({"Content-Type", "Authorization"})
        .allow_credentials(true)
        .max_age(3600));            // 秒
```

## Basic Auth

```cpp
#include <httplib/server/middleware/auth.hpp>

router.set_http_handler<http::method::get>(
    "/api/admin", handler,
    middleware::basic_auth_middleware(
        [](std::string_view user, std::string_view pass) {
            return user == "admin" && pass == "secret";
        }, "Admin Area"));
```

## Bearer Token Auth

```cpp
router.set_http_handler<http::method::get>(
    "/api/protected", handler,
    middleware::bearer_auth_middleware(
        [](std::string_view token) { return token == "my-secret-token"; }));
```

## JWT Auth

```cpp
#include <httplib/jwt.hpp>
#include <httplib/server/middleware/jwt_auth.hpp>

// 按路由
router.set_http_handler<http::method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_issuer("my-app")
        .with_audience("api.example.com"));

// 自定义 scheme / 头名
router.set_http_handler<http::method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_scheme("ApiKey")
        .with_header_name("X-API-Key"));

// 在处理器中读取已校验的 JWT
router.set_http_handler<http::method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto jwt = middleware::fetch<middleware::jwt_auth_middleware>(req);
        auto sub = jwt.get_subject();
        bool has_exp = jwt.has_expires_at();
    },
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")});
```

### JWT Builder 与 Verifier

```cpp
// 创建并签名
auto token = jwt::create()
    .set_subject("alice")
    .set_issuer("my-app")
    .set_expires_in(std::chrono::hours(1))
    .sign(jwt::hs256("secret")).value();

// 解码（返回 result）
auto result = jwt::decode(token);
if (result.has_error()) return;

auto& decoded = result.value();
auto sub = decoded.get_subject();
auto iss = decoded.get_issuer();

// 带 claim 校验
auto verifier = jwt::verify(jwt::hs256("secret"))
    .with_issuer("my-app")
    .with_subject("alice")
    .with_claim("role", [](boost::json::value const& v) { return v == "admin"; });

boost::system::error_code ec;
verifier.verify(decoded, ec);
if (ec) { /* 校验失败 */ }
```

## 限流

```cpp
#include <httplib/server/middleware/rate_limit.hpp>

router.set_http_handler<http::method::get>(
    "/api/limited", handler,
    middleware::rate_limit_middleware(100, std::chrono::seconds(60)));
```

跟踪的客户端数有上限（默认 8192）并按空闲时间回收，内存不会无界增长：

```cpp
middleware::rate_limit_middleware limiter(100, std::chrono::seconds(60));
limiter.max_tracked_clients(8192)                        // 桶表容量硬上限
      .idle_expiration(std::chrono::minutes(5))         // 空闲桶保留时长
      .when_full(middleware::capacity_action::evict_oldest); // 桶满时的策略
```

`when_full` 有两种取值：`evict_oldest`（默认）淘汰最久未访问的桶腾位，每个请求
都被计数，限流不会因为桶满而失效；`reject` 直接返回 429，保护性更强，但攻击者
只要占满桶表就能把之后到达的新客户端挡在门外。

> 限流按 `request::get_client_ip()` 识别的客户端计数。**默认不信任任何代理**，
> 该函数一律返回 TCP 对端地址，忽略 `X-Forwarded-For`——否则任何客户端都能自己
> 声明 IP 从而绕过限流。只有当服务确实部署在反向代理之后时才需要配置可信来源：
>
> ```cpp
> svr.set_trusted_proxies({ "10.0.0.0/8", "::1/128" });
> ```
>
> 配好之后才会从 `X-Forwarded-For` **右往左**跳过同样可信的地址，取第一个非可信
> 地址作为真实客户端（取最左端会被客户端预置的伪造值骗过）。

## Session（基于 Cookie）

```cpp
#include <httplib/server/middleware/session.hpp>

middleware::session_middleware sm;                 // 默认 cookie 名："session_id"
sm.cookie_name("SID")
  .max_age(std::chrono::hours(24))
  .http_only(true)
  .secure(true)
  .same_site_lax();

router.set_http_handler<http::method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto sess = middleware::fetch<middleware::session_middleware>(req);  // shared_ptr<session>
        sess->set("user", "alice");
        auto user = sess->get("user");
    }, std::ref(sm));
```

可通过 `session_middleware(std::shared_ptr<session_store>)` 提供自定义存储后端。`session_store`
只有三个纯虚函数，契约很简单：

- `load(id)` 返回 `std::optional<session>`，即存量会话的**值快照**；不存在或已过期返回 `nullopt`。
  按值返回是硬性要求：返回内部对象的引用或别名，会让两个携带同一 session_id 的并发请求拿到
  同一份可变数据。
- `save(id, writes)` 把 `session_writes` 补丁**逐键原子地**应用到 `id`（不存在则创建）。
  补丁只包含本次请求真正 `set`/`remove` 过的键，所以两个基于同一份基线快照的并发请求不会互相
  覆盖 —— 这是「增量提交」而非「整体替换」的原因。删除以 `nullopt` 显式表达，因此
  `session::remove()` 不会被当成「从未存在」而静默失效。
- `destroy(id)` 删除会话。注意它不是粘性的：store 不记录「已删除」这一事实，随后任何带着补丁的
  提交都会重建会话。

补丁由 `session` 自己记录（`pending_writes()` / `take_pending_writes()`），store 无需也拿不到
`session` 的任何内部状态。

## 全局中间件

一次性对所有路由应用中间件：

```cpp
router.use(
    middleware::cors_middleware{}.allow_origin("https://example.com"),
    middleware::basic_auth_middleware{[](auto...) { return true; }});

router.set_http_handler<http::method::get>("/api/a", handler_a);
router.set_http_handler<http::method::get>("/api/b", handler_b);
```

执行顺序：`global_before -> route_before -> handler -> route_after -> global_after -> post_routing`。

`set_post_routing_handler()` 是最后一个全局钩子，对每个请求在 `global_after` 之后运行；未命中路由（404/405）也适用。`set_http_not_found_handler()` 在 `global_after` 之前运行，未命中路由或 handler 返回 404 都会触发。

## 组中间件

在 `router.group(prefix, aspects...)` 传入的 aspect，或之后在返回的子路由句柄上调用 `use()` 添加的 aspect，只作用于该组及其子组的路由，不影响根路由或其他组：

```cpp
auto api = router.group("/api", auth_middleware{});
api.set_http_handler<http::method::get>("/users", list_users);
api.use(logging_middleware{});  // 与上方路由注册顺序无关，同样生效
```

完整执行顺序为：`global_before -> group_before（外→内） -> route_before -> handler -> route_after -> group_after（内→外） -> global_after -> post_routing`。组中间件沿用 aspect 的短路与异常语义：`before` 返回 false 会跳过后续组与路由处理，`after` 仍按已进入的组执行；路由 handler 异常仍先由 `set_exception_handler()` 收口，再执行路由与组 `after`。WebSocket 路由只继承前缀，不经过组中间件。`set_http_not_found_handler()`、`set_exception_handler()`、`set_post_routing_handler()` 只定义在根句柄 `router` 上，子句柄 `sub_router` 没有这些接口。

## 自定义中间件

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

router.set_http_handler<http::method::get>("/api/logged", handler, logging_aspect{});
```

`before`/`after` 支持同步（`bool`）与协程（`net::awaitable<bool>`）两种返回类型。

aspect 在注册时按值拥有：rvalue 被 move，lvalue 被拷贝。因此临时对象和普通 lvalue 都不会
产生悬垂。需要让多条路由共享同一个有状态、且不可拷贝的中间件实例（如
`session_middleware`）时，用 `std::ref(instance)` 显式借用；此时 `instance` 必须比
`router` 活得久，框架无法在编译期检查这一点。

## 中间件数据访问

在请求上存储数据的中间件（如 `jwt_auth_middleware`、`session_middleware`）都会暴露 `value_type`。使用通用模板 `middleware::fetch<>()` 读取：

```cpp
#include <httplib/server/middleware/data.hpp>

auto jwt  = middleware::fetch<middleware::jwt_auth_middleware>(req);   // jwt::decoded_jwt
auto sess = middleware::fetch<middleware::session_middleware>(req);   // shared_ptr<session>
```

通用辅助函数为 `middleware::fetch<MW>(req)`、`middleware::store<MW>(req, value)`、`middleware::has<MW>(req)`、`middleware::erase<MW>(req)`。它们封装了请求级原始存储：

```cpp
req.data().store(my_tag{42});                       // 按值类型作 key
auto v = req.data().fetch<my_tag>();           // std::optional<my_tag>
bool exists = req.data().has<my_tag>();            // 仅判断，不取值
req.data().erase<my_tag>();
```
