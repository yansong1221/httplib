# Routing & Responses

> Back to [README](../../README.md)

## Routing

```cpp
auto& router = svr.router();

// Fixed path
router.set_http_handler<http::method::get>("/api/hello", handler);

// Multiple verbs at once
router.set_http_handler<http::method::get, http::method::head>("/api/thing", handler);

// Named parameter (returns string_view by default; use path_param<int>("id") for other types)
router.set_http_handler<http::method::get>(
    "/api/user/:id", [](server::request& req, server::response& resp) {
        auto id = req.path_param("id");
    });

// Regex constraint
router.set_http_handler<http::method::get>("/api/item/{id:^\\d+$}", handler);

// Wildcard
router.set_http_handler<http::method::get>(
    "/api/files/*", [](server::request& req, server::response& resp) {
        auto path = req.path_param("*");
    });

// Member function handlers
router.set_http_handler<http::method::get>("/api/member", &MyClass::handler, my_instance);

// CONNECT is routed like any other verb
router.set_connect_handler("/tunnel", handler);

// Lazy handler: body is streamed, not materialized up front
router.set_lazy_http_handler<http::method::post>("/api/buffer", handler);

// Runs after every route handler (e.g. global response headers)
router.set_post_routing_handler([](server::request&, server::response& resp) {
    resp.set(httplib::http::field::server, "httplib");
});

// Custom 404: runs for unmatched routes and for any handler that produces a 404
// (405 and other statuses do not trigger it).
router.set_http_not_found_handler([](server::request& req, server::response& resp) {
    resp.set_string_content("Not found", "text/plain", httplib::http::status::not_found);
});

// Custom error response: catches exceptions thrown by the route handler.
// Without it the framework logs and returns 500.
router.set_exception_handler([](server::request&, server::response& resp,
                                std::exception_ptr eptr) {
    try {
        std::rethrow_exception(eptr);
    } catch (const std::invalid_argument& e) {
        resp.set_string_content(e.what(), "text/plain", httplib::http::status::bad_request);
    }
});
```

## Route Groups

`router.group(prefix, aspects...)` returns a child router handle (type `sub_router`) with a path
prefix and a group middleware scope:

```cpp
auto api = router.group("/api", auth_middleware{});
api.set_http_handler<http::method::get>("/users", list_users);
api.use(logging_middleware{});  // applies to all routes in api and its subgroups

auto v1 = api.group("/v1", rate_limit_middleware{});
v1.set_http_handler<http::method::get>("/items/:id", get_item);
```

- The root-scope handle is `router`, which publicly inherits `sub_router`; `group()` returns a
  `sub_router` child handle.
- A prefix gets a leading `/` and loses trailing `/`; a `*` segment (such as `/api/*`) throws
  `std::invalid_argument`.
- Keys registered on a child handle are joined as `"/users"` → `"<prefix>/users"`,
  `"/"` → `"<prefix>/"`, `""` → `"<prefix>"`; nested groups keep appending prefixes.
- Child handles are copyable value handles sharing the route table owned by `http_server`.
  Using a handle after the `http_server` has been destroyed throws `std::logic_error`.
- `use()` on a child handle applies only to that subgroup and its descendants, independent of
  registration order (calling `use()` after registering routes still takes effect). `use()` on
  the root router remains global middleware.
- `set_http_not_found_handler()`, `set_exception_handler()`, and `set_post_routing_handler()`
  are defined only on the root handle `router`; the child type `sub_router` has no such
  interface, so misuse fails at compile time.
- Static mount points registered on a child inherit both the group prefix and group middleware;
  WebSocket routes inherit only the prefix and do not run group middleware.

## Controllers

`controller<Controller>` binds a controller instance to a routing scope and removes the repeated
instance argument and `set_http_handler<http::method::...>` boilerplate from each route:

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
routes.use(logging_middleware{});  // controller-level middleware
```

- `get` / `head` / `post` / `put` / `patch` / `del` / `options` cover the common verbs; use
  `set_http_handler<http::method::...>` for other verbs or multiple methods, and
  `set_lazy_http_handler<http::method::...>` for lazy handlers.
- The handler must be a member function pointer of `Controller` (or a base class), sync or
  coroutine; trailing aspects apply to that route only.
- Binding a `group()` scope inherits its prefix and group middleware; binding the root `router`
  registers in the root scope. `use()` applies to the bound scope.
- The caller owns the controller instance, which must outlive `http_server`; `controller` does
  not take ownership. Use `routes.router()` for WebSocket routes or static mounts.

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

Note: the public API uses the library enums `httplib::http::method` and `httplib::http::status` (not `boost::beast::http`) and the `httplib::headers` / `httplib::http::field` types, so Boost types do not leak into user code.

## Response Types

```cpp
// Plain text
resp.set_string_content("Hello", "text/plain");

// JSON
resp.set_json_content({{"ok", true}, {"data", 42}});

// Empty (204 No Content)
resp.set_empty_content(httplib::http::status::no_content);

// Error (default HTML body)
resp.set_error_content(httplib::http::status::internal_server_error);

// Redirect (status defaults to moved_permanently)
resp.set_redirect("/new-location", httplib::http::status::moved_permanently);

// File serving (Range / ETag / If-Modified-Since aware)
resp.set_file_content("/path/to/file.pdf", req.base());

// Multipart form data
resp.set_form_data_content({
    form_data::field{ .name = "name", .content_type = "text/plain", .content = "value" }
});
```

## Chunked Streaming

```cpp
router.set_http_handler<http::method::get>(
    "/stream",
    [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto writer = resp.create_stream_writer();   // shared_ptr; holds response weakly
        httplib::headers headers;
        headers.set(httplib::http::field::content_type, "text/plain");
        co_await writer->write_header(httplib::http::status::ok, headers);
        for (int i = 0; i < 5; ++i) {
            co_await writer->write_body(net::buffer(std::format("chunk #{}\n", i)), i < 4);
        }
    });
```

## SSE (Server-Sent Events)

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

`create_sse_writer()` returns `unique_ptr<sse_writer>`. Methods: `begin()`, `send_event(data, event, id, more)`, `send_retry(ms, more)`, `send_comment(msg, more)`. Every method has an `error_code&` overload.

`stream_writer` / `sse_writer` / `ndjson_writer` only hold their creating response weakly: use them inside the handler coroutine while the response is alive. Writing after the response is destroyed returns `net::error::operation_aborted` instead of dangling.

## NDJSON (Newline Delimited JSON)

```cpp
router.set_http_handler<http::method::get>(
    "/api/ndjson", [](server::request&, server::response& resp) -> net::awaitable<void> {
        auto w = resp.create_ndjson_writer();
        co_await w->begin();
        co_await w->write({{"seq", 1}, {"msg", "hello"}}, /*more=*/true);
        co_await w->write({{"seq", 2}, {"msg", "world"}}, /*more=*/false);
    });
```
