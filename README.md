# httplib

[English](README.en.md) | 简体中文

一个面向 C++23 的小巧、易嵌入的 HTTP/1.1 与 WebSocket 服务端 / 客户端库，构建于 [Boost.Beast](https://boost.org) 与 [Boost.Asio](https://boost.org) 之上。

版本：见 `httplib::version()`（`<httplib/version.hpp>`）。

## 特性

- **完整的 HTTP/1.1 支持** - GET、HEAD、POST、PUT、PATCH、DELETE、OPTIONS、CONNECT、TRACE
- **协程优先** - 所有 I/O 均为 `boost::asio::awaitable`；请求处理器可以是普通可调用对象，也可以是协程
- **异步客户端** - `async_*` 系列方法，外加连接池、惰性流式请求与断点下载
- **WebSocket** - 服务端与客户端，支持文本 / 二进制消息、ping/pong、断开回调
- **WebSocket 转发** - 反向代理实时 WebSocket 会话，支持拦截器
- **灵活路由** - 固定路径、`:named` 参数、`{param:regex}` 约束、`*` 通配符、成员函数处理器、多动词注册
- **多种 body 类型** - 字符串、JSON（Boost.JSON）、multipart 表单、URL 编码表单、文件 body、空 body
- **流式 body** - `set_lazy_http_handler` + `request::read_some_body()` / `read_string()` / `read_json()` 流式读请求；`stream_writer` 流式写响应
- **SSE（Server-Sent Events）** - 服务端 `create_sse_writer()` / 客户端 `create_sse_reader()`
- **NDJSON** - 服务端 `create_ndjson_writer()` / 客户端 `create_ndjson_reader()`
- **重定向** - `resp.set_redirect(url, status)`，客户端可自动跟随
- **压缩** - Brotli content-encoding（可选，`-DHTTPLIB_ENABLED_COMPRESS=ON`）
- **SSL/TLS** - 通过 OpenSSL 支持 HTTPS 与 WSS（可选，`-DHTTPLIB_ENABLED_SSL=ON`）
- **JWT** - HS256/HS384/HS512 签名、校验、builder API，错误以 `boost::system::result` 返回
- **内置中间件** - CORS、Basic Auth、Bearer Auth、JWT Auth、限流、Session（基于 Cookie）、数据库访问 / 查询日志
- **全局中间件** - `router::use()` 对所有路由生效；`set_post_routing_handler()` 在每个处理器之后运行
- **自定义中间件** - 每路由的 `before`/`after` aspect，支持同步（`bool`）或协程（`awaitable<bool>`）返回
- **反向代理** - 静态或动态上游、加权 / 最少连接负载均衡、Cookie/Referer 改写、`X-Forwarded-*` 头、请求/响应拦截器
- **客户端下载栈** - `downloader`（断点续传、进度）、`disk_cache`（按大小 / TTL 淘汰）
- **数据库** - 后端无关的 `session`，支持参数绑定、预编译语句、事务与连接池；核心模块始终编译，SQLite / MySQL / ODBC 后端按需启用（`HTTPLIB_ENABLED_DATABASE_*`）
- **URL 工具** - 解析、解析相对路径、百分号编码、Host/URL 拼装
- **日志** - 集成 spdlog，各组件日志器可配置

## 平台支持

| 平台 | 编译器 |
|----------|----------|
| Windows  | MSVC, MinGW |
| Linux    | GCC, Clang |
| macOS    | GCC, Clang |
| FreeBSD  | Clang |

## 依赖

| 库 | 是否必需 | 说明 |
|---------|----------|-------|
| Boost（asio, beast, json, url） | 必需 | HTTP/WebSocket、JSON、URL 解析 |
| spdlog | 必需 | 日志 |
| fmt | 必需 | 字符串格式化 |
| OpenSSL | 可选 | SSL/TLS（`HTTPLIB_ENABLED_SSL`） |
| Boost.Iostreams + Brotli | 可选 | 压缩（`HTTPLIB_ENABLED_COMPRESS`） |
| Boost.MySQL (1.85+), Boost.Charconv | 可选 | MySQL 后端（`HTTPLIB_ENABLED_DATABASE_MYSQL`） |
| SQLite3 | 可选 | SQLite 后端（`HTTPLIB_ENABLED_DATABASE_SQLITE`） |
| ODBC（unixODBC / `odbc32`） | 可选 | ODBC 后端（`HTTPLIB_ENABLED_DATABASE_ODBC`） |
| Catch2, jwt-cpp | 仅测试 | 测试套件 |

## 快速开始

```bash
mkdir build && cd build
cmake .. -DHTTPLIB_ENABLED_TESTS=ON
cmake --build .
```

构建产物位于 `bin/x64/[Debug|Release]/`（32 位为 `bin/x86/`）。

### 测试

```bash
ctest --test-dir build -C Debug          # 全部测试
ctest --test-dir build -C Debug -L http  # 按 label 过滤
```

可用 label：`core`、`http`、`client`、`proxy`、`jwt`、`db`。

### CMake 选项

| 选项 | 默认值 | 说明 |
|--------|---------|-------------|
| `HTTPLIB_ENABLED_SSL` | OFF | 启用 HTTPS/WSS（OpenSSL） |
| `HTTPLIB_ENABLED_COMPRESS` | OFF | 启用 Brotli 压缩 |
| `HTTPLIB_ENABLED_DATABASE_MYSQL` | OFF | 启用 MySQL 后端（Boost.MySQL 1.85+、Boost.Charconv） |
| `HTTPLIB_ENABLED_DATABASE_SQLITE` | OFF | 启用 SQLite 后端（SQLite3） |
| `HTTPLIB_ENABLED_DATABASE_ODBC` | OFF | 启用 ODBC 后端（unixODBC / `odbc32`） |
| `HTTPLIB_ENABLED_EXAMPLES` | ON（根项目） | 构建示例 |
| `HTTPLIB_ENABLED_TESTS` | ON（根项目） | 构建测试套件 |
| `HTTPLIB_SHARED_LIBRARY` | OFF | 构建为动态库 |
| `HTTPLIB_ENABLED_UNITY_BUILD` | OFF | 启用 unity/jumbo 构建（测试仍保持 TU 隔离） |

## 用法

### 服务端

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
    svr.run();        // 返回 future；也可用 async_run(ec)
    pool.join();
}
```

### 客户端

客户端是全异步的；每个请求返回 `net::awaitable<boost::system::result<client::response>>`。

```cpp
#include <httplib/client/client.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <spdlog/spdlog.h>

using namespace httplib;

net::awaitable<void> run(net::any_io_executor ex) {
    client::http_client client(ex, "127.0.0.1", 8080);   // 或 url::scheme::tls
    client.set_timeout(std::chrono::seconds(5));

    auto resp = co_await client.async_get("/api/hello");
    if (resp) {
        spdlog::info("{} {}", resp->result_int(), resp->as_string());
    }
}
```

### 基于 URL 的客户端

```cpp
client::http_client client(ex, "http://127.0.0.1:8080");
client::http_client secure(ex, "https://example.com");   // 由 scheme 推断 TLS
```

### 客户端连接池

```cpp
#include <httplib/client/client_pool.hpp>

client::http_client_pool pool(ex, { .max_size = 4 });   // 每个 host 4 条连接

net::co_spawn(ex, [&]() -> net::awaitable<void> {
    auto handle = co_await pool.async_acquire("127.0.0.1", 8080, url::scheme::plain);
    if (handle) {
        auto resp = co_await handle->async_get("/api/hello");
    }
    co_return;   // handle 析构时归还连接
}, net::detached);
```

`async_acquire` 也可直接接收完整 URL：`co_await pool.async_acquire("http://host:8080")`。

## 路由

```cpp
auto& router = svr.router();

