// HTTP/2 服务端集成测试：测试侧用 nghttp2 客户端会话（非白盒，不 include lib 内部头），
// 覆盖 h2c prior-knowledge、TLS ALPN h2、多路复用、流控大 body、HEAD/204、413 拒绝、
// 单流读超时（RST_STREAM）与停机 GOAWAY。
#define NGHTTP2_NO_SSIZE_T
#include "common.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <nghttp2/nghttp2.h>

#ifdef HTTPLIB_ENABLED_SSL
#include <boost/asio/ssl.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

using namespace std::string_view_literals;
namespace net = httplib::net;

namespace
{
    using tcp = httplib::tcp;
    namespace ssl = httplib::ssl;

    bool
    is_timeout_ec(boost::system::error_code const& ec)
    {
        return ec == net::error::timed_out || ec == net::error::try_again || ec == net::error::would_block;
    }

    void
    set_socket_timeout(tcp::socket::native_handle_type h, int recv_ms, int send_ms)
    {
#ifdef _WIN32
        DWORD recv_value = static_cast<DWORD>(recv_ms);
        DWORD send_value = static_cast<DWORD>(send_ms);
        ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&recv_value), sizeof(recv_value));
        ::setsockopt(h, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&send_value), sizeof(send_value));
#else
        timeval recv_value {};
        recv_value.tv_sec = recv_ms / 1000;
        recv_value.tv_usec = (recv_ms % 1000) * 1000;
        timeval send_value {};
        send_value.tv_sec = send_ms / 1000;
        send_value.tv_usec = (send_ms % 1000) * 1000;
        ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, &recv_value, sizeof(recv_value));
        ::setsockopt(h, SOL_SOCKET, SO_SNDTIMEO, &send_value, sizeof(send_value));
#endif
    }

    struct tls_probe_result
    {
        bool handshake_ok = false;
        std::string alpn;
    };

#ifdef HTTPLIB_ENABLED_SSL
    /// 只用指定 ALPN 列表发起 TLS 握手并返回协商结果，不发送 HTTP 请求。
    tls_probe_result
    tls_alpn_probe(tcp::endpoint const& ep, unsigned char const* alpn, unsigned int alpn_len)
    {
        tls_probe_result out;
        net::io_context ioc;
        tcp::socket raw(ioc);
        boost::system::error_code ec;
        raw.connect(ep, ec);
        if (ec)
        {
            return out;
        }
        set_socket_timeout(raw.native_handle(), 500, 5000);
        ssl::context ctx(ssl::context::tls_client);
        ctx.set_verify_mode(ssl::verify_none);
        ssl::stream<tcp::socket> stream(std::move(raw), ctx);
        SSL_set_tlsext_host_name(stream.native_handle(), "localhost");
        SSL_set_alpn_protos(stream.native_handle(), alpn, alpn_len);
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;)
        {
            stream.handshake(ssl::stream_base::client, ec);
            if (!ec)
            {
                break;
            }
            if (!is_timeout_ec(ec) || std::chrono::steady_clock::now() >= deadline)
            {
                return out;
            }
        }
        out.handshake_ok = true;
        unsigned char const* selected = nullptr;
        unsigned int selected_len = 0;
        SSL_get0_alpn_selected(stream.native_handle(), &selected, &selected_len);
        if (selected != nullptr && selected_len != 0)
        {
            out.alpn.assign(reinterpret_cast<char const*>(selected), selected_len);
        }
        return out;
    }
