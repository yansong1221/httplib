# httplib

[English](README.en.md) | 简体中文

一个面向 C++23 的小巧、易嵌入的 HTTP/1.1、可选 HTTP/2（服务端与客户端）与 WebSocket 服务端 / 客户端库，构建于 [Boost.Asio](https://boost.org) 之上（HTTP 解析用内置的 picohttpparser，WebSocket 为自有 RFC 6455 实现）。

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
- **HTTP/2（服务端 / 客户端）** - h2c prior-knowledge 与 TLS ALPN `h2`，同一端口与 HTTP/1.1 共存；客户端默认 HTTP/1.1，可按需开启 HTTP/2 多路复用（可选，`-DHTTPLIB_ENABLED_HTTP2=ON`，需 nghttp2）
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
| Boost（asio, json, url） | 必需 | 网络 I/O、JSON、URL 解析 |
| spdlog | 必需 | 日志 |
| fmt | 必需 | 字符串格式化 |
| OpenSSL | 可选 | SSL/TLS（`HTTPLIB_ENABLED_SSL`） |
| nghttp2 | 可选 | HTTP/2 服务端与客户端（`HTTPLIB_ENABLED_HTTP2`） |
| zlib + zstd + Brotli | 可选 | 压缩（`HTTPLIB_ENABLED_COMPRESS`，可按 `HTTPLIB_ENABLED_COMPRESS_{ZLIB,ZSTD,BROTLI}` 单独裁剪） |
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

可用 label：`core`、`http`、`http2`、`client`、`proxy`、`jwt`、`db`。

### CMake 选项

| 选项 | 默认值 | 说明 |
|--------|---------|-------------|
| `HTTPLIB_ENABLED_SSL` | OFF | 启用 HTTPS/WSS（OpenSSL） |
| `HTTPLIB_ENABLED_HTTP2` | OFF | 启用 HTTP/2 服务端与客户端（nghttp2） |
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

using namespace httplib;

int main() {
    server::http_server svr(0);  // 0 = 自动探测核数，默认 1

    svr.router().set_http_handler<http::method::get>(
        "/api/hello",
        [](server::request&, server::response& resp) {
            resp.set_string_content("Hello, World!", "text/plain");
        });

    svr.listen("127.0.0.1", 8080);
    svr.run().wait();  // 返回 future；也可用 async_run(ec)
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
连接池按 `(host, port, scheme, protocols)` 分组复用连接：通过 `async_acquire(host, port, scheme, protocols)`（或 URL 重载）指定协议策略，默认 HTTP/1.1（详见 [HTTP/2](docs/zh/http2.md)）。

## 文档

各模块的详细说明按主题拆在 `docs/zh/` 下；本文件只保留上手所需的最小示例。英文文档同样拆分，入口是 `README.en.md`，主题文档在 `docs/en/`。

| 文档 | 内容 |
| --- | --- |
| [路由与响应](docs/zh/routing.md) | 路由注册与匹配、路径参数、chunked / SSE / NDJSON 响应 |
| [Body 类型](docs/zh/body.md) | 请求体物化、类型化访问器、惰性读取 |
| [WebSocket](docs/zh/websocket.md) | 服务端 / 客户端 / 转发 |
| [内置中间件](docs/zh/middleware.md) | CORS、Basic / Bearer / JWT 认证、限流、Session、全局与自定义中间件 |
| [反向代理](docs/zh/reverse-proxy.md) | `set_reverse_proxy`、上游选择与空闲超时 |
| [服务端配置](docs/zh/server-config.md) | 超时、大小限制、`form_data`、压缩开关 |
| [SSL/TLS](docs/zh/tls.md) | 服务端证书、客户端校验与 CA |
| [HTTP/2（服务端 / 客户端）](docs/zh/http2.md) | h2c / TLS ALPN h2、同端口与 HTTP/1.1 共存、客户端多路复用、范围与限制 |
| [HTTP/3（服务端 / 客户端）](docs/zh/http3.md) | QUIC/UDP 监听、Alt-Svc 注入、显式 http3 prior-knowledge、范围与限制 |
| [静态文件服务](docs/zh/static-files.md) | 挂载点、目录列表、默认文档、尾斜杠语义 |
| [客户端功能](docs/zh/client.md) | Downloader、Disk Cache、Proxy Client |
| [数据库](docs/zh/db.md) | 连接池、SQL 构造、行映射、DTO |
| [JSON 工具](docs/zh/json.md) | DTO ↔ `boost::json::value` |
| [查询参数](docs/zh/query.md) | `query::params` 容器与查询串 ↔ DTO |
| [URL 工具](docs/zh/url.md) | 解析、编解码、编码器 |
| [头文件布局](docs/zh/include-layout.md) | `include/httplib/` 顶层放什么、该包含哪个底座头（贡献者） |
| [线程模型](docs/zh/thread-model.md)（[English](docs/en/thread-model.md)） | strand / mutex 拓扑与并发契约（完整版） |
| [设计评审](docs/zh/design-review.md) | 早期设计评审与修复记录（存档） |

## 线程模型

本库基于 Boost.Asio 协程。几条最容易踩的约束：

- **协程不等于串行**：两个 `co_spawn` 到同一 strand 的协程仍会在 `co_await` 点交错。跨
  `co_await` 的不变量必须用 mutex / atomic 保护，strand 只保证「不同时执行」。
- **socket 读写由所属执行器串行化，路径上不加锁**：客户端借用连接 strand，服务端借用所属核
  的单线程执行器；每次操作前重新取 `stream_` 快照，并发 `close()` 只会让在途操作以错误码返回。
- **并发能力由协议前端决定**：HTTP/1 前端单飞（同一 client 同时最多一个交换，冲突返回
  `client::error::already_in_use`）；HTTP/2、HTTP/3 等多路复用前端可按流并发。业务层与共享层不感知具体协议。
- **路由仅配置期可写**：`httplib::server::router` 内部没有锁，运行期注册路由是 UB。
- **标量配置运行期可改**：一律 `std::atomic`；互不相关的指针/结构化配置各自用不可变快照槽，读侧无锁取裸指针，写侧替换并保留旧版本。

完整说明（各组件执行器 / strand 拓扑、`sessions_` 归属、停机时序、必须空闲时调用的接口清单）见
[docs/zh/thread-model.md](docs/zh/thread-model.md)。

## 示例

当 `HTTPLIB_ENABLED_EXAMPLES=ON`（根项目默认开启）时，所有示例都会被构建：

- `examples/demo` - 服务端 + 客户端 + WebSocket 演示，覆盖路由、中间件、流式、SSE/NDJSON 与连接池
- `examples/db_dto_demo` - 把结果行读成结构体（整行 / `vector` / `optional` / 固定数组）
- `examples/download_demo` - downloader 演示
- `examples/stress_test` - 类 wrk 压测工具（`--url`、`-c`、`-d`、`-X`、`--body`）

## 许可

本项目采用 Boost Software License, Version 1.0 发布，详见 `LICENSE`。
