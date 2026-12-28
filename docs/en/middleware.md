# Built-in Middleware

> Back to [README](../../README.md)


Middleware can be applied per-route (variadic arguments) or globally (`router::use()`). Each middleware provides `bool before(...)` and optionally `after(...)` (sync or coroutine).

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
        .max_age(3600));            // seconds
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

// Per-route
router.set_http_handler<http::method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_issuer("my-app")
        .with_audience("api.example.com"));

// Custom scheme / header name
router.set_http_handler<http::method::get>(
    "/api/secure", handler,
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")}
        .with_scheme("ApiKey")
        .with_header_name("X-API-Key"));

// Access the verified JWT in the handler
router.set_http_handler<http::method::get>(
    "/api/profile", [](server::request& req, server::response& resp) {
        auto jwt = middleware::fetch<middleware::jwt_auth_middleware>(req);
        auto sub = jwt.get_subject();
        bool has_exp = jwt.has_expires_at();
    },
    middleware::jwt_auth_middleware{httplib::jwt::hs256("secret")});
```

### JWT Builder & Verifier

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

## Rate Limiting

```cpp
#include <httplib/server/middleware/rate_limit.hpp>

router.set_http_handler<http::method::get>(
    "/api/limited", handler,
    middleware::rate_limit_middleware(100, std::chrono::seconds(60)));
```

## Session (cookie-based)

```cpp
#include <httplib/server/middleware/session.hpp>

middleware::session_middleware sm;                 // default cookie name: "session_id"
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

## Global Middleware

Apply middleware to every route at once:

```cpp
router.use(
    middleware::cors_middleware{}.allow_origin("https://example.com"),
    middleware::basic_auth_middleware{[](auto...) { return true; }});

router.set_http_handler<http::method::get>("/api/a", handler_a);
router.set_http_handler<http::method::get>("/api/b", handler_b);
```

Execution order: `global_before -> route_before -> handler -> route_after -> global_after -> post_routing`.

`set_post_routing_handler()` is the last global hook, running after `global_after` for every request, including unmatched routes (404/405). `set_http_not_found_handler()` runs before `global_after`, for unmatched routes and for any handler that returns 404.

## Group Middleware

Aspects passed to `router.group(prefix, aspects...)`, or added later with `use()` on the returned child handle, apply only to routes in that group and its subgroups. They do not affect root routes or other groups:

```cpp
auto api = router.group("/api", auth_middleware{});
api.set_http_handler<http::method::get>("/users", list_users);
api.use(logging_middleware{});  // still applies regardless of registration order
```

The full execution order is `global_before -> group_before (outer→inner) -> route_before -> handler -> route_after -> group_after (inner→outer) -> global_after -> post_routing`. Group middleware follows the same aspect semantics: a `before` returning false skips remaining groups and the route handler, while `after` still runs for groups that were entered; route handler exceptions are handled by `set_exception_handler()` before route and group `after` run. WebSocket routes inherit only the prefix and bypass group middleware. `set_http_not_found_handler()`, `set_exception_handler()`, and `set_post_routing_handler()` are defined only on the root handle `router`; the child handle `sub_router` has no such interface.

## Custom Middleware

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

Both sync (`bool`) and coroutine (`net::awaitable<bool>`) return types are supported for `before`/`after`.

## Middleware Data Access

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
