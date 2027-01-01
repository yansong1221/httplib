# SSL/TLS

> 返回 [README](../../README.md)

```cpp
#ifdef HTTPLIB_ENABLED_SSL
server::http_server svr;

// 从内存（PEM 内容）
svr.set_ssl(cert_pem, key_pem, "password");

// 从文件
svr.set_ssl_file("server.crt", "server.key", "password");

// 专用 TLS 监听直接握手，不做明文/TLS 探测；混合端口仍用 listen()
svr.listen_tls(443);
// 显式指定该 TLS 端口允许的协议（ALPN 协商）；旧 listen_tls() 默认提供 http1 + http2
svr.listen_tls(443, server::http_protocol::http1 | server::http_protocol::http2);
svr.listen_tls(8443, server::http_protocol::http2);   // 仅 ALPN h2，不降级到 HTTP/1.1
svr.listen_tls(8080, server::http_protocol::http1);   // 仅 HTTP/1.1

// 客户端
client::http_client client(svr.executor(), "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM 编码的 CA 内容

// 客户端 ALPN：默认 HTTP/1.1；显式选择 http2 或 http1 | http2 时经 ALPN 协商
client.set_http_protocol(client::http_protocol::http2);                                // 仅 ALPN h2
client.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2); // 优先 h2，回落 HTTP/1.1
```
