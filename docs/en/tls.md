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
// Explicit protocols for this TLS port (negotiated via ALPN); legacy listen_tls() defaults to http1 + http2
svr.listen_tls(443, server::http_protocol::http1 | server::http_protocol::http2);
svr.listen_tls(8443, server::http_protocol::http2);   // ALPN h2 only, no fallback to HTTP/1.1
svr.listen_tls(8080, server::http_protocol::http1);   // HTTP/1.1 only

// Client
client::http_client client(svr.executor(), "example.com", 443, url::scheme::tls);
client.set_verify_ssl(true);
client.set_ca_cert(ca_pem);   // PEM-encoded CA contents

// Client ALPN: HTTP/1.1 by default; negotiate via ALPN when http2 or http1 | http2 is selected
client.set_http_protocol(client::http_protocol::http2);                                // ALPN h2 only
client.set_http_protocol(client::http_protocol::http1 | client::http_protocol::http2); // prefer h2, fall back to HTTP/1.1
#endif
```
