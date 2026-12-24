# URL Utilities

> Back to [README](../../README.md)


```cpp
#include <httplib/url/url.hpp>

auto parsed = url::parse_url("https://example.com:8443/api?x=1");
if (parsed) {
    parsed->host;             // "example.com"
    parsed->effective_port(); // 8443
    parsed->is_ssl();         // true
    parsed->target();         // "/api?x=1"
    parsed->to_url();
}

auto target = url::resolve("/a/b", "../c");           // "/c"
auto host_hdr = url::make_host_value("example.com", 443, url::scheme::tls);
auto url_str  = url::make_url_value("example.com", 443, url::scheme::tls, "/api");
auto encoded  = url::url_encode("a b/c");        // "a%20b%2Fc" (RFC 3986)
auto decoded  = url::url_decode("a%20b%2Fc");    // "a b/c", '+' stays literal
auto form_enc = url::form_urlencode("a b/c");    // "a+b%2Fc" (form-urlencoded)
auto form_dec = url::form_urldecode("a+b%2Fc");  // "a b/c", '+' becomes space
```
