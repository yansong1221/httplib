# Query Parameters

> Back to [README](../../README.md)


`httplib::query::params` is the shared type for URL query strings and `application/x-www-form-urlencoded` bodies (`req.query_params()` / `req.as_form_urlencoded()`), with typed access and encoding built in:

```cpp
auto page  = qp.at<int64_t>("page", 1);    // default when the key is missing; still throws on bad values
auto size  = qp.try_at<int64_t>("size");   // non-throwing: not_found for a missing key, invalid_value for a bad one
auto tags  = qp.all("tag");                // all values of a repeated key; throws on a bad one
auto checked = qp.try_all<int64_t>("id");  // non-throwing variant: a missing key yields an empty list
bool has_page = qp.has("page");
std::string body = qp.encoded();           // a=1&b=2 (form-urlencoded, space becomes +)
```

A whole group of parameters can be read into a struct at once, reusing the same `HTTPLIB_DTO` + `HTTPLIB_DTO_ALIAS` + `HTTPLIB_DTO_COLUMN` as the database and JSON adapters (the query side only looks at `httplib::dto::query` aliases, so the query key may differ from the database column name and the JSON field name):

```cpp
#include <httplib/query.hpp>

struct page_query
{
    int64_t index = 0;
    std::optional<int64_t> size;
    std::vector<std::string> tags;
};
HTTPLIB_DTO(page_query, (), (index, size, tags))
// No scope = shared by all three; a scope only changes the query key
HTTPLIB_DTO_ALIAS(page_query, index, "page", httplib::dto::query)  // read ?page=2 instead of ?index=2
// Member participation flags: skip both directions, read only, or write only
HTTPLIB_DTO_COLUMN(page_query, tags, httplib::query::skip_read | httplib::query::skip_write)

auto q = httplib::query::from<page_query>(req.query_params());   // ?page=2&size=20&tags=a&tags=b
httplib::query::params p = httplib::query::to(q);                // the other direction: build a client query
```

Semantics and edge cases:

| Case | Behavior |
| --- | --- |
| Missing key | `std::optional` / `std::optional<std::vector<T>>` → `nullopt`; members without `optional` are **required**: `try_from` returns `error::not_found` and `from` throws `boost::system::system_error` |
| Unknown key | Ignored (there is no "unknown parameter" check) |
| Repeated key + `std::vector<T>` member | Required; collects every value in order; a missing key is `error::not_found` |
| Repeated key + `std::optional<std::vector<T>>` member | A missing key yields `nullopt`; a present key collects every value (`?k=` yields a single empty string, not an empty list), so "not sent" and "sent" stay distinguishable |
| Repeated key + scalar member | Takes the first value (same as `at`) |
| Value cannot be converted | `try_from` returns `error::invalid_value`; `from` throws `boost::system::system_error` (same as `at`) |
| Unsupported member shape | Compile-time `static_assert`, never a runtime error |
| Type not registered with `HTTPLIB_DTO` | Compile-time `static_assert` (the same ODR guard that keeps an alias from being visible in only some TUs) |

- Only four member shapes are supported: a scalar (integer / floating-point / `bool` / `std::string` / enum), `std::optional<scalar>`, `std::vector<scalar>` and `std::optional<std::vector<scalar>>` (to tell "not sent" from "sent"). An enum must first be described with `HTTPLIB_ENUM(enum-type, enumerators)` (or `HTTPLIB_NESTED_ENUM` for an enum nested in a class; written in the enum's namespace / class body) with the description visible to every translation unit using the DTO. Using `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM` (or `BOOST_DEFINE_ENUM*`) directly is not registered with httplib and is rejected by a compile-time `static_assert`; an optional `HTTPLIB_ENUM_ALIAS(enum-type, enumerator, "alias"[, scope])` binds a text alias (e.g. the query uses `up` while the C++ enumerator is `asc`; omitting the scope shares it across all three adapters, `httplib::dto::query` overrides only the query). DTO members read and write the **text name**: writes use the alias (or the enumerator name without one), unmatched values write the underlying integer text, reads accept both the alias and the original enumerator name (alias first; an unknown name reports `error::invalid_value`), and undescribed enums are rejected by a compile-time `static_assert`. `HTTPLIB_ENUM_NUMERIC(enum-type[, scope])` switches that scope to numeric mode: writes use the decimal underlying integer, reads accept only decimal integers matching a described enumerator (enumerator names and unknown numbers report `error::invalid_value`), and it conflicts with a text alias in the same scope (compile-time error). `params`' own scalar API still supports only built-in integers / floating-point / `bool` / `std::string` and does not pull in Boost.Describe. **Members without `std::optional` are required**: a missing key does not fall back to the member's default initializer, it reports `error::not_found`; use `std::optional` and pick a fallback in your own code if a field may be omitted. **Nested described structs are not supported** (a query string is a flat key/value table, there is no `a.b` syntax), and neither are **`std::string_view` members** (the view points into `params`' storage, so a DTO that outlives the request would dangle).
- `query::to(obj)` writes back: a null `optional` and an empty `vector` **produce no key at all** (an engaged empty list inside `optional<vector>` is not written either, so `to` → `from` turns it into `nullopt`), a `bool` becomes `true` / `false`, integers and floating-point numbers go through `std::to_string`, and enums write their enumerator name; percent-encoding is left to `encoded()`.
- **Member participation flags** (`HTTPLIB_DTO_COLUMN`, enum `httplib::query::column`, written in the same place as `HTTPLIB_DTO`): `httplib::query::skip_read` makes `from` / `try_from` ignore the key (even if present; the member is exempt from the required check and keeps its default), and `httplib::query::skip_write` makes `to` omit the key; combine with `|`. The direction convention is "read = into DTO, write = out of DTO", and the flag enum type scopes declarations separately from db / JSON flags. If every member is skipped, `from` still returns a default DTO and `to` returns empty `params` (no error).
- Only public data members participate (whatever `BOOST_DESCRIBE` exposes). Inherited members work too, and a base-class alias applies to derived types (see the alias rules above). The duplicate-name check runs per scope, so an alias that only collides in the database or JSON scope does not affect this mapping.
- Keys are case-sensitive with no `kebab-case` normalization: `?Page=1` and `?page=1` are two different keys. To rename one, bind an alias (use the `httplib::dto::query` scope to change only the query key; the database column name and the JSON field name stay untouched).
- A form body is the same type, so the same mapping applies directly: `auto form = co_await req.read_form_urlencoded(); auto q = httplib::query::from<page_query>(form);`
- Request and response helpers wrap the same mapping: `req.query_as<T>()` / `req.try_query_as<T>()`; form bodies via `req.as_form_urlencoded<T>()` / `req.try_as_form_urlencoded<T>()` and lazy `co_await req.read_form_urlencoded<T>()` (with an `error_code&` overload). On the client side, `client::request(method, path, dto)` encodes the query with `query::to`, `set_form_urlencoded_body(dto)` sets the form body, and `client::response` offers the matching `as_form_urlencoded<T>()` / `try_as_form_urlencoded<T>()` / `read_form_urlencoded<T>()`. The `try_*` variants only put conversion failures into the `result`; failing to read an already-materialized body (not read / type mismatch) still throws `body_error` as documented for `as_*`.
- `#include <httplib/query.hpp>` pulls in both `params` and `httplib::query`; include `httplib/query/conversion.hpp` alone for DTO mapping only (it drags in Boost.Describe), or `httplib/query/params.hpp` for `params` alone.