#endif

    struct h2_response
    {
        int status = 0;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string body;
        bool closed = false;
        std::uint32_t stream_error = 0;

        bool
        has_header(std::string_view name) const
        {
            return std::any_of(headers.begin(), headers.end(), [name](auto const& h) { return h.first == name; });
        }

        std::string
        header(std::string_view name) const
        {
            for (auto const& h : headers)
            {
                if (h.first == name)
                {
                    return h.second;
                }
            }
            return {};
        }
    };

    struct h2_payload
    {
        std::string data;
        std::size_t offset = 0;
    };

    /// 测试用同步 HTTP/2 客户端：nghttp2 客户端会话 + 阻塞 socket（read 超时可重试）。
    class h2_client
    {
      public:
        h2_client()
        {
            nghttp2_session_callbacks_new(&callbacks_);
            nghttp2_session_callbacks_set_on_header_callback(callbacks_, &h2_client::on_header_cb);
            nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks_, &h2_client::on_data_chunk_cb);
            nghttp2_session_callbacks_set_on_stream_close_callback(callbacks_, &h2_client::on_stream_close_cb);
            nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks_, &h2_client::on_frame_recv_cb);
            nghttp2_session_client_new2(&session_, callbacks_, this, nullptr);
            nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, nullptr, 0);
        }

        ~h2_client()
        {
            close();
            if (session_)
            {
                nghttp2_session_del(session_);
            }
            if (callbacks_)
            {
                nghttp2_session_callbacks_del(callbacks_);
            }
        }

        h2_client(h2_client const&) = delete;
        h2_client& operator=(h2_client const&) = delete;

        void
        close()
        {
#ifdef HTTPLIB_ENABLED_SSL
            if (ssl_)
            {
                boost::system::error_code ec;
                ssl_->next_layer().close(ec);
                ssl_.reset();
            }
#endif
            if (socket_)
            {
                boost::system::error_code ec;
                socket_->close(ec);
                socket_.reset();
            }
        }

        bool
        connect_plain(tcp::endpoint const& ep)
        {
            scheme_ = "http";
            socket_ = std::make_unique<tcp::socket>(ioc_);
            boost::system::error_code ec;
            socket_->connect(ep, ec);
            if (ec)
            {
                return false;
            }
            set_socket_timeout(socket_->native_handle(), 50, 5000);
            socket_->set_option(net::ip::tcp::no_delay(true), ec);
            return true;
        }

#ifdef HTTPLIB_ENABLED_SSL
        bool
        connect_tls(tcp::endpoint const& ep)
        {
            scheme_ = "https";
            ssl_ctx_.set_verify_mode(ssl::verify_none);

            auto raw = std::make_unique<tcp::socket>(ioc_);
            boost::system::error_code ec;
            raw->connect(ep, ec);
            if (ec)
            {
                return false;
            }
            set_socket_timeout(raw->native_handle(), 500, 5000);
            raw->set_option(net::ip::tcp::no_delay(true), ec);

            ssl_ = std::make_unique<ssl_stream>(std::move(*raw), ssl_ctx_);
            SSL_set_tlsext_host_name(ssl_->native_handle(), "localhost");
            unsigned char const alpn[] = { 2, 'h', '2' };
            SSL_set_alpn_protos(ssl_->native_handle(), alpn, static_cast<unsigned int>(sizeof(alpn)));

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (;;)
            {
                ssl_->handshake(ssl::stream_base::client, ec);
                if (!ec)
                {
                    break;
                }
                if (!is_timeout_ec(ec) || std::chrono::steady_clock::now() >= deadline)
                {
                    return false;
                }
            }
            set_socket_timeout(ssl_->next_layer().native_handle(), 50, 5000);
            unsigned char const* selected = nullptr;
            unsigned int selected_len = 0;
            SSL_get0_alpn_selected(ssl_->native_handle(), &selected, &selected_len);
            return selected != nullptr && selected_len == 2 && selected[0] == 'h' && selected[1] == '2';
        }
