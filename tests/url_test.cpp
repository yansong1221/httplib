// URL 工具回归：parse_url / to_url 的 authority、端口与 target 处理。
#include "httplib/url/url.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>

namespace
{
    httplib::url::url_info
    make_info(std::string scheme, std::string host, uint16_t port = 0,
              std::string path = "/", std::string query = {}, std::string fragment = {})
    {
        httplib::url::url_info info;
        info.scheme = scheme;
        info.host = host;
        info.port = port;
        info.path = path;
        info.query = query;
        info.fragment = fragment;
        return info;
    }
} // namespace

TEST_CASE("URL: to_url does not double-wrap bracketed IPv6 host", "[url]")
{
    REQUIRE(make_info("http", "[::1]").to_url() == "http://[::1]/");
}

TEST_CASE("URL: to_url wraps bare IPv6 host", "[url]")
{
    REQUIRE(make_info("http", "::1").to_url() == "http://[::1]/");
}

TEST_CASE("URL: to_url handles IPv6 with explicit port", "[url]")
{
    REQUIRE(make_info("http", "::1", 8080).to_url() == "http://[::1]:8080/");
    REQUIRE(make_info("http", "[::1]", 8080).to_url() == "http://[::1]:8080/");
}

TEST_CASE("URL: to_url handles plain host and explicit port", "[url]")
{
    REQUIRE(make_info("http", "example.com").to_url() == "http://example.com/");
    REQUIRE(make_info("http", "example.com", 8080).to_url() == "http://example.com:8080/");
}

TEST_CASE("URL: to_url omits scheme-default port", "[url]")
{
    REQUIRE(make_info("http", "example.com", 80).to_url() == "http://example.com/");
    REQUIRE(make_info("https", "example.com", 443).to_url() == "https://example.com/");
    REQUIRE(make_info("wss", "example.com", 443).to_url() == "wss://example.com/");
}

TEST_CASE("URL: to_url preserves path, query and fragment", "[url]")
{
    auto info = make_info("http", "example.com", 0, "/a%20b", "q=1", "frag");
    REQUIRE(info.to_url() == "http://example.com/a%20b?q=1#frag");
    REQUIRE(info.target(false) == "/a%20b?q=1");
}

TEST_CASE("URL: to_url defaults empty path to root", "[url]")
{
    REQUIRE(make_info("http", "example.com", 0, "").to_url() == "http://example.com/");
}

TEST_CASE("URL: parse_url fields and to_url roundtrip", "[url]")
{
    auto parsed = httplib::url::parse_url("http://[::1]:8080/a%20b?q=1#frag");
    REQUIRE(parsed.has_value());
    auto const& info = *parsed;

    CHECK(info.scheme == "http");
    CHECK((info.host == "::1" || info.host == "[::1]"));
    CHECK(info.port == 8080);
    CHECK(info.path == "/a%20b");
    CHECK(info.query == "q=1");
    CHECK(info.fragment == "frag");
    CHECK(info.to_url() == "http://[::1]:8080/a%20b?q=1#frag");
}

TEST_CASE("URL: parse_url preserves userinfo across to_url roundtrip", "[url]")
{
    auto parsed = httplib::url::parse_url("http://user:p%40ss@example.com/path");
    REQUIRE(parsed.has_value());
    CHECK((*parsed).host == "example.com");
    CHECK((*parsed).userinfo == "user:p%40ss");
    CHECK((*parsed).to_url() == "http://user:p%40ss@example.com/path");
}

TEST_CASE("URL: parse_url preserves username-only userinfo", "[url]")
{
    auto parsed = httplib::url::parse_url("http://user@example.com/");
    REQUIRE(parsed.has_value());
    CHECK((*parsed).userinfo == "user");
    CHECK((*parsed).to_url() == "http://user@example.com/");
}

TEST_CASE("URL: to_url places userinfo before IPv6 authority", "[url]")
{
    auto info = make_info("http", "::1", 8080);
    info.userinfo = "u:p";
    CHECK(info.to_url() == "http://u:p@[::1]:8080/");
}