// 固定路径
router.set_http_handler<method::get>("/api/hello", handler);

// 一次注册多个动词
router.set_http_handler<method::get, method::head>("/api/thing", handler);

// 命名参数（默认返回 string_view；其他类型用 path_param<int>("id")）
router.set_http_handler<method::get>(
    "/api/user/:id", [](server::request& req, server::response& resp) {
        auto id = req.path_param("id");
    });

// 正则约束
router.set_http_handler<method::get>("/api/item/{id:^\\d+$}", handler);

// 通配符
router.set_http_handler<method::get>(
    "/api/files/*", [](server::request& req, server::response& resp) {
        auto path = req.path_param("*");
    });

// 成员函数处理器
router.set_http_handler<method::get>("/api/member", &MyClass::handler, my_instance);

// CONNECT 与其它动词一样走普通路由
router.set_connect_handler("/tunnel", handler);

// 惰性处理器：请求体按需流式读取，不预先物化
router.set_lazy_http_handler<method::post>("/api/buffer", handler);

// 在每个路由处理器之后运行（例如注入全局响应头）
router.set_post_routing_handler([](server::request&, server::response& resp) {
    resp.set(httplib::field::server, "httplib");
});

// 自定义 404：未命中路由，或任何 handler 产出 404 时执行（405 等不触发）。
router.set_http_not_found_handler([](server::request& req, server::response& resp) {
    resp.set_string_content("Not found", "text/plain", httplib::status::not_found);
});

// 自定义异常响应：路由 handler 抛出的异常会进来。
// 未注册时框架记录日志并回 500；这里按异常类型映射状态码。
router.set_exception_handler([](server::request&, server::response& resp,
                                std::exception_ptr eptr) {
    try {
        std::rethrow_exception(eptr);
    } catch (const std::invalid_argument& e) {
        resp.set_string_content(e.what(), "text/plain", httplib::status::bad_request);
    }
});
```

路径匹配先按原始 `/` 分段，再逐段百分号解码：`/a%2Fb` 是一个路径段，
`path_param()` 得到 `a/b`，不会命中 `/a/b`。`req.path()` 返回原始编码路径；
`req.decoded_segments()` 返回保留段边界的解码结果（如 `["a/b"]`），适合路由、
鉴权或文件路径判断；`req.decoded_path()` 返回完整解码字符串（`%2F` 会变成 `/`，
仅适合展示/兼容，不要用于安全判断）。

分段是严格的：段内空格原样保留，连续 `/` 产生空段，因此 `/a`、`/a/`、`/a//b`
互不相等；根路径 `/` 只有一个空段。动态路由按「静态段 > 正则约束 > 命名参数 >
通配符」的顺序匹配，同一类内按注册顺序。通配符 `*` 至少消费一个段，并保留剩余
路径中的空段（`/files/*` 命中 `/files/`，不命中 `/files`）。

注意：公共 API 使用库自身的枚举 `httplib::method` 与 `httplib::status`（并非 `boost::beast::http`），头字段使用 `httplib::headers` / `httplib::field`，因此 Boost 类型不会泄漏到用户代码中。

## 响应类型

```cpp
// 纯文本
resp.set_string_content("Hello", "text/plain");

// JSON
resp.set_json_content({{"ok", true}, {"data", 42}});

// 空响应（204 No Content）
resp.set_empty_content(httplib::status::no_content);

// 错误（默认 HTML body）
resp.set_error_content(httplib::status::internal_server_error);

// 重定向（status 默认 moved_permanently）
resp.set_redirect("/new-location", httplib::status::moved_permanently);

// 文件发送（支持 Range / ETag / If-Modified-Since）
resp.set_file_content("/path/to/file.pdf", req.base());

// multipart 表单
resp.set_form_data_content({
    form_data::field{ .name = "name", .content_type = "text/plain", .content = "value" }
});
```

### Chunked 流式响应

```cpp
router.set_http_handler<method::get>(
    "/stream",
    [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto writer = resp.create_stream_writer();   // shared_ptr，弱持有 response
        httplib::headers headers;
        headers.set(httplib::field::content_type, "text/plain");
        co_await writer->write_header(httplib::status::ok, headers);
        for (int i = 0; i < 5; ++i) {
            co_await writer->write_body(net::buffer(std::format("chunk #{}\n", i)), i < 4);
        }
    });
```

### SSE（Server-Sent Events）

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

`create_sse_writer()` 返回 `unique_ptr<sse_writer>`。方法：`begin()`、`send_event(data, event, id, more)`、`send_retry(ms, more)`、`send_comment(msg, more)`。每个方法都有带 `error_code&` 的重载。

`stream_writer` / `sse_writer` / `ndjson_writer` 都只弱持有创建它们的 response：必须在 handler 协程内、response 存活期间用完。response 销毁后再写会返回 `net::error::operation_aborted`，不会悬垂。

### NDJSON（Newline Delimited JSON）

```cpp
router.set_http_handler<method::get>(
    "/api/ndjson", [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto w = resp.create_ndjson_writer();
        co_await w->begin();
        co_await w->write({{"seq", 1}, {"msg", "hello"}}, /*more=*/true);
        co_await w->write({{"seq", 2}, {"msg", "world"}}, /*more=*/false);
    });
```

## Body 类型

请求体被物化为类型安全的 variant，并通过类型化访问器暴露：

```cpp
std::string const& str = req.as_string();
boost::json::value const& json = req.as_json();
httplib::form_data const& fd = req.as_form_data();
httplib::query::params const& qp = req.as_form_urlencoded();
```

失败抛 `boost::system::system_error`，`error_code()` 为 `httplib::body_error::not_read` / `type_mismatch`。`Content-Type` 头在运行时选择对应的读取器；`req.type()` 返回 `httplib::body_type`（`none`、`empty`、`string`、`json`、`form_urlencoded`、`form_data`）。显式空 body 仍视为该类型的空值。

对于惰性处理器（body 尚未读取），需显式读取：

```cpp
auto body = co_await req.read_string();                    // 失败抛同样的 system_error
// read_json / read_form_data / read_form_urlencoded 同理
// 或流式读取已解压字节（边读边处理大 body）：
std::size_t m = co_await req.read_some_body(buffer, ec);
co_await req.read_body();                      // 按 content-type 物化
```

## WebSocket

### 服务端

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

`websocket_conn` 还提供 `ping()` / `async_ping()`、`close()` / `async_close(reason)`、`abort()`，以及用于握手请求的 `http_request()`。WebSocket 处理器不接受中间件 aspect；如需鉴权，可在 open 回调里读取 `conn->http_request()` 自行校验。

### 客户端

```cpp
#include <httplib/client/ws_client.hpp>

client::ws_client ws(ex, "127.0.0.1", 8080, url::scheme::plain);

ws.run(
    "/ws",
    [](boost::system::error_code ec) -> net::awaitable<void> { co_return; },
    [](websocket_message msg) -> net::awaitable<void> { co_return; },
    []() -> net::awaitable<void> { co_return; });

// 自定义握手头
httplib::headers hdrs;
hdrs.set(httplib::field::authorization, "Bearer my-token");
ws.run("/ws", open, msg, close, hdrs);
```