#endif

        /// 提交一个请求；body 非空时经 data provider 发送并带 content-length。
        h2_response*
        submit(std::string method,
               std::string path,
               std::string body = {},
               std::vector<std::pair<std::string, std::string>> const& extra_headers = {})
        {
            auto& result = results_.emplace_back();
            auto* result_ptr = &result;

            std::vector<std::pair<std::string, std::string>> headers;
            headers.emplace_back(":method", std::move(method));
            headers.emplace_back(":scheme", scheme_);
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back(":path", std::move(path));
            if (!body.empty())
            {
                headers.emplace_back("content-length", std::to_string(body.size()));
            }
            headers.insert(headers.end(), extra_headers.begin(), extra_headers.end());

            auto nva = make_nva(headers);

            nghttp2_data_provider2 provider {};
            nghttp2_data_provider2 const* prd = nullptr;
            if (!body.empty())
            {
                payloads_.push_back(h2_payload { std::move(body), 0 });
                provider.source.ptr = &payloads_.back();
                provider.read_callback = &h2_client::read_body_cb;
                prd = &provider;
            }

            auto const rv = nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), prd, result_ptr);
            if (rv < 0)
            {
                result_ptr->closed = true;
                result_ptr->stream_error = static_cast<std::uint32_t>(-rv);
            }
            return result_ptr;
        }

        /// 提交一个只发 HEADERS（无 END_STREAM）、请求体永不送达的请求（用于读超时用例）。
        h2_response*
        submit_deferred_body(std::string path, std::size_t declared_length)
        {
            auto& result = results_.emplace_back();
            auto* result_ptr = &result;

            std::vector<std::pair<std::string, std::string>> headers {
                {        ":method",                          "POST" },
                {        ":scheme",                         scheme_ },
                {     ":authority",                     "localhost" },
                {          ":path",                 std::move(path) },
                { "content-length", std::to_string(declared_length) },
            };
            auto nva = make_nva(headers);
            nghttp2_data_provider2 provider {};
            provider.read_callback = &h2_client::deferred_body_cb;
            auto const rv = nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), &provider, result_ptr);
            if (rv < 0)
            {
                result_ptr->closed = true;
                result_ptr->stream_error = static_cast<std::uint32_t>(-rv);
            }
            return result_ptr;
        }

        /// 驱动收发直到 done() 成立、超时、协议错误或对端关闭。
        bool
        pump(std::function<bool()> const& done, std::chrono::milliseconds timeout)
        {
            auto const deadline = std::chrono::steady_clock::now() + timeout;
            char buf[16 * 1024];
            for (;;)
            {
                for (;;)
                {
                    std::uint8_t const* data = nullptr;
                    auto const n = nghttp2_session_mem_send2(session_, &data);
                    if (n < 0)
                    {
                        protocol_error_ = true;
                        return false;
                    }
                    if (n == 0)
                    {
                        break;
                    }
                    if (!write_all(data, static_cast<std::size_t>(n)))
                    {
                        io_error_ = true;
                        return false;
                    }
                }
                if (done())
                {
                    return true;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    timed_out_ = true;
                    return false;
                }
                if (eof_)
                {
                    return false;
                }

                boost::system::error_code ec;
                std::size_t n = 0;
#ifdef HTTPLIB_ENABLED_SSL
                if (ssl_)
                {
                    n = ssl_->read_some(net::buffer(buf), ec);
                }
                else
#endif
                {
                    n = socket_->read_some(net::buffer(buf), ec);
                }
                if (ec)
                {
                    if (is_timeout_ec(ec))
                    {
                        continue;
                    }
                    eof_ = true;
                    return false;
                }
                if (n == 0)
                {
                    eof_ = true;
                    return false;
                }
                auto const rv = nghttp2_session_mem_recv2(session_, reinterpret_cast<std::uint8_t const*>(buf), n);
                if (rv < 0)
                {
                    protocol_error_ = true;
                    return false;
                }
            }
        }

        bool
        goaway_received() const
        {
            return goaway_received_;
        }
        bool
        timed_out() const
        {
            return timed_out_;
        }
        bool
        protocol_error() const
        {
            return protocol_error_;
        }
        bool
        io_error() const
        {
            return io_error_;
        }

      private:
        using ssl_stream
#ifdef HTTPLIB_ENABLED_SSL
            = ssl::stream<tcp::socket>;
#else
            = int;
