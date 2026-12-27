# SSL/TLS

> Back to [README](../../README.md)


```cpp
#ifdef HTTPLIB_ENABLED_SSL
server::http_server svr;

// From memory (PEM contents)
svr.set_ssl(cert_pem, key_pem, "password");

// From files
svr.set_ssl_file("server.crt", "server.key", "password");

// Dedicated TLS listener skips plaintext/TLS detection; use listen() for mixed ports
svr.listen_tls(443);

// Client
client::http_client client(svr.executor(), "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM-encoded CA contents
#endif
```
