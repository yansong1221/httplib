// http_stream 底层 socket 状态回归：探测不能永久改 non_blocking，
// 关闭时不能让 close() 的错误覆盖 shutdown() 的错误。
#include "stream/http_stream.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>

namespace net = httplib::net;

TEST_CASE("HttpStream: is_peer_alive restores non_blocking state", "[stream][client]")
{
    net::io_context ioc;
    net::ip::tcp::acceptor acceptor(ioc, net::ip::tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));

    httplib::http_stream::plain_stream plain(ioc.get_executor());
    plain.socket().connect(acceptor.local_endpoint());
    net::ip::tcp::socket peer(ioc);
    acceptor.accept(peer);

    httplib::http_stream stream(httplib::http_stream::stream_t(std::move(plain)));
    REQUIRE_FALSE(stream.socket().non_blocking());

    boost::system::error_code ec;
    REQUIRE(stream.is_peer_alive(ec));
    REQUIRE_FALSE(stream.socket().non_blocking());
}

TEST_CASE("HttpStream: is_peer_alive detects a closed peer", "[stream][client]")
{
    net::io_context ioc;
    net::ip::tcp::acceptor acceptor(ioc, net::ip::tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));

    httplib::http_stream::plain_stream plain(ioc.get_executor());
    plain.socket().connect(acceptor.local_endpoint());
    net::ip::tcp::socket peer(ioc);
    acceptor.accept(peer);
    peer.close();

    httplib::http_stream stream(httplib::http_stream::stream_t(std::move(plain)));
    boost::system::error_code ec;
    REQUIRE_FALSE(stream.is_peer_alive(ec));
}

TEST_CASE("HttpStream: close preserves shutdown error", "[stream][client]")
{
    net::io_context ioc;
    httplib::http_stream::plain_stream plain(ioc.get_executor()); // 未连接
    httplib::http_stream stream(httplib::http_stream::stream_t(std::move(plain)));

    boost::system::error_code ec;
    stream.close(ec);
    REQUIRE(ec);
}