#endif

        static std::vector<nghttp2_nv>
        make_nva(std::vector<std::pair<std::string, std::string>> const& headers)
        {
            std::vector<nghttp2_nv> nva;
            nva.reserve(headers.size());
            for (auto const& h : headers)
            {
                nva.push_back(nghttp2_nv {
                    const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(h.first.data())),
                    const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(h.second.data())),
                    h.first.size(),
                    h.second.size(),
                    NGHTTP2_NV_FLAG_NONE,
                });
            }
            return nva;
        }

        bool
        write_all(std::uint8_t const* data, std::size_t len)
        {
            std::size_t offset = 0;
            while (offset < len)
            {
                boost::system::error_code ec;
                std::size_t n = 0;
#ifdef HTTPLIB_ENABLED_SSL
                if (ssl_)
                {
                    n = ssl_->write_some(net::buffer(data + offset, len - offset), ec);
                }
                else
#endif
                {
                    n = socket_->write_some(net::buffer(data + offset, len - offset), ec);
                }
                if (ec)
                {
                    return false;
                }
                offset += n;
            }
            return true;
        }

        static h2_response*
        result_of(nghttp2_session* session, std::int32_t stream_id)
        {
            return static_cast<h2_response*>(nghttp2_session_get_stream_user_data(session, stream_id));
        }

        static int
        on_header_cb(nghttp2_session* session,
                     nghttp2_frame const* frame,
                     std::uint8_t const* name,
                     std::size_t namelen,
                     std::uint8_t const* value,
                     std::size_t valuelen,
                     std::uint8_t /*flags*/,
                     void* /*user_data*/)
        {
            auto* result = result_of(session, frame->hd.stream_id);
            if (!result)
            {
                return 0;
            }
            std::string_view n(reinterpret_cast<char const*>(name), namelen);
            std::string_view v(reinterpret_cast<char const*>(value), valuelen);
            if (n == ":status")
            {
                int status = 0;
                for (char c : v)
                {
                    if (c >= '0' && c <= '9')
                    {
                        status = status * 10 + (c - '0');
                    }
                }
                result->status = status;
            }
            else if (!n.empty() && n.front() != ':')
            {
                result->headers.emplace_back(std::string(n), std::string(v));
            }
            return 0;
        }

        static int
        on_data_chunk_cb(nghttp2_session* session,
                         std::uint8_t /*flags*/,
                         std::int32_t stream_id,
                         std::uint8_t const* data,
                         std::size_t len,
                         void* /*user_data*/)
        {
            if (auto* result = result_of(session, stream_id))
            {
                result->body.append(reinterpret_cast<char const*>(data), len);
            }
            return 0;
        }

        static int
        on_stream_close_cb(nghttp2_session* session,
                           std::int32_t stream_id,
                           std::uint32_t error_code,
                           void* /*user_data*/)
        {
            if (auto* result = result_of(session, stream_id))
            {
                result->closed = true;
                result->stream_error = error_code;
            }
            return 0;
        }

        static int
        on_frame_recv_cb(nghttp2_session* /*session*/, nghttp2_frame const* frame, void* user_data)
        {
            if (frame->hd.type == NGHTTP2_GOAWAY)
            {
                static_cast<h2_client*>(user_data)->goaway_received_ = true;
            }
            return 0;
        }

        static nghttp2_ssize
        read_body_cb(nghttp2_session* /*session*/,
                     std::int32_t /*stream_id*/,
                     std::uint8_t* buf,
                     std::size_t length,
                     std::uint32_t* data_flags,
                     nghttp2_data_source* source,
                     void* /*user_data*/)
        {
            auto* payload = static_cast<h2_payload*>(source->ptr);
            auto const remaining = payload->data.size() - payload->offset;
            auto const n = (std::min)(remaining, length);
            if (n != 0)
            {
                std::memcpy(buf, payload->data.data() + payload->offset, n);
                payload->offset += n;
            }
            if (payload->offset == payload->data.size())
            {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
            return static_cast<nghttp2_ssize>(n);
        }

        static nghttp2_ssize
        deferred_body_cb(nghttp2_session* /*session*/,
                         std::int32_t /*stream_id*/,
                         std::uint8_t* /*buf*/,
                         std::size_t /*length*/,
                         std::uint32_t* /*data_flags*/,
                         nghttp2_data_source* /*source*/,
                         void* /*user_data*/)
        {
            return NGHTTP2_ERR_DEFERRED;
        }

      private:
        net::io_context ioc_;
        std::unique_ptr<tcp::socket> socket_;
#ifdef HTTPLIB_ENABLED_SSL
        ssl::context ssl_ctx_ { ssl::context::tls_client };
        std::unique_ptr<ssl_stream> ssl_;
#endif
        nghttp2_session_callbacks* callbacks_ = nullptr;
        nghttp2_session* session_ = nullptr;
        std::deque<h2_response> results_;
        std::deque<h2_payload> payloads_;
        std::string scheme_ = "http";

        bool goaway_received_ = false;
        bool timed_out_ = false;
        bool protocol_error_ = false;
        bool io_error_ = false;
        bool eof_ = false;
    };