也可单独调用各操作：`async_connect(target, headers, timeout, ec)`、
`async_send(msg, ec)`、`async_read(msg, ec)`、`async_ping(msg, ec)`、
`async_pong(msg, ec)`、`async_close()`，以及返回 `std::future<error_code>` 的
非阻塞版本 `send` / `ping`；`close()` 返回 `std::future<void>`（best-effort）。
`set_verify_ssl()` / `set_ca_cert()` 在下次连接时生效。

`websocket_message` 拥有自身负载并携带帧类型
（`msg.is_text()` / `msg.is_binary()`，负载通过 `msg.data()` / `msg.view()` 获取）。

### 转发

```cpp
svr.set_ws_forward("/ws/proxy", "ws://upstream:8080/ws");
// 或使用动态 / 负载均衡上游（见"反向代理"），配合 ws_interceptor_factory
```

`location` 同样按路由模式匹配：上面的 `"/ws/proxy"` 只匹配精确路径，要转发其下
子路径请写 `"/ws/*"`。

## 内置中间件

中间件可按路由应用（以变参形式传入），也可全局应用（`router::use()`）。每个中间件提供 `bool before(...)`，以及可选的 `after(...)`（同步或协程）。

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
        .max_age(3600));            // 秒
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

// 按路由
router.set_http_handler<method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_issuer("my-app")
        .with_audience("api.example.com"));

// 自定义 scheme / 头名
router.set_http_handler<method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_scheme("ApiKey")
        .with_header_name("X-API-Key"));

// 在处理器中读取已校验的 JWT
router.set_http_handler<method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto jwt = middleware::fetch<middleware::jwt_auth_middleware>(req);
        auto sub = jwt.get_subject();
        bool has_exp = jwt.has_expires_at();
    },
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")});
```

#### JWT Builder 与 Verifier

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

### 限流

```cpp
#include <httplib/server/middleware/rate_limit.hpp>

