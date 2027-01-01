#pragma once
#include "client/core/config.hpp"
#include "httplib/forward.hpp"
#include "httplib/url/scheme.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace httplib::detail
{
    class http_stream;
}

namespace httplib::client
{
    class http1_frontend;
    class http2_frontend;

    /**
     * @brief 客户端协议无关的传输连接：strand、resolver、流快照与连接级生命周期。
     *
     * 由 @ref http1_frontend、@ref http2_frontend 与协议选择前端共享（组合持有），
     * 承载 host/port/scheme 元数据、惰性 TCP/TLS 建连（可选 ALPN）、关闭、存活探测、
     * 限速以及连接阶段的超时计时。具体协议的读写循环与交换状态由各前端自行维护。
     */
    class client_connection : public std::enable_shared_from_this<client_connection>
    {
      public:
        client_connection(net::any_io_executor const& ex,
                          std::string_view host,
                          uint16_t port,
                          httplib::url::scheme s,
                          std::shared_ptr<client_config> config);

        client_connection(client_connection const&) = delete;
        client_connection& operator=(client_connection const&) = delete;

        net::any_io_executor executor() const noexcept;
        std::shared_ptr<client_config> const& config() const noexcept;
        std::string_view host() const noexcept;
        std::string_view host_value() const noexcept;
        uint16_t port() const noexcept;
        httplib::url::scheme scheme() const noexcept;

        bool is_open() const;
        net::awaitable<bool> async_is_alive() const;
        net::awaitable<void> async_close();
        std::future<void> close();
        void apply_rate_limits() const;

        /// 连接阶段与 HTTP/1 共用的流层超时控制；HTTP/2 建连后需 finish_io 解除。
        void begin_io();
        void end_io();
        void finish_io();

        /// 惰性建立连接（已打开且存活则复用）；@p alpn 仅用于 TLS 握手。
        net::awaitable<void> co_connect(boost::system::error_code& ec, std::span<std::string_view const> alpn = {});

        /// 仅允许在 strand 上调用。
        net::strand<net::any_io_executor>& strand() noexcept;
        std::shared_ptr<httplib::detail::http_stream> stream() const noexcept;
        void close_on_strand();

        /// 摘除当前流但不关闭；取消路径用它捕获"取消那一刻"的流，
        /// 避免延迟执行的关闭误伤之后重建的新流。
        std::shared_ptr<httplib::detail::http_stream> detach_stream() noexcept;

        /// 仅允许在 strand 上调用：关闭被摘除的流，不触碰 stream_。
        void close_detached_on_strand(std::shared_ptr<httplib::detail::http_stream> const& s);

      private:
        net::strand<net::any_io_executor> strand_;
        tcp::resolver resolver_;
        std::shared_ptr<client_config> config_;
        std::string const host_;
        std::string const host_value_;
        uint16_t const port_;
        httplib::url::scheme const scheme_;

        std::atomic<bool> overall_timer_active_ { false };
        std::atomic<std::shared_ptr<httplib::detail::http_stream>> stream_;
    };
} // namespace httplib::client