#ifdef HTTPLIB_ENABLED_SSL
    /// 用阻塞 TLS 客户端（只提供 http/1.1 ALPN）发一条原始 HTTP/1.1 请求。
    std::string
    tls_http1_request(tcp::endpoint const& ep, std::string_view request)
    {
        net::io_context ioc;
        tcp::socket raw(ioc);
        boost::system::error_code ec;
        raw.connect(ep, ec);
        REQUIRE_FALSE(ec);

        ssl::context ctx(ssl::context::tls_client);
        ctx.set_verify_mode(ssl::verify_none);
        ssl::stream<tcp::socket> stream(std::move(raw), ctx);
        SSL_set_tlsext_host_name(stream.native_handle(), "localhost");
        unsigned char const alpn[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
        SSL_set_alpn_protos(stream.native_handle(), alpn, static_cast<unsigned int>(sizeof(alpn)));
        stream.handshake(ssl::stream_base::client, ec);
        REQUIRE_FALSE(ec);

        net::write(stream, net::buffer(request), ec);
        REQUIRE_FALSE(ec);

        std::string response;
        char buf[4096];
        for (;;)
        {
            auto const n = stream.read_some(net::buffer(buf), ec);
            if (ec)
            {
                break;
            }
            response.append(buf, n);
        }
        return response;
    }
#endif

    bool
    wait_true(std::atomic<bool> const& flag, std::chrono::milliseconds timeout)
    {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (!flag.load())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

} // namespace

TEST_CASE("HTTP/2: h2c prior-knowledge GET and hop-by-hop header filtering", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        {
            resp.set("x-custom", "value");
            resp.set("connection", "close");
            resp.set("keep-alive", "timeout=5");
            resp.set_string_content("hello h2"sv, "text/plain");
        });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(5000)));

    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "hello h2");
    REQUIRE(result->header("x-custom") == "value");
    REQUIRE(result->header("content-type") == "text/plain");
    REQUIRE_FALSE(result->has_header("connection"));
    REQUIRE_FALSE(result->has_header("keep-alive"));
    REQUIRE_FALSE(result->has_header("transfer-encoding"));
    REQUIRE_FALSE(client.goaway_received());
}

TEST_CASE("HTTP/2: h2c POST body and request metadata", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/echo",
        [](httplib::server::request& req, httplib::server::response& resp)
        {
            std::string out;
            out += req.method_string();
            out += " ";
            out += req.target();
            out += " ";
            out += req["x-trace"];
            out += " ";
            out += req.as_string();
            resp.set_string_content(std::move(out), "text/plain");
        });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("POST",
                                 "/echo?x=1&y=2",
                                 "payload-body",
                                 {
                                     {      "x-trace",     "abc123" },
                                     { "content-type", "text/plain" }
    });
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(5000)));

    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "POST /echo?x=1&y=2 abc123 payload-body");
}

TEST_CASE("HTTP/2: multiple sequential streams reuse one connection", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/one",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("first"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/two",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("second"sv, "text/plain"); });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));

    auto* first = client.submit("GET", "/one");
    REQUIRE(client.pump([&] { return first->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(first->status == 200);
    REQUIRE(first->body == "first");

    auto* second = client.submit("GET", "/two");
    REQUIRE(client.pump([&] { return second->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(second->status == 200);
    REQUIRE(second->body == "second");
    REQUIRE_FALSE(client.goaway_received());
}

TEST_CASE("HTTP/2: multiplexes concurrent streams on one connection", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    constexpr int kStreams = 5;
    auto arrived = std::make_shared<std::atomic<int>>(0);
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/parallel",
        [arrived, kStreams](httplib::server::request& req, httplib::server::response& resp) -> net::awaitable<void>
        {
            auto id = std::string(req["x-id"]);
            arrived->fetch_add(1);
            auto ex = co_await net::this_coro::executor;
            net::steady_timer timer(ex);
            for (int i = 0; i < 2000 && arrived->load() < kStreams; ++i)
            {
                timer.expires_after(std::chrono::milliseconds(1));
                boost::system::error_code ec;
                co_await timer.async_wait(httplib::util::net_awaitable[ec]);
            }
            if (arrived->load() < kStreams)
            {
                resp.set_string_content(std::string("timeout"), "text/plain", httplib::http::status::gateway_timeout);
                co_return;
            }
            resp.set_string_content("id=" + id, "text/plain");
        });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));

    std::vector<h2_response*> results;
    results.reserve(kStreams);
    for (int i = 0; i < kStreams; ++i)
    {
        results.push_back(client.submit("GET",
                                        "/parallel",
                                        {
        },
                                        { { "x-id", std::to_string(i) } }));
    }
    auto all_closed
        = [&] { return std::all_of(results.begin(), results.end(), [](auto const* r) { return r->closed; }); };
    REQUIRE(client.pump(all_closed, std::chrono::milliseconds(8000)));
    for (int i = 0; i < kStreams; ++i)
    {
        REQUIRE(results[static_cast<std::size_t>(i)]->status == 200);
        REQUIRE(results[static_cast<std::size_t>(i)]->body == "id=" + std::to_string(i));
    }
}

TEST_CASE("HTTP/2: large body upload and download respect flow control", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/echo",
        [](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_string_content(std::string(req.as_string()), "application/octet-stream"); });
    sc.start();

    std::string payload;
    payload.resize(300 * 1024);
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<char>('a' + (i % 26));
    }

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("POST", "/echo", payload);
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(15000)));
    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == payload);
}

