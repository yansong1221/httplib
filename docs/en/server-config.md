# Server Configuration

> Back to [README](../../README.md)


```cpp
svr.set_read_timeout(std::chrono::seconds(10));
svr.set_write_timeout(std::chrono::seconds(10));
svr.set_header_limit(16 * 1024);        // max request header bytes
svr.set_body_limit(100 * 1024 * 1024);  // max request body bytes
svr.set_logger(my_spdlog_logger);

svr.set_form_data_config(httplib::form_data::param{
    .save_dir = "/tmp/uploads",
    .max_file_size = 10 * 1024 * 1024,   // per part; 0 = unlimited
    .max_fields = 128,
    .remove_uploaded_files = true });    // delete temp parts after the request

svr.set_compress_content_types([](std::string_view ct) {
    return ct.starts_with("text/") || ct.starts_with("application/json");
});
```

Uploaded parts are written as `<16 hex>_<client filename>` so concurrent requests never overwrite each other; read the real path from `field::file_path` (i.e. `form_data::field::file_path`). With `remove_uploaded_files` the server deletes each part once the response has been sent; move the file inside the handler to keep it.

Read/write timeouts are driven by the independent timing wheel of the worker core owning the connection and take effect with roughly 10 ms granularity; a zero or negative value times out on the next scheduling tick (closing the connection). WebSocket handshake requests are read under the read timeout and handshake responses are written under the write timeout; once the handshake completes, connection idling is governed by `set_websocket_idle_timeout()`.

The local endpoint (useful after `listen(port=0)`) is available via `svr.local_endpoint()`.

A listening port can select protocols explicitly with the `server::http_protocol` bit enum:
`listen(host, port, protocols)` for plaintext (`http1` / `h2c`) and `listen_tls(host, port, protocols)`
for TLS (`http1` / `http2` negotiated via ALPN; `http3` is served over UDP/QUIC on the same port and
auto-injects `Alt-Svc` into HTTP/1 and HTTP/2 responses, see [HTTP/3](http3.md)). Omitting
`protocols` or passing
`http_protocol::none` keeps the compatibility defaults; selecting a protocol whose optional feature is
not compiled throws `protocol_not_supported` during configuration.
