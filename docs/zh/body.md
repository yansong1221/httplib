# Body 类型

> 返回 [README](../../README.md)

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