TEST_CASE("HTTP/2: HEAD and 204 end stream with headers only", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/data",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("0123456789"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::head>(
        "/data",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("0123456789"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/empty",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_empty_content(httplib::http::status::no_content); });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));

    auto* head = client.submit("HEAD", "/data");
    REQUIRE(client.pump([&] { return head->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(head->status == 200);
    REQUIRE(head->body.empty());
    REQUIRE(head->header("content-length") == "10");

    auto* empty = client.submit("GET", "/empty");
    REQUIRE(client.pump([&] { return empty->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(empty->status == 204);
    REQUIRE(empty->body.empty());
}

TEST_CASE("HTTP/2: declared body over limit is rejected with 413", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.server.set_body_limit(16);
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/upload",
        [](httplib::server::request& req, httplib::server::response& resp)
        { resp.set_string_content(std::string(req.as_string()), "text/plain"); });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("POST", "/upload", std::string(64, 'x'));
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(result->status == 413);
    REQUIRE(result->body.empty());
}

TEST_CASE("HTTP/2: per-stream read timeout resets only that stream", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.server.set_read_timeout(std::chrono::milliseconds(200));
    sc.router().template set_http_handler<httplib::http::method::post>(
        "/blocked",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("never"sv, "text/plain"); });
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/ping",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("pong"sv, "text/plain"); });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));

    auto* blocked = client.submit_deferred_body("/blocked", 10);
    REQUIRE(client.pump([&] { return blocked->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(blocked->status == 0);
    REQUIRE(blocked->stream_error == 8 /* CANCEL */);

    auto* ping = client.submit("GET", "/ping");
    REQUIRE(client.pump([&] { return ping->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(ping->status == 200);
    REQUIRE(ping->body == "pong");
}

TEST_CASE("HTTP/2: server stop sends GOAWAY before closing", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    auto entered = std::make_shared<std::atomic<bool>>(false);
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/slow",
        [entered](httplib::server::request&, httplib::server::response& resp) -> net::awaitable<void>
        {
            entered->store(true);
            auto ex = co_await net::this_coro::executor;
            net::steady_timer timer(ex, std::chrono::milliseconds(250));
            boost::system::error_code ec;
            co_await timer.async_wait(httplib::util::net_awaitable[ec]);
            resp.set_string_content("late"sv, "text/plain");
        });
    sc.start();

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("GET", "/slow");

    std::thread stopper(
        [&]()
        {
            if (wait_true(*entered, std::chrono::seconds(3)))
            {
                (void)sc.server.stop();
            }
        });
    (void)client.pump([&] { return client.goaway_received(); }, std::chrono::milliseconds(5000));
    client.close();
    stopper.join();

    REQUIRE(client.goaway_received());
    REQUIRE((result->status == 0 || result->status == 200));
}

#ifdef HTTPLIB_ENABLED_SSL
TEST_CASE("HTTP/2: TLS ALPN h2 coexists with HTTP/1.1 on the same port", "[http2][server][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello tls"sv, "text/plain"); });
    sc.start_ssl();

    h2_client client;
    REQUIRE(client.connect_tls(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(8000)));
    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "hello tls");
    client.close();

    // 同一个 TLS 端口上，只协商 HTTP/1.1（或未提供 ALPN）的客户端仍走 HTTP/1 前端。
    auto const h1 = tls_http1_request(sc.endpoint,
                                      "GET /hello HTTP/1.1\r\n"
                                      "Host: localhost\r\n"
                                      "Connection: close\r\n\r\n");
    REQUIRE(h1.rfind("HTTP/1.1 200", 0) == 0);
    REQUIRE(h1.find("hello tls") != std::string::npos);
}
#endif

TEST_CASE("HTTP/2: explicit plaintext http1 listener ignores h2c preface", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h1"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::http1);

    auto const h1 = test_common::raw_request(sc.endpoint,
                                             "GET /hello HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n");
    REQUIRE(h1.rfind("HTTP/1.1 200", 0) == 0);
    REQUIRE(h1.find("hello h1") != std::string::npos);

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE_FALSE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(1000)));
}

TEST_CASE("HTTP/2: explicit h2c-only listener serves h2 and rejects HTTP/1", "[http2][server]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h2c"sv, "text/plain"); });
    sc.start(httplib::server::http_protocol::h2c);

    h2_client client;
    REQUIRE(client.connect_plain(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(5000)));
    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "hello h2c");

    auto const h1 = test_common::raw_request(sc.endpoint,
                                             "GET /hello HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n");
    REQUIRE(h1.find("200 OK") == std::string::npos);
}