router.set_http_handler<method::get>(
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

### Session（基于 Cookie）

```cpp
#include <httplib/server/middleware/session.hpp>

middleware::session_middleware sm;                 // 默认 cookie 名："session_id"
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

### 全局中间件

一次性对所有路由应用中间件：

```cpp
router.use(
    middleware::cors_middleware{}.allow_origin("https://example.com"),
    middleware::basic_auth_middleware{[](auto...) { return true; }});

router.set_http_handler<method::get>("/api/a", handler_a);
router.set_http_handler<method::get>("/api/b", handler_b);
```

执行顺序：`global_before -> route_before -> handler -> route_after -> global_after -> post_routing`。

`set_post_routing_handler()` 是最后一个全局钩子，对每个请求在 `global_after` 之后运行；未命中路由（404/405）也适用。`set_http_not_found_handler()` 在 `global_after` 之前运行，未命中路由或 handler 返回 404 都会触发。

### 自定义中间件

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

`before`/`after` 支持同步（`bool`）与协程（`net::awaitable<bool>`）两种返回类型。

aspect 在注册时按值拥有：rvalue 被 move，lvalue 被拷贝。因此临时对象和普通 lvalue 都不会
产生悬垂。需要让多条路由共享同一个有状态、且不可拷贝的中间件实例（如
`session_middleware`）时，用 `std::ref(instance)` 显式借用；此时 `instance` 必须比
`router` 活得久，框架无法在编译期检查这一点。

### 中间件数据访问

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

## 反向代理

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

## 服务端配置

```cpp
svr.set_read_timeout(std::chrono::seconds(10));
svr.set_write_timeout(std::chrono::seconds(10));
svr.set_header_limit(16 * 1024);        // 请求头最大字节数
svr.set_body_limit(100 * 1024 * 1024);  // 请求体最大字节数
svr.set_logger(my_spdlog_logger);

svr.set_form_data_config(httplib::form_data::param{
    .save_dir = "/tmp/uploads",
    .max_file_size = 10 * 1024 * 1024,   // 每个 part；0 = 不限
    .max_fields = 128,
    .remove_uploaded_files = true });    // 请求结束后删除临时 part

svr.set_compress_content_types([](std::string_view ct) {
    return ct.starts_with("text/") || ct.starts_with("application/json");
});
```

上传的 part 以 `<16 位十六进制>_<客户端文件名>` 落盘，因此并发请求不会互相覆盖；真实路径从 `field::file_path`（即 `form_data::field::file_path`）读取。当 `remove_uploaded_files` 为 true 时，服务器在响应发送后删除每个 part；若想保留文件，请在处理器内把它移走。

本地端点（例如 `listen(port=0)` 之后）可通过 `svr.local_endpoint()` 获取。

## SSL/TLS

```cpp
#ifdef HTTPLIB_ENABLED_SSL
server::http_server svr(ex);

// 从内存（PEM 内容）
svr.set_ssl(cert_pem, key_pem, "password");

// 从文件
svr.set_ssl_file("server.crt", "server.key", "password");

// 客户端
client::http_client client(ex, "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM 编码的 CA 内容
```

## 静态文件服务

```cpp
#include <httplib/server/mount_point_entry.hpp>

server::mount_point_entry mp("/static", "/var/www");
mp.set_enabled_directory(true);
mp.set_directory_format(server::mount_point_entry::dir_format_type::html);   // 或 json
mp.set_default_document_name({ "index.html" });
router.set_static_mount_point(std::move(mp));

// 或挂载目录并附带中间件
router.set_static_mount_point("/secure-storage", "/data",
    middleware::basic_auth_middleware{...});
```

目录存在但 URL 没有尾 `/` 时返回 301 补齐；若目录列表已关闭且目录下没有默认文档，则不重定向，直接返回 404（无尾斜杠的 URL 不指向可服务的文件，也不暴露目录存在性）。目录不存在不会重定向。带尾 `/` 时只按目录处理（默认文档或目录列表），列表关闭且无默认文档时返回 403；文件加尾 `/` 返回 404。段内 `%2F` 不会被解释成目录分隔符，而是返回 400。

## 线程模型

本库基于 Boost.Asio 协程。几条最容易踩的约束：

- **协程不等于串行**：两个 `co_spawn` 到同一 strand 的协程仍会在 `co_await` 点交错。跨
  `co_await` 的不变量必须用 mutex / atomic 保护，strand 只保证「不同时执行」。
- **socket 读写靠 strand 串行化，路径上不加锁**：每次操作前重新取 `stream_` 快照，并发
  `close()` 只会让在途操作以错误码返回。
- **同一 client 同时最多一个请求在途**（single-flight）。此约束无运行时防护，违反是未定义行为。
- **路由仅配置期可写**：`httplib::server::router` 内部没有锁，运行期注册路由是 UB。
- **标量配置运行期可改**：一律 `std::atomic`；指针型配置用 `std::atomic<std::shared_ptr<T>>` 快照。

完整说明（各组件 strand 拓扑、`sessions_` 归属、停机时序、必须空闲时调用的接口清单）见
[THREAD_MODEL.md](THREAD_MODEL.md)。

## 客户端功能

```cpp
// 异步请求快捷方法
auto r1 = co_await client.async_get("/api/data");
auto r2 = co_await client.async_post("/api/json", boost::json::value{{"ok", true}});
auto r3 = co_await client.async_put("/api/data", "text", "text/plain");
auto r4 = co_await client.async_del("/api/data/1");
auto r5 = co_await client.async_options("/api/data");

// 以对象形式构造请求（方法 + target + 头 + body）
client::request req{httplib::method::post, "/upload"};
req.set(httplib::field::content_type, "application/json");
req.set_body(boost::json::value{{"k", "v"}});
auto r6 = co_await client.async_send_request(req);

// 惰性请求：自行流式写请求体
auto lr = client.create_lazy_request();
co_await lr->write_header(httplib::method::post, "/stream", headers);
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
co_await client.async_download(httplib::method::get, "/files/large.bin", "local_copy.bin");

// 超时与重定向策略
client.set_timeout(std::chrono::seconds(5));
client.set_timeout_policy(client::http_client::timeout_policy::overall);   // 或 step / never
client.set_max_redirects(5);         // 0 = 不跟随重定向
client.set_download_rate_limit(1024 * 1024);
```

### Downloader

```cpp
#include <httplib/client/downloader.hpp>

client::downloader dl(ex, pool);   // pool 为 shared_ptr<client::http_client_pool>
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

### Proxy Client（原始隧道）

```cpp
#include <httplib/client/proxy_client.hpp>

client::proxy_client pc(ex, "proxy.internal", 3128);
boost::system::error_code ec;
co_await pc.async_connect("example.com:443", {}, ec);
```

## 数据库

数据库核心模块（`session`、连接池、绑定、结果解析）始终编译，无需开关。按需启用后端：

```bash
# 只启用 SQLite
cmake .. -DHTTPLIB_ENABLED_DATABASE_SQLITE=ON
# 其它后端选项：HTTPLIB_ENABLED_DATABASE_MYSQL / HTTPLIB_ENABLED_DATABASE_ODBC
```

后端名：`"sqlite"`、`"mysql"`、`"odbc"`。未启用的后端未注册，`connect()`/`make_pool()` 会返回 `unknown_backend` 错误码。

```cpp
#include <httplib/db/runtime/session.hpp>
#include <httplib/db/config.hpp>
#include <httplib/db/sql/bind.hpp>
#include <httplib/db/value/into.hpp>
#include <httplib/db/retry.hpp>
#include <httplib/db/runtime/pool.hpp>

namespace db = httplib::db;

// 用后端名 + 连接串建立连接
auto sess = co_await db::session::connect(ex, "sqlite", "db=:memory:");
// MySQL："host=127.0.0.1 port=3306 user=root password=... db=main"
// 配置结构：db::mysql_config / db::sqlite_config / db::odbc_config，均含 to_connection_string()

co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

// 命名参数绑定；NULL 用 nullptr / std::nullopt
// query() 每次 prepare/执行/close，不进入语句缓存；重复执行请用 sess.stmt(...)
co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                    db::bind("id", 1),
                    db::bind("name", std::string("alice")),
                    db::bind("n", 42));

// 读取行
auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
for (std::size_t i = 0; i < r.row_count(); ++i) {
    auto id   = r[i].as_int64("id");     // std::optional
    auto name = r[i].as_string("name");
}

// 直接提取到变量（vector = 全部行，optional = 第一行，标量 = 第一行）
std::vector<std::string> names;
co_await sess.query("SELECT name FROM t ORDER BY id", db::into(names));

// 整行读取到结构体：用 BOOST_DESCRIBE 描述公有数据成员后，成员名默认就是列名
// （单行 / 全部行 / 第一行 / 固定数组 / 显式映射 / JSON 列 / 继承 —— 完整用法见下节
//  「把结果行读成结构体（DTO）」）
// #include <boost/describe/class.hpp>
struct User {
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
BOOST_DESCRIBE_STRUCT(User, (), (id, name, score))

auto rows = co_await sess.query("SELECT id, name, score FROM users ORDER BY id");
User one = rows[0].to<User>();                  // 单行

std::vector<User> users;                        // 全部行（动态数组）
co_await sess.query("SELECT id, name, score FROM users", db::into(users));

// 预编译语句（只有 stmt()/execute() 复用 session 的 LRU 缓存；query() 不缓存）
// bind() 设默认参数；execute(...) 里的 bind 只对本次执行有效
auto stmt = sess.stmt("INSERT INTO t VALUES (:id, :name, :n)");
co_await stmt.bind("id", 2).bind("name", "bob").bind("n", 7).execute();
co_await stmt.execute(db::bind("id", 3)); // 本次覆盖 id，name/n 仍用默认

// 可组合的 SQL 片段：文本与参数一起传递，join() 拼列表
// #include <httplib/db/sql/fragment.hpp>（文本 + 绑定）；条件/表达式另含 <httplib/db/sql/expr.hpp>
using namespace httplib::db::literals;
auto cond = db::fragment { "id = :id" }.bind("id", 1);
auto tail = " AND name = :name"_sql;
tail.bind("name", "alice");
auto q = "SELECT * FROM t WHERE "_sql + db::sql::join(" AND ", { cond, tail });

// 条件只有 expr 一种类型：eq / in_ / is_null / like / and_ 都收、返回 db::sql::expr，
// 占位名在渲染期生成，可直接交给 where(expr) / having(expr)
auto c1 = db::sql::eq(std::string("NG"), db::identifier_parts{"state"});
auto c2 = db::sql::eq(std::string("OK"), db::identifier_parts{"state"});

// and_/or_：跳过空条件，多个条件加一层括号并用 AND / OR 连接
auto where = db::sql::and_({ c1, c2 }); // ({col} = :v AND {col} = :v)
auto same = c1 && c2;                   // 等价写法；也支持 c1 || c2、c1 && (c2 || c3)
// 注意：&& / || 是重载运算符，不短路，两侧都会求值

// in_：空集合生成 '1 = 0'，普通集合生成 '{col} IN (:v, :v, ...)'
auto in = db::sql::in_(std::vector<int64_t> { 1, 2, 3 }, db::identifier_parts{"id"});
auto in2 = db::sql::in_(std::vector<int64_t> { 4 }, db::identifier_parts{"t", "id"});

// values_clause：批量 INSERT 的 VALUES 片段，行是 std::tuple，空集合返回空片段
// 每列用一个 identifier_parts 表示标识符段列表，列数必须与 tuple 大小一致
std::vector<std::tuple<int64_t, std::string>> rows { { 1, "a" }, { 2, "b" } };
auto values = db::sql::values_clause(
    rows, db::identifier_parts{"id"}, db::identifier_parts{"name"});
auto ins = "INSERT INTO t"_sql + values;

// 语句组装器（SELECT / INSERT / UPDATE / DELETE）：build() 返回 statement，交给 session 执行
// #include <httplib/db/sql/builder.hpp>
// 可选：<httplib/db/sql/expr.hpp>（col/val/算术/CASE/标量子查询/函数/聚合）
// builder 保留结构化子句，方言由执行后端决定
// 表/列/别名走 {name} 占位按方言引用，值走 :name；分页在 sess.query 时按后端方言渲染
// 收 identifier_parts 的参数都能直接传点分字符串；另有几处简写：
//   select().columns("id", "name").from("t")      // 批量列
//   select().column(db::sql::star()).from("t")    // SELECT *
//   update("t").set("n", 1)                       // 自动 val
//   insert_into("t").values(rows, "id", "name")   // VALUES 的列名
std::optional<std::string> filter_name;
std::optional<int64_t> filter_min_id;
auto sel = db::sql::select()
               .column(db::identifier_parts{"id"})
               .column(db::identifier_parts{"name"})
               .from(db::identifier_parts{"t"})
               // 条件成立才追加；lambda 重载在条件为假时不会求值（可安全解引用 optional）
               .where_if(filter_name.has_value(),
                         [&] { return db::sql::eq(*filter_name, db::identifier_parts{"name"}); })
               .where_if(filter_min_id.has_value(),
                         [&] { return db::sql::cmp(db::sql::cmp_op::ge, *filter_min_id,
                                                   db::identifier_parts{"id"}); })
               .order_by(db::identifier_parts{"id"}, true)
               .limit(20)
               .offset(0)
               .build();
co_await sess.query(std::move(sel));   // 分页语法由会话后端在执行时渲染

// 聚合列用 expr；JOIN / GROUP BY / HAVING 也挂在 select_builder 上
auto agg = db::sql::select()
               .column(db::identifier_parts{"state"})
               .column(db::sql::count(), "n")
               .from(db::identifier_parts{"t"})
               .group_by(db::identifier_parts{"state"})
               .having(db::sql::cmp(db::sql::cmp_op::gt, db::sql::count(), db::sql::val(1)))
               .build();

// 结构化表达式：算术 / CASE / 标量子查询；执行时由同一方言递归渲染
auto total = db::sql::add(db::sql::col(db::identifier_parts{"qty"}),
                          db::sql::mul(db::sql::col(db::identifier_parts{"price"}),
                                       db::sql::val(2)));
auto size = db::sql::case_when(
    { { db::sql::cmp(db::sql::cmp_op::gt, db::sql::col(db::identifier_parts{"qty"}),
                     db::sql::val(10)),
        db::sql::val(std::string("big")) } },
    db::sql::val(std::string("small")));
auto n = db::sql::subquery(db::sql::select().column(db::sql::count())
                               .from(db::identifier_parts{"t"}).build());
auto expr_sel = db::sql::select()
                    .column(total, "total")
                    .column(size, "size")
                    .column(n, "n")
                    .from(db::identifier_parts{"items"})
                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"id"}),
                                       db::sql::add(db::sql::val(1), db::sql::val(2))))
                    .build();

// 集合运算：union_ / union_all / intersect / except_ ...；整体可再排序 / 分页
auto all_ids = db::sql::compound(db::sql::select().column(db::identifier_parts{"id"})
                                     .from(db::identifier_parts{"t1"}).build())
                   .union_all(db::sql::select().column(db::identifier_parts{"id"})
                                  .from(db::identifier_parts{"t2"}).build())
                   .order_by(db::identifier_parts{"id"})
                   .build();

// session::render(statement)：只渲染不执行，便于日志 / EXPLAIN / 断言
auto sql_text = sess.render(all_ids);

// UPDATE / DELETE 复用同一 where_if，也支持 where_exists / where_in 与 order_by / limit
// （排序 / 限制属方言能力：MySQL 单表 DML 支持，标准 SQL / SQLite / SQL Server 执行时抛错）
// INSERT 接 values_clause，on_conflict_update 交给执行后端生成 upsert
auto del = db::sql::delete_from(db::identifier_parts{"t"})
               .where_if(true, db::sql::eq(1, db::identifier_parts{"id"}))
               .build();

// upsert：MySQL 生成 ON DUPLICATE KEY UPDATE，SQLite 生成 ON CONFLICT (target) DO UPDATE；SQL Server 需自行 MERGE
// 显式冲突键可选：on_conflict_update(target, update)；只有 update 时交给后端隐含（MySQL 主键 / SQLite 任意唯一约束）
auto upsert = db::sql::insert_into(db::identifier_parts{"t"})
                  .values(values)
                  .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                  .build();
co_await sess.query(std::move(upsert));

// DO NOTHING：SQLite 生成 ON CONFLICT DO NOTHING；MySQL 用 INSERT IGNORE 模拟
auto skip = db::sql::insert_into(db::identifier_parts{"t"})
                .values(values)
                .on_conflict_do_nothing({ db::identifier_parts{"id"} })
                .build();

// 结构化 VALUES（列清单 + 行值）与 RETURNING：方言可据此重排 VALUES / 生成 OUTPUT
// SQLite 支持 RETURNING；MySQL 不支持（执行时抛错）；SQL Server 需 OUTPUT（暂未实现）
auto returning = db::sql::insert_into(db::identifier_parts{"t"})
                     .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                     .returning({ db::identifier_parts{"id"} })
                     .build();

// 子查询条件与行锁：子查询在执行时由同一方言递归编译
auto sub = db::sql::select()
               .column(db::identifier_parts{"id"})
               .from(db::identifier_parts{"u"})
               .build();
auto exists = db::sql::select()
                  .column(db::identifier_parts{"id"})
                  .from(db::identifier_parts{"t"})
                  .where_exists(sub)                                    // 还有 where_not_exists / where_in / where_not_in
                  .for_update(false, true)                              // FOR UPDATE SKIP LOCKED；SQLite 不支持
                  .build();

// 派生表：from(statement, alias) / join(type, statement, alias, on)，子查询同样递归编译
auto counts = db::sql::select()
                  .column(db::identifier_parts{"user_id"})
                  .column(db::sql::count(), "n")
                  .from(db::identifier_parts{"orders"})
                  .group_by(db::identifier_parts{"user_id"})
                  .build();
auto derived = db::sql::select()
                   .column(db::identifier_parts{"u", "id"})
                   .column(db::identifier_parts{"r", "n"})
                   .from(db::identifier_parts{"users"}, "u")
                   .join(db::join_type::left, counts, "r",
                         db::sql::eq(db::sql::col(db::identifier_parts{"u", "id"}),
                                     db::sql::col(db::identifier_parts{"r", "user_id"})))
                   .build();

// WITH [RECURSIVE]：cte(name[, columns], query) 交给四个 builder 的 with()/with_recursive()
auto cte = db::sql::cte("recent", sub);
auto with = db::sql::select()
                .column(db::identifier_parts{"id"})
                .from(db::identifier_parts{"recent"})
                .with(cte)
                .build();

// INSERT ... SELECT：列清单与 from_select 共用一份 columns
auto archive = db::sql::insert_into(db::identifier_parts{"archive"})
                   .columns({ db::identifier_parts{"id"} })
                   .from_select(std::move(sub))
                   .build();

// 多表 DML：标准形态 `UPDATE ... FROM` / `DELETE ... USING`；MySQL 的 UPDATE 用逗号列表，
// 多表 DELETE 在 MySQL / SQLite / SQL Server 上编译时报错（各自语法不同，暂不支持）
auto multi_upd = db::sql::update(db::identifier_parts{"t"})
                     .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                     .from(db::identifier_parts{"u"}, "u")
                     .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                        db::sql::col(db::identifier_parts{"u", "id"})))
                     .build();
auto multi_del = db::sql::delete_from(db::identifier_parts{"t"})
                     .using_(db::identifier_parts{"u"}, "u")
                     .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                        db::sql::col(db::identifier_parts{"u", "id"})))
                     .build();

// upsert 的 SET 是结构化赋值，可引用“本次插入值”并参与运算：
// incoming(col) 由方言渲染成 excluded.col / new.col，列清单写法只是它的便捷形式
auto counter = db::sql::insert_into(db::identifier_parts{"t"})
                   .values(values)
                   .on_conflict_set({ db::sql::assign(
                       db::identifier_parts{"n"},
                       db::sql::add(db::sql::incoming(db::identifier_parts{"n"}), db::sql::val(1))) })
                   .build();

// DML 目标表可带别名。UPDATE 别名在 MySQL / SQLite 合法；SQL Server 的 UPDATE 与三者的
// DELETE 别名需要 `... FROM t AS x` 形态，编译时报错（不会发出非法 SQL）
auto aliased = db::sql::update(db::identifier_parts{"t"}, "x")
                   .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                   .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}), db::sql::val(7)))
                   .build();

// 表达式版 IN / BETWEEN：收表达式而非仅值，可放函数、列或子表达式；空 IN 退化成恒假 / 恒真
auto ranged = db::sql::select()
                  .column(db::identifier_parts{"id"})
                  .from(db::identifier_parts{"t"})
                  .where(db::sql::in_(db::sql::func("LOWER", { db::sql::col(db::identifier_parts{"name"}) }),
                                      { db::sql::val("a"), db::sql::val("b") }))
                  .where(db::sql::between(db::sql::col(db::identifier_parts{"n"}),
                                          db::sql::val(1), db::sql::val(9)))   // 还有 not_in / not_between
                  .build();

// 注意：同一条 statement / cte / fragment 实例在一次编译中只能出现一次（标识符占位名须唯一）。
// 上面 sub 分别用于三条独立语句，没问题；若要在同一查询里多处嵌入同一段子查询，
// 请分别 build() 出多份（拷贝 statement 不会换名，仍会撞）。

// 执行前按后端词法规则解析占位符：缺参数会抛错，多余的命名参数忽略（不访问数据库）
co_await sess.query(q);                         // 文本与绑定值一起生效

auto s2 = sess.stmt(std::move(q));              // 右值重载接管片段，避免拷贝
co_await s2.execute();

// 表名/列名用 {name} 占位：bind_ident(parts) / bind_ident(name, parts) 登记，由后端按方言引用后内联（不进入参数）
// 值占位符 :name 与标识符占位符 {name} 词法隔离，可同时使用；标识符同样区分命名/位置两种形式
// 标识符段在登记时校验：只含字母/数字/下划线且首字符非数字；非法输入抛 db::error::invalid_identifier
// bind_ident 只接 identifier_parts；段列表直接写 db::identifier_parts{"a", "b"}
co_await sess.query("SELECT {col} FROM {tbl} WHERE id = :id",
                    db::bind_ident("col", db::identifier_parts{"name"}),
                    db::bind_ident("tbl", db::identifier_parts{"t"}),
                    db::bind("id", 1));
// 事务
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (3, 'carol', 9)");
});

// 重试是调用点的显式选择（默认不重试）：单条语句把 retry_policy 放进变参
co_await sess.query("UPDATE t SET n = :n WHERE id = :id",
                    db::bind("n", 10), db::bind("id", 3),
                    db::retry_deadlock());

// 事务级重试：失败后回滚并整段重跑回调（回调必须可重复执行）
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (4, 'dave', 1)");
}, db::retry_deadlock());

// 连接池（借出 session；句柄析构时归还）
db::pool_params p;
p.min_connections = 2;
p.max_connections = 8;
auto pool = std::make_shared<db::connection_pool>(
    db::make_pool(ex, "sqlite", "db=app.db", p));
auto handle = co_await pool->async_acquire();
co_await handle->query("SELECT 1");
```

`sess.set_query_logger(cb)` 会为每条语句收到一个 `db::query_log_entry`（SQL、耗时、影响行数等），可用于慢查询统计与审计。

**重试默认关闭，且只在调用点声明**：`db::retry_deadlock()` 只重试死锁 / 序列化失败（MySQL 1213、SQL Server 1205、SQLSTATE 40001、SQLite BUSY），`db::retry_transient()` 额外重试连接断开（at-least-once，语句可能被重复执行），`retry_policy` 可配 `max_attempts` / 退避 / 总耗时预算 / `observer`。事务内不要给单条语句加重试（会抛 `error::invalid_retry_scope`），要重跑请用 `with_transaction(f, db::retry_deadlock())`；多语句文本 SQL 永不重跑，COMMIT 阶段断连会抛 `error::outcome_unknown` 且不自动重试。

错误以 `db::db_exception` 抛出，其中携带 `boost::system::error_code`；死锁、锁等待超时、连接断开、提交结果未知分别归一化为 `db::error::deadlock` / `lock_timeout` / `connection_lost` / `outcome_unknown`。

### 把结果行读成结构体（DTO）

用 `HTTPLIB_DTO` 一行完成「描述公有数据成员 + 登记类型」后，**成员名默认就是列名**，无需手写 `db::map_columns(...)`。整块 DTO 映射只有 2 个宏：

| 宏 | 作用 | 写在哪 |
| --- | --- | --- |
| `HTTPLIB_DTO(类型, 基类列表, 成员列表)` | 描述 + 登记（数据库与 JSON 共用） | 类型所在命名空间 |
| `HTTPLIB_DTO_ALIAS(类型, 成员, "名字")` | 别名（可选；数据库列名与 JSON 字段名共用同一个名字） | 类型所在命名空间（与 `HTTPLIB_DTO` 同一位置） |

```cpp
#include <httplib/db.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;   // 可为 NULL 的列用 optional
};
// 等价于 BOOST_DESCRIBE_STRUCT(user, (), (id, name, score)) + 登记；
// 漏写登记时 row::to / db::into 编译期报错
HTTPLIB_DTO(user, (), (id, name, score))
```

成员类型必须是 `row::get` 支持的标量 / 文本 / 时间 / `boost::json::value`；成员本身不能是另一个结构体（JSON 列怎么解释见下文，由调用方用 Boost.JSON 自行处理）。

#### 单行：`row::to`

```cpp
db::result res = co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 1));

user u = res[0].to<user>();                     // 成员名 = 列名

// 列名与成员名不一致时显式映射
user u2 = res[0].to<user>(db::map_columns(
    db::map_column<&user::id>("user_id"),
    db::map_column<&user::name>("nick"),
    db::map_column<&user::score>("points")));
```

#### 批量：`db::into`

| 目标变量 | 写法 | 读取内容 |
| --- | --- | --- |
| `std::vector<T>` | `db::into(v)` | 全部行（先 `clear` 再填） |
| `std::optional<T>` | `db::into(v)` | 第一行 |
| `T`（裸对象） | `db::into(v)` | 第一行 |
| `std::array<T, N>` | `db::into(v)` | 最多 N 行 |
| `T[N]`（C 数组） | `db::into(v)` | 最多 N 行 |

```cpp
std::vector<user> users;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(users));

std::optional<user> one;
co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 2), db::into(one));

user bare;
co_await sess.query("SELECT id, name, score FROM users LIMIT 1", db::into(bare));

std::array<user, 100> page;                     // 分页取固定条数
co_await sess.query("SELECT id, name, score FROM users LIMIT 100", db::into(page));

user top3[3];                                   // C 数组同样可用
co_await sess.query("SELECT id, name, score FROM users LIMIT 3", db::into(top3));

// 多个提取器共用一次遍历
std::optional<user> first;
std::vector<user> all;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(first), db::into(all));
```

显式映射整批读取：

```cpp
std::vector<user> users;
co_await sess.query("SELECT user_id, nick, points FROM users",
                    db::into(users, db::map_columns(db::map_column<&user::id>("user_id"),
                                                    db::map_column<&user::name>("nick"),
                                                    db::map_column<&user::score>("points"))));
```

#### 单列读取

列寻址有三种写法，只用于单列提取器（DTO 整行版本不接受列名 / 下标参数）：

```cpp
std::vector<int64_t> ids;
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, "id")); // 列名
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, 0));    // 列下标
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids));       // 按声明顺序取第 0 列

std::optional<std::string> name;
co_await sess.query("SELECT name FROM users WHERE id = 1", db::into(name, "name"));
```

#### JSON 列：交给 Boost.JSON

数据库层只把列当值读出，不解释 JSON 内容。需要结构体时自己转：

```cpp
// 读：列 -> boost::json::value -> 结构体（同一套 BOOST_DESCRIBE）
auto jv = res[0].get<boost::json::value>("data"); // std::optional；NULL -> nullopt
if (jv)
{
    user u = boost::json::value_to<user>(*jv);    // 或用 try_value_to 拿 result，不抛异常
}

// 批量：逐行对同一列 value_to
for (std::size_t i = 0; i < res.row_count(); ++i)
{
    if (auto v = res[i].get<boost::json::value>("data"))
    {
        auto u = boost::json::value_to<user>(*v);
    }
}

// 写：db::bind(boost::json::value_from(u))
co_await sess.query("INSERT INTO t(data) VALUES (:d)", db::bind("d", boost::json::value_from(u)));
```

`row::as_json(size_t)` / `as_json(name)` 与 `get<boost::json::value>` 等价。需要字段名别名时改用 `httplib::json::value_from` / `value_to<T>`（见「JSON 工具」）。

#### 继承成员

基类也用 `HTTPLIB_DTO` 描述（并在派生里列出基类），基类公有成员自动纳入映射：

```cpp
struct base { int64_t id = 0; std::string name; };
HTTPLIB_DTO(base, (), (id, name))

struct derived : base { double score = 0.0; };
HTTPLIB_DTO(derived, (base), (score))

auto d = res[0].to<derived>();   // id / name / score 全部自动映射
```

#### 字段别名（`HTTPLIB_DTO_ALIAS`）

如果数据库列名与成员名不一致，除了在每个调用点写 `db::map_columns(...)`，还可以用 `HTTPLIB_DTO_ALIAS` **给成员绑定一次别名**，之后 `row::to<T>()` / `db::into(...)` 都自动使用它。同一个名字也用作 JSON 字段名（没有第二套别名）：

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
// 描述 + 登记一行；漏写登记即编译错误
HTTPLIB_DTO(user, (), (id, name, score))

// 数据库列名与 JSON 字段名共用；与 HTTPLIB_DTO 同一位置（这里是全局类型，所以写在全局）
HTTPLIB_DTO_ALIAS(user, id, "user_id")
HTTPLIB_DTO_ALIAS(user, name, "nick")

user u = res[0].to<user>();                     // id 读 user_id，name 读 nick
std::vector<user> v;
co_await sess.query("SELECT user_id, nick, score FROM users", db::into(v));
```

规则与边界：

- `HTTPLIB_DTO(类型, 基类列表, 成员列表)` 展开为 `BOOST_DESCRIBE_STRUCT` + 登记，**必须写在该类型所在的命名空间里**（全局类型就写在全局作用域）。类里只能用 `BOOST_DESCRIBE_CLASS` 描述时，改用 `HTTPLIB_DTO_REGISTER(类型)` 单独登记。数据库与 JSON **共用这一份登记**。
- `HTTPLIB_DTO_ALIAS(类型, 成员, "名字")` 展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载（靠 ADL 与成员指针绑定），**和 `HTTPLIB_DTO` 一样写在类型所在命名空间、紧跟类型定义**。写在别的作用域（例如全局作用域）对 ADL 不可见，宏里的 `static_assert` 会直接拦下，不会静默回退成员名。名字须为字符串字面量，未绑定的成员继续用成员名。
- 别名同时用于数据库列名与 JSON 字段名，**不能再各叫各的**。某个查询需要不同的数据库列名时，用显式 `db::map_columns(...)` 覆盖那一次。
- 登记必须出现在**所有会用到 `row::to<T>()` / `db::into(...)` / `value_from` / `value_to` 的翻译单元都可见的头文件**里（通常就是类型声明处）。漏写时**编译期 `static_assert` 报错**，不会静默回退成员名——这条 ODR 保护把「别名只在部分 TU 可见」从静默未定义行为变成编译错误。显式 `db::map_columns(...)` 不按成员名推导，**不需要**登记。
- 列名优先级：显式 `db::map_columns(...)` > `HTTPLIB_DTO_ALIAS` > 成员名。
- 别名不能与同层其它成员名或别名重名（两个成员会解析到同一列/同一键），否则**编译期报错，诊断里会带出冲突的成员**；同一成员写两次别名是重复定义。
- 别名以「声明该成员的类 + 成员指针」为键：基类的别名自动作用于派生类型；派生类型**不能**给继承来的成员换别名（同一个键，再写一次是重复定义）。

#### 语义与边界

| 情况 | 行为 |
| --- | --- |
| 成员是 `std::optional<U>`，列为 NULL | → `nullopt` |
| 成员是普通 `U`，列为 NULL | 保留 `T{}` 的默认值，不覆盖 |
| 成员名在结果集里找不到 | `db_exception`，`error::column_not_found`（空结果也会报，列号在 resolve 阶段解析） |
| 数组容量不够（行数 > N） | `db_exception`，`error::too_many_rows`（不静默截断），前 N 行已写入 |
| 数组行数 < N | 剩余元素保持原值 |
| 空结果 + `vector<T>` | 先 `clear()`，得到空 vector |
| 空结果 + `optional<T>` / 裸 `T` / 数组 | 保持调用前的值（不置 `nullopt`） |
| 单列 `vector<T>` / 裸 `T` 遇到 NULL | 抛 `error::null_value` |
| 单列 `optional<T>` 遇到 NULL | → `nullopt` |
| DTO 成员类型不受支持 | 编译期 `static_assert`，不是运行期错误 |

完整可运行版本见 `examples/db_dto_demo`（需 `-DHTTPLIB_ENABLED_EXAMPLES=ON` 与 `-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON`）。

## JSON 工具

JSON 字段名自定义是**独立模块**（`#include <httplib/json.hpp>`，命名空间 `httplib::json`），不依赖数据库。类型用共用的 `HTTPLIB_DTO` 描述并登记，再用共用的 `HTTPLIB_DTO_ALIAS` 给成员绑定名字，`value_from` / `value_to` 在读写时使用别名；其余转换仍委托 Boost.JSON（函数名与 Boost.JSON 的 `value_from` / `value_to` 同序，便于互相替换）：

```cpp
#include <httplib/json.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
};
// 等价于 BOOST_DESCRIBE_STRUCT(user, (), (id, name)) + 登记；漏写登记即编译错误
HTTPLIB_DTO(user, (), (id, name))

// 字段别名：与 HTTPLIB_DTO 同一位置（全局类型就写在全局）；数据库列名也用这个名字
HTTPLIB_DTO_ALIAS(user, id, "user_id")
HTTPLIB_DTO_ALIAS(user, name, "user_name")

auto jv = httplib::json::value_from(u);          // {"user_id":...,"user_name":...}
user u2 = httplib::json::value_to<user>(jv);     // 按别名读回
```

规则与边界：

- 只作用于 `httplib::json::value_from` / `value_to`；直接调用 `boost::json::value_from` / `value_to` 仍按成员名。
- 没有绑定的成员回退成员名，可只给少数成员起别名；只作用于公有数据成员。
- 顶层 T 可以是 described 类型本身，也可以是叶子为 described 类型的 `std::optional`、序列容器、字符串键 map 或 `pair` / `tuple`（如 `value_from(users)` 直接序列化 `vector<user>`）。
- `HTTPLIB_DTO(类型, 基类列表, 成员列表)` 展开为 `BOOST_DESCRIBE_STRUCT` + 登记，**必须写在该类型所在的命名空间里**（全局类型就写在全局作用域）；类里只能用 `BOOST_DESCRIBE_CLASS` 时，改用 `HTTPLIB_DTO_REGISTER(类型)` 单独登记。这份登记与数据库整行映射**共用**。
- `HTTPLIB_DTO_ALIAS` 展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载，**和 `HTTPLIB_DTO` 一样写在类型所在命名空间**；写错位置由宏里的 `static_assert` 拦下（不会静默回退成员名）。名字必须是字符串字面量。同一个名字既作数据库列名也作 JSON 字段名。
- 每个参与映射的类型（含嵌套在内层的 DTO 类型）都要先**登记**，且登记与别名都要放在**对所有会用到 `value_from` / `value_to` 的翻译单元都可见的头文件**里（通常就是类型声明处）。漏写时**编译期 `static_assert` 报错**，不会静默回退成员名——这条 ODR 保护把「别名只在部分 TU 可见」从静默未定义行为变成编译错误；只写 `HTTPLIB_DTO_ALIAS` 而忘了登记同样是编译错误。整棵类型树都没有别名时适配器走透传，但登记检查**不会**因此被跳过。
- 继承来的公有成员同样生效（基类需 `BOOST_DESCRIBE` 并在派生里列出）。基类的别名自动作用于派生类型；派生类型**不能**给继承来的成员换别名（别名以「声明该成员的类 + 成员指针」为键，再写一次是重复定义）。
- **别名递归生效**，递归范围与 Boost.JSON 的转换模型一致：嵌套的 described 结构体、`std::optional`、序列容器（`is_sequence_like`，如 `vector` / `array` / `deque` / `list` / `set` / 自定义容器）、字符串键 map（`is_map_like`，如 `map` / `unordered_map`）、tuple-like（`pair` / `tuple`）；可任意嵌套组合，`optional` 为空（`null`）时不再向内递归，map 的**键是数据**不参与改名。
- 别名不会深入 `std::variant`（JSON 不携带分支类型）与自定义 `tag_invoke` 转换（键可能不是成员名）；这两类成员按 Boost.JSON 原有行为处理。
- 别名只能逐类型绑定，**模板类型逐实例化写出**（`HTTPLIB_DTO_ALIAS(box<int>, value, "v")`）。
- 别名不能与同层其它成员名（或其它成员别名）重名，否则**编译期报错，并在诊断里带出冲突的成员**（如 `dto_alias_conflicts_with_another_field<&app::user::id>`），不会静默覆盖数据；按键顺序也不保证与成员声明顺序一致。
- `value_to` 的输入形态跟随 T（对象 / 数组 / `null`）；同时接受别名与成员名，**别名优先**；缺失字段等行为与 Boost.JSON 一致。
- 别名改写需要可写副本：`value_to(value const&)` 对**含别名的类型**会深拷贝整棵 JSON 树（整树无别名时直接透传，不复制）。若 `value` 已归你所有，用 `value_to<T>(std::move(jv))` 就地改写，省掉这次拷贝（1 MB 级 payload 实测从约 3.8 倍降到约 1.7 倍 `boost::json::value_to` 耗时）。

## 查询参数

`httplib::query::params` 是 URL 查询串与 `application/x-www-form-urlencoded` 表单体的共用类型（`req.query_params()` / `req.as_form_urlencoded()`），自带按类型取值与编码：

```cpp
auto page  = qp.at<int64_t>("page", 1);    // 缺 key 用默认值；值不合法仍抛异常
auto size  = qp.try_at<int64_t>("size");   // 不抛：缺 key 报 not_found，值不合法报 invalid_value
auto tags  = qp.all("tag");                // 同名多值；任一值不合法抛异常
auto checked = qp.try_all<int64_t>("id");  // 同名多值的不抛版本：缺 key 得空列表
bool has_page = qp.has("page");
std::string body = qp.encoded();           // a=1&b=2（form-urlencoded 编码，空格为 +）
```

整组参数可以一次读成结构体，复用数据库 / JSON 那套 `HTTPLIB_DTO` + `HTTPLIB_DTO_ALIAS`（别名同时是数据库列名、JSON 字段名与 query key）：

```cpp
#include <httplib/query.hpp>

struct page_query
{
    int64_t index = 0;
    std::optional<int64_t> size;
    std::vector<std::string> tags;
};
HTTPLIB_DTO(page_query, (), (index, size, tags))
HTTPLIB_DTO_ALIAS(page_query, index, "page")                     // 读 ?page=2 而不是 ?index=2

auto q = httplib::query::from<page_query>(req.query_params());   // ?page=2&size=20&tags=a&tags=b
httplib::query::params p = httplib::query::to(q);                // 反向：客户端拼查询串
```

语义与边界：

| 情况 | 行为 |
| --- | --- |
| 缺 key | 不是错误：`std::optional` 成员 → `nullopt`，其它成员保留结构体默认值 |
| 多出来的 key | 忽略（不做「未知参数」检查） |
| 同名多值 + 成员是 `std::vector<T>` | 收全部值，保持出现顺序；缺 key → 空列表 |
| 同名多值 + 成员是标量 | 取第一个（与 `at` 一致） |
| 值无法转换 | `try_from` 返回 `error::invalid_value`；`from` 抛 `boost::system::system_error`（与 `at` 一致） |
| 成员形状不受支持 | 编译期 `static_assert`，不是运行期错误 |
| 未用 `HTTPLIB_DTO` 登记 | 编译期 `static_assert`（同一条 ODR 保护，防止别名只在部分 TU 可见） |

- 成员形状只有三种：标量（整数 / 浮点 / `bool` / `std::string`）、`std::optional<标量>`、`std::vector<标量>`。**不支持嵌套 described 结构体**（query 是扁平键值表，没有 `a.b` 这种语法），也**不支持 `std::string_view` 成员**（视图指向 `params` 内部存储，DTO 活得比请求长就是悬垂）。
- 反向写入 `query::to(obj)`：`optional` 为空与 `vector` 为空时**不写键**，`bool` 写成 `true` / `false`，整数与浮点交给 `std::to_string`；不做百分号编码（由 `encoded()` 负责）。
- 只读公开数据成员（`BOOST_DESCRIBE` 的范围）；继承来的成员同样适用，基类别名照常作用于派生类型（别名规则见上一节）。
- 键名大小写敏感、不做 `kebab-case` 归一化：`?Page=1` 与 `?page=1` 是两个键。要换名字就绑别名（同一个名字也会成为数据库列名与 JSON 字段名）。
- 表单体是同一个类型，所以同一套映射直接可用：`auto form = co_await req.read_form_urlencoded(); auto q = httplib::query::from<page_query>(form);`
- `#include <httplib/query.hpp>` 一次拿全 `params` 与 `httplib::query`；只做 DTO 映射可以只包含 `httplib/query/conversion.hpp`（会拉进 Boost.Describe），只用 `params` 则包含 `httplib/query/params.hpp`。

## URL 工具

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
auto encoded  = url::url_encode("a b/c");        // "a%20b%2Fc"（RFC 3986）
auto decoded  = url::url_decode("a%20b%2Fc");    // "a b/c"，'+' 保持原样
auto form_enc = url::form_urlencode("a b/c");    // "a+b%2Fc"（form-urlencoded）
auto form_dec = url::form_urldecode("a+b%2Fc");  // "a b/c"，'+' 还原为空格
```

## 示例

当 `HTTPLIB_ENABLED_EXAMPLES=ON`（根项目默认开启）时，所有示例都会被构建：

- `examples/demo` - 服务端 + 客户端 + WebSocket 演示，覆盖路由、中间件、流式、SSE/NDJSON 与连接池
- `examples/db_dto_demo` - 把结果行读成结构体（整行 / `vector` / `optional` / 固定数组）
- `examples/download_demo` - downloader 演示
- `examples/stress_test` - 类 wrk 压测工具（`--url`、`-c`、`-d`、`-X`、`--body`）

## 许可

本项目采用 Boost Software License, Version 1.0 发布，详见 `LICENSE`。
