# 路由与响应

> 返回 [README](../../README.md)

## 路由

```cpp
auto& router = svr.router();

// 固定路径
router.set_http_handler<http::method::get>("/api/hello", handler);

// 一次注册多个动词
router.set_http_handler<http::method::get, http::method::head>("/api/thing", handler);

// 命名参数（默认返回 string_view；其他类型用 path_param<int>("id")）
router.set_http_handler<http::method::get>(
    "/api/user/:id", [](server::request& req, server::response& resp) {
        auto id = req.path_param("id");
    });

// 正则约束
router.set_http_handler<http::method::get>("/api/item/{id:^\\d+$}", handler);

// 通配符
router.set_http_handler<http::method::get>(
    "/api/files/*", [](server::request& req, server::response& resp) {
        auto path = req.path_param("*");
    });

// 成员函数处理器
router.set_http_handler<http::method::get>("/api/member", &MyClass::handler, my_instance);

// CONNECT 与其它动词一样走普通路由
router.set_connect_handler("/tunnel", handler);

// 惰性处理器：请求体按需流式读取，不预先物化
router.set_lazy_http_handler<http::method::post>("/api/buffer", handler);

// 在每个路由处理器之后运行（例如注入全局响应头）
router.set_post_routing_handler([](server::request&, server::response& resp) {
    resp.set(httplib::http::field::server, "httplib");
});

// 自定义 404：未命中路由，或任何 handler 产出 404 时执行（405 等不触发）。
router.set_http_not_found_handler([](server::request& req, server::response& resp) {
    resp.set_string_content("Not found", "text/plain", httplib::http::status::not_found);
});

// 自定义异常响应：路由 handler 抛出的异常会进来。
// 未注册时框架记录日志并回 500；这里按异常类型映射状态码。
router.set_exception_handler([](server::request&, server::response& resp,
                                std::exception_ptr eptr) {
    try {
        std::rethrow_exception(eptr);
    } catch (const std::invalid_argument& e) {
        resp.set_string_content(e.what(), "text/plain", httplib::http::status::bad_request);
    }
});
```

## 路由分组

`router.group(prefix, aspects...)` 返回带路径前缀与组中间件作用域的子路由句柄（类型 `sub_router`）：

```cpp
auto api = router.group("/api", auth_middleware{});
api.set_http_handler<http::method::get>("/users", list_users);
api.use(logging_middleware{});  // 对 api 及其子组的所有路由生效

auto v1 = api.group("/v1", rate_limit_middleware{});
v1.set_http_handler<http::method::get>("/items/:id", get_item);
```

- 根作用域句柄是 `router`，公开继承 `sub_router`；`group()` 返回一个 `sub_router` 子句柄。
- 前缀去掉尾部 `/`、补齐前导 `/`；`*` 段（如 `/api/*`）抛 `std::invalid_argument`。
- 组内注册 key 拼接规则：`"/users"` → `"<prefix>/users"`、`"/"` → `"<prefix>/"`、`""` → `"<prefix>"`；嵌套组继续拼接前缀。
- 子路由是可拷贝的值语义句柄，共享同一张由 `http_server` 持有的路由表；`http_server` 销毁后再使用句柄抛 `std::logic_error`。
- 子路由上的 `use()` 只作用于该子路由及其子组，与注册顺序无关（先注册路由、后调用 `use()` 也会生效）；根 router 上的 `use()` 仍是全局中间件。
- `set_http_not_found_handler()`、`set_exception_handler()`、`set_post_routing_handler()` 只定义在根句柄 `router` 上，子句柄类型 `sub_router` 没有这些接口，误用会在编译期失败。
- 子路由上的静态挂载点会加上组前缀并继承组中间件；WebSocket 路由只继承路径前缀，不经过组中间件。

## 控制器

`controller<Controller>` 把控制器实例与一个路由作用域绑定，省去每条路由重复传实例和写 `set_http_handler<http::method::...>`：

