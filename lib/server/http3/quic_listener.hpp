#pragma once
#include "httplib/forward.hpp"
#include "httplib/server/server.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/udp.hpp>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace httplib::server
{
    class http3_session;

    /**
     * @brief 每核的 QUIC UDP 监听与数据报路由。
     *
     * 持有绑定到监听端口的 UDP 套接字，按目标连接 ID 把数据报分发给已登记的
     * @ref http3_session；未命中且是可接受 Initial 时创建新会话并交给
     * http_server::impl 登记。所有方法（除构造与析构）仅在所属核线程调用。
     */
    class quic_listener : public std::enable_shared_from_this<quic_listener>
    {
      public:
        quic_listener(net::ip::udp::socket socket, http_server::impl* impl, std::size_t core_index);
        ~quic_listener();

        quic_listener(quic_listener const&) = delete;
        quic_listener& operator=(quic_listener const&) = delete;

        std::size_t
        core_index() const noexcept
        {
            return core_index_;
        }

        /// 登记一个本端连接 ID 到会话的路由（弱引用，不延长会话生命周期）。
        void bind_cid(std::string_view cid, std::weak_ptr<http3_session> session);
        /// 摘除连接 ID 路由。
        void unbind_cid(std::string_view cid);
        /// 向对端发送一个 UDP 数据报（异步发送，内部复制数据）。
        void send_to(net::ip::udp::endpoint const& remote, unsigned char const* data, std::size_t len);
        /// 停止监听并关闭套接字（仅所属核线程调用）；挂起的接收以 operation_aborted 结束。
        void stop();
        /// 驱动接收循环直到停止或致命错误；返回退出原因。
        net::awaitable<boost::system::error_code> run();

      private:
        void handle_datagram(unsigned char const* data, std::size_t len, net::ip::udp::endpoint const& remote);
        void prune_expired();

        std::shared_ptr<net::ip::udp::socket> socket_;
        http_server::impl* impl_ = nullptr;
        std::size_t core_index_ = 0;
        std::unordered_map<std::string, std::weak_ptr<http3_session>> cid_map_;
        std::size_t prune_threshold_ = 64;
        bool stopped_ = false;
    };
} // namespace httplib::server
