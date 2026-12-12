# Body Types

> Back to [README](../../README.md)


The request body is materialized into a type-safe variant and exposed through typed accessors:

```cpp
std::string const& str = req.as_string();
boost::json::value const& json = req.as_json();
httplib::form_data const& fd = req.as_form_data();
httplib::query::params const& qp = req.as_form_urlencoded();
```

Failure throws `boost::system::system_error` with `error_code()` equal to `httplib::body_error::not_read` / `type_mismatch`. The `Content-Type` header selects the reader at runtime; `req.type()` returns an `httplib::body_type` (`none`, `empty`, `string`, `json`, `form_urlencoded`, `form_data`). An explicitly empty body is still treated as the empty value of the requested type.

For lazy handlers (body not read yet), read it explicitly:

```cpp
auto body = co_await req.read_string();                    // throws the same system_error on failure
// read_json / read_form_data / read_form_urlencoded behave the same way
// or stream decompressed bytes (incremental processing of large bodies):
std::size_t m = co_await req.read_some_body(buffer, ec);
co_await req.read_body();                      // materialize according to content-type
```