```cpp
struct user_controller {
    net::awaitable<void> get(server::request& req, server::response& resp);
    net::awaitable<void> create(server::request& req, server::response& resp);
    net::awaitable<void> remove(server::request& req, server::response& resp);
};

user_controller ctrl;
auto users = router.group("/api/users", auth_middleware{});

server::controller<user_controller> routes(users, ctrl);
routes.get("/:id", &user_controller::get);
routes.post("/", &user_controller::create, rate_limit_middleware{});
routes.del("/:id", &user_controller::remove);
routes.use(logging_middleware{});  // 控制器级中间件
```

- `get` / `head` / `post` / `put` / `patch` / `del` / `options` 对应常用动词；其它动词或一次注册多个方法用 `set_http_handler<http::method::...>`，lazy handler 用 `set_lazy_http_handler<http::method::...>`。
- handler 必须是 `Controller` 或其基类的成员函数指针，普通函数或协程均可；尾随 aspect 只作用于该条路由。
- 绑定 `group()` 子作用域时继承前缀与组中间件，绑定根 `router` 时等价于根作用域注册；`use()` 作用于当前绑定作用域。
- 控制器实例由调用方持有，必须比 `http_server` 活得久；`controller` 不接管所有权。需要 WebSocket 或静态挂载时可通过 `routes.router()` 访问底层 `sub_router`。

路径匹配先按原始 `/` 分段，再逐段百分号解码：`/a%2Fb` 是一个路径段，
`path_param()` 得到 `a/b`，不会命中 `/a/b`。`req.path()` 返回原始编码路径；
`req.decoded_segments()` 返回保留段边界的解码结果（如 `["a/b"]`），适合路由、
鉴权或文件路径判断；`req.decoded_path()` 返回完整解码字符串（`%2F` 会变成 `/`，
仅适合展示/兼容，不要用于安全判断）。

分段是严格的：段内空格原样保留，连续 `/` 产生空段，因此 `/a`、`/a/`、`/a//b`
互不相等；根路径 `/` 只有一个空段。动态路由按「静态段 > 正则约束 > 命名参数 >
通配符」的顺序匹配，同一类内按注册顺序。通配符 `*` 至少消费一个段，并保留剩余
路径中的空段（`/files/*` 命中 `/files/`，不命中 `/files`）。

注意：公共 API 使用库自身的枚举 `httplib::http::method` 与 `httplib::http::status`（并非 `boost::beast::http`），头字段使用 `httplib::headers` / `httplib::http::field`，因此 Boost 类型不会泄漏到用户代码中。

## 响应类型

```cpp
// 纯文本
resp.set_string_content("Hello", "text/plain");

// JSON
resp.set_json_content({{"ok", true}, {"data", 42}});

// 空响应（204 No Content）
resp.set_empty_content(httplib::http::status::no_content);

// 错误（默认 HTML body）
resp.set_error_content(httplib::http::status::internal_server_error);

// 重定向（status 默认 moved_permanently）
resp.set_redirect("/new-location", httplib::http::status::moved_permanently);

// 文件发送（支持 Range / ETag / If-Modified-Since）
resp.set_file_content("/path/to/file.pdf", req.base());

// multipart 表单
resp.set_form_data_content({
    form_data::field{ .name = "name", .content_type = "text/plain", .content = "value" }
});
```

## Chunked 流式响应

```cpp
router.set_http_handler<http::method::get>(
    "/stream",
    [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto writer = resp.create_stream_writer();   // shared_ptr，弱持有 response
        httplib::headers headers;
        headers.set(httplib::http::field::content_type, "text/plain");
        co_await writer->write_header(httplib::http::status::ok, headers);
        for (int i = 0; i < 5; ++i) {
            co_await writer->write_body(net::buffer(std::format("chunk #{}\n", i)), i < 4);
        }
    });
```

## SSE（Server-Sent Events）

```cpp
router.set_http_handler<http::method::get>(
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

## NDJSON（Newline Delimited JSON）

```cpp
router.set_http_handler<http::method::get>(
    "/api/ndjson", [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto w = resp.create_ndjson_writer();
        co_await w->begin();
        co_await w->write({{"seq", 1}, {"msg", "hello"}}, /*more=*/true);
        co_await w->write({{"seq", 2}, {"msg", "world"}}, /*more=*/false);
    });
```
