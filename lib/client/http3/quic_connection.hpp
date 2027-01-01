#pragma once
#include "client/core/config.hpp"
#include "httplib/forward.hpp"
#include "httplib/url/scheme.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/strand.hpp>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::client
{
    /**
     * @brief HTTP/3 客户端的 QUIC/UDP 传输连接（与 client_connection 同构）。
     *
     * 承载 host/port/scheme 元数据、惰性 UDP 建连（connected UDP socket）、关闭与
     * 存活查询；TLS/QUIC 握手与 HTTP/3 会话由 @ref http3_bridge 在本连接的 strand
     * 上驱动。与 @ref client_connection 暴露同一组端点方法，因此可传入泛化的
     * @ref client_frontend_base 作为共享连接。
     */
    class quic_connection : public std::enable_shared_from_this<quic_connection>
    {
      public:
        quic_connection(net::any_io_executor const& ex,
                        std::string_view host,
                        uint16_t port,
                        httplib::url::scheme s,
                        std::shared_ptr<client_config> config);

        quic_connection(quic_connection const&) = delete;
        quic_connection& operator=(quic_connection const&) = delete;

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

        /// 惰性建立 UDP 连接（已建立则复用）；QUIC/TLS 握手由桥接器完成。
        net::awaitable<void> co_connect(boost::system::error_code& ec);

        /**
         * @brief 切换到下一个解析端点并重建 UDP socket（Happy Eyeballs 简化版）。
         *
         * UDP connected socket 不会在 connect 阶段暴露不可达；首个 ICMP 端口不可达
         * 会以 @c connection_reset / @c connection_refused 形式浮现在随后的收发上。
         * 前端在收发遇到这两类错误时调用本方法轮转到下一个候选地址；没有更多
         * 候选或重建失败时返回 @c false，交由 QUIC 超时收尾。
         *
         * @return 是否成功切换并连接到下一个端点。
         */
        net::awaitable<bool> co_rotate_endpoint();

        /// 仅允许在 strand 上调用。
        net::strand<net::any_io_executor>& strand() noexcept;
        net::ip::udp::socket* socket() noexcept;
        net::ip::udp::endpoint const& remote_endpoint() const noexcept;
        void close_on_strand();

      private:
        net::strand<net::any_io_executor> strand_;
        std::shared_ptr<client_config> config_;
        std::string const host_;
        std::string const host_value_;
        uint16_t const port_;
        httplib::url::scheme const scheme_;

        std::unique_ptr<net::ip::udp::socket> socket_;
        net::ip::udp::endpoint remote_endpoint_;
        std::vector<net::ip::udp::endpoint> resolved_;
        std::size_t endpoint_index_ = 0;
        bool connected_ = false;

        /// 连接到指定端点（open + bind ephemeral + async_connect），仅 strand 上调用。
        net::awaitable<void> open_socket(net::ip::udp::endpoint const& remote, boost::system::error_code& ec);
    };
} // namespace httplib::client