#ifdef HTTPLIB_ENABLED_SSL
TEST_CASE("HTTP/2: explicit TLS http2-only listener rejects HTTP/1", "[http2][server][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h2 tls"sv, "text/plain"); });
    sc.start_tls(httplib::server::http_protocol::http2);

    h2_client client;
    REQUIRE(client.connect_tls(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(8000)));
    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "hello h2 tls");
    client.close();

    unsigned char const h1_alpn[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
    auto const probe = tls_alpn_probe(sc.endpoint, h1_alpn, static_cast<unsigned int>(sizeof(h1_alpn)));
    REQUIRE(probe.handshake_ok);
    REQUIRE(probe.alpn != "h2");
}

TEST_CASE("HTTP/2: explicit TLS http1-only listener negotiates only HTTP/1", "[http2][server][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello h1 tls"sv, "text/plain"); });
    sc.start_tls(httplib::server::http_protocol::http1);

    h2_client client;
    REQUIRE_FALSE(client.connect_tls(sc.endpoint));

    auto const h1 = tls_http1_request(sc.endpoint,
                                      "GET /hello HTTP/1.1\r\n"
                                      "Host: localhost\r\n"
                                      "Connection: close\r\n\r\n");
    REQUIRE(h1.rfind("HTTP/1.1 200", 0) == 0);
    REQUIRE(h1.find("hello h1 tls") != std::string::npos);
}

TEST_CASE("HTTP/2: explicit TLS listener negotiates h2 and http1", "[http2][server][ssl]")
{
    SKIP_WITHOUT_HTTP2();
    test_common::test_scaffold sc;
    sc.router().template set_http_handler<httplib::http::method::get>(
        "/hello",
        [](httplib::server::request&, httplib::server::response& resp)
        { resp.set_string_content("hello both"sv, "text/plain"); });
    sc.start_tls(httplib::server::http_protocol::http1 | httplib::server::http_protocol::http2);

    h2_client client;
    REQUIRE(client.connect_tls(sc.endpoint));
    auto* result = client.submit("GET", "/hello");
    REQUIRE(client.pump([&] { return result->closed; }, std::chrono::milliseconds(8000)));
    REQUIRE(result->stream_error == 0);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "hello both");
    client.close();

    auto const h1 = tls_http1_request(sc.endpoint,
                                      "GET /hello HTTP/1.1\r\n"
                                      "Host: localhost\r\n"
                                      "Connection: close\r\n\r\n");
    REQUIRE(h1.rfind("HTTP/1.1 200", 0) == 0);
    REQUIRE(h1.find("hello both") != std::string::npos);
}
#endif
