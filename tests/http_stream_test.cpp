// httplib::detail::http_stream 底层 socket 状态回归：探测不能永久改 non_blocking，
// 关闭时不能让 close() 的错误覆盖 shutdown() 的错误。
#include "stream/http_stream.hpp"

#include "feature_flags.hpp"
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>

namespace net = httplib::net;

TEST_CASE("HttpStream: is_peer_alive restores non_blocking state", "[stream][client]")
{
    net::io_context ioc;
    net::ip::tcp::acceptor acceptor(ioc, net::ip::tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));

    httplib::detail::http_stream::plain_stream plain(ioc.get_executor());
    plain.socket().connect(acceptor.local_endpoint());
    net::ip::tcp::socket peer(ioc);
    acceptor.accept(peer);

    httplib::detail::http_stream stream(httplib::detail::http_stream::stream_t(std::move(plain)));
    REQUIRE_FALSE(stream.socket().non_blocking());

    boost::system::error_code ec;
    REQUIRE(stream.is_peer_alive(ec));
    REQUIRE_FALSE(stream.socket().non_blocking());
}

TEST_CASE("HttpStream: is_peer_alive detects a closed peer", "[stream][client]")
{
    net::io_context ioc;
    net::ip::tcp::acceptor acceptor(ioc, net::ip::tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));

    httplib::detail::http_stream::plain_stream plain(ioc.get_executor());
    plain.socket().connect(acceptor.local_endpoint());
    net::ip::tcp::socket peer(ioc);
    acceptor.accept(peer);
    peer.close();

    httplib::detail::http_stream stream(httplib::detail::http_stream::stream_t(std::move(plain)));
    boost::system::error_code ec;
    REQUIRE_FALSE(stream.is_peer_alive(ec));
}

TEST_CASE("HttpStream: close preserves shutdown error", "[stream][client]")
{
    net::io_context ioc;
    httplib::detail::http_stream::plain_stream plain(ioc.get_executor()); // 未连接
    httplib::detail::http_stream stream(httplib::detail::http_stream::stream_t(std::move(plain)));

    boost::system::error_code ec;
    stream.close(ec);
    REQUIRE(ec);
}

TEST_CASE("HttpStream: client TLS context is cached by verify/CA", "[stream][client]")
{
    SKIP_WITHOUT_SSL();

    net::io_context ioc;
    std::string const ca { "cache-test-ca" };

    auto const before = httplib::detail::http_stream::ssl_context_creation_count();
    auto const first = httplib::detail::http_stream::create(ioc.get_executor(), "localhost", true, false, ca);
    REQUIRE(first.has_value());
    auto const after_first = httplib::detail::http_stream::ssl_context_creation_count();
    REQUIRE(after_first == before + 1);

    // 同一 verify/CA 命中缓存，不再创建 context。
    auto const again = httplib::detail::http_stream::create(ioc.get_executor(), "localhost", true, false, ca);
    REQUIRE(again.has_value());
    REQUIRE(httplib::detail::http_stream::ssl_context_creation_count() == after_first);

    // CA 不同则另建一个 context（verify=false 时不解析 CA 内容，仅作为 key 区分）。
    auto const other_ca = ca + "-other";
    auto const other = httplib::detail::http_stream::create(ioc.get_executor(), "localhost", true, false, other_ca);
    REQUIRE(other.has_value());
    REQUIRE(httplib::detail::http_stream::ssl_context_creation_count() == after_first + 1);
}
