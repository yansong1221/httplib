# 服务端配置

> 返回 [README](../../README.md)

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

读写超时由连接所属 worker 核的独立时间轮调度，以约 10ms 的粒度生效；`0` 或负值等价于在下一个调度 tick 内超时（关闭连接）。WebSocket 握手请求头的读取沿用读超时，握手响应的写入受写超时约束；握手完成后改由 `set_websocket_idle_timeout()` 管理连接空闲。

本地端点（例如 `listen(port=0)` 之后）可通过 `svr.local_endpoint()` 获取。

监听端口可用 `server::http_protocol` 位枚举显式选择协议：`listen(host, port, protocols)` 用于明文（`http1` / `h2c`），`listen_tls(host, port, protocols)` 用于 TLS（`http1` / `http2` 经 ALPN 协商；`http3` 经同端口 UDP/QUIC 提供，并在 HTTP/1、HTTP/2 响应上自动注入 `Alt-Svc`，详见 [HTTP/3](http3.md)）。省略 `protocols` 或传 `http_protocol::none` 时保持兼容默认行为；未启用对应可选能力时选择相关协议会在配置期抛 `protocol_not_supported`。
