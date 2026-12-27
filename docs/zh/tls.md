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

// 客户端
client::http_client client(svr.executor(), "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM 编码的 CA 内容
```
