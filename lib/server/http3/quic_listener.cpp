#include "quic_listener.hpp"
#include "http/http3_bridge.hpp"
#include "http3_session.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "server/server_impl.h"
#include "util/logging.hpp"
#include <array>
#include <boost/asio/error.hpp>
#include <vector>

namespace httplib::server
{
    namespace
    {
        bool
        is_transient_receive_error(boost::system::error_code const& ec) noexcept
        {
            // connection_reset/refused：Windows 上 UDP socket 收到 ICMP 端口不可达后的
            // WSAECONNRESET/ECONNREFUSED，属于瞬时的对端不可达，交由 QUIC 超时收尾。
            return ec == boost::system::errc::connection_aborted || ec == boost::system::errc::connection_reset
                   || ec == boost::system::errc::connection_refused || ec == boost::system::errc::interrupted
                   || ec == boost::system::errc::operation_would_block
                   || ec == boost::system::errc::resource_unavailable_try_again;
        }
    } // namespace

    quic_listener::quic_listener(net::ip::udp::socket socket, http_server::impl* impl, std::size_t core_index)
        : socket_(std::make_shared<net::ip::udp::socket>(std::move(socket)))
        , impl_(impl)
        , core_index_(core_index)
    {
    }

    quic_listener::~quic_listener() = default;

    void
    quic_listener::bind_cid(std::string_view cid, std::weak_ptr<http3_session> session)
    {
        if (stopped_ || cid.empty())
        {
            return;
        }
        cid_map_[std::string(cid)] = std::move(session);
    }

    void
    quic_listener::unbind_cid(std::string_view cid)
    {
        if (cid.empty())
        {
            return;
        }
        cid_map_.erase(std::string(cid));
    }

    void
    quic_listener::send_to(net::ip::udp::endpoint const& remote, unsigned char const* data, std::size_t len)
    {
        if (stopped_ || !socket_ || !socket_->is_open() || data == nullptr || len == 0)
        {
            return;
        }
        // 异步发送的数据缓冲必须活到完成回调；QUIC 容忍数据报重排，无需串行等待。
        auto buf = std::make_shared<std::vector<unsigned char>>(data, data + len);
        socket_->async_send_to(net::buffer(*buf),
                               remote,
                               [buf](boost::system::error_code const&, std::size_t) { (void)buf; });
    }

    void
    quic_listener::stop()
    {
        if (stopped_)
        {
            return;
        }
        stopped_ = true;
        cid_map_.clear();
        if (socket_)
        {
            boost::system::error_code ec;
            socket_->cancel(ec);
            socket_->close(ec);
        }
    }

    void
    quic_listener::prune_expired()
    {
        for (auto it = cid_map_.begin(); it != cid_map_.end();)
        {
            if (it->second.expired())
            {
                it = cid_map_.erase(it);
            }
            else
            {
                ++it;
            }
        }
        prune_threshold_ = cid_map_.empty() ? 64 : cid_map_.size() * 2;
    }

    void
    quic_listener::handle_datagram(unsigned char const* data, std::size_t len, net::ip::udp::endpoint const& remote)
    {
        if (!impl_ || len == 0)
        {
            return;
        }
        if (cid_map_.size() > prune_threshold_)
        {
            prune_expired();
        }
        auto const dcid = httplib::http::http3_bridge::datagram_dcid(data, len);
        if (dcid.empty())
        {
            return;
        }
        if (auto it = cid_map_.find(dcid); it != cid_map_.end())
        {
            if (auto session = it->second.lock())
            {
                session->receive_packet(data, len);
                return;
            }
            cid_map_.erase(it);
        }
        if (!httplib::http::http3_bridge::is_acceptable_initial(data, len))
        {
            return;
        }
        std::vector<unsigned char> packet_out;
        if (httplib::http::http3_bridge::needs_retry(data, len))
        {
            // 无 Retry token：按 RFC 9114 地址验证流程回 Retry 包，不创建会话。
            if (httplib::http::http3_bridge::write_retry(packet_out, data, len, remote.data(), remote.size()))
            {
                send_to(remote, packet_out.data(), packet_out.size());
            }
            return;
        }
        std::vector<unsigned char> odcid;
        if (!httplib::http::http3_bridge::verify_retry(odcid, data, len, remote.data(), remote.size()))
        {
            // token 无效/过期：发无状态连接关闭，避免客户端带着坏 token 无限重试。
            if (httplib::http::http3_bridge::write_stateless_connection_close(packet_out, data, len))
            {
                send_to(remote, packet_out.data(), packet_out.size());
            }
            return;
        }
        if (impl_->workers_.core(core_index_).stopping)
        {
            return;
        }
        boost::system::error_code ec;
        auto const local = socket_->local_endpoint(ec);
        if (ec)
        {
            return;
        }
        std::vector<unsigned char> initial(data, data + len);
        auto session = std::make_shared<http3_session>(impl_->shared_from_this(),
                                                       core_index_,
                                                       shared_from_this(),
                                                       std::move(initial),
                                                       std::move(odcid),
                                                       local,
                                                       remote);
        if (!session->initialized())
        {
            return;
        }
        if (!session->start())
        {
            return;
        }
        impl_->install_udp_session(session, tcp::endpoint(remote.address(), remote.port()));
    }

    net::awaitable<boost::system::error_code>
    quic_listener::run()
    {
        auto self = shared_from_this();
        std::array<unsigned char, 65536> buffer {};
        boost::system::error_code err;
        for (;;)
        {
            if (stopped_ || !socket_ || !socket_->is_open())
            {
                co_return net::error::make_error_code(net::error::operation_aborted);
            }
            net::ip::udp::endpoint remote;
            err.clear();
            auto const n = co_await socket_->async_receive_from(net::buffer(buffer), remote, util::net_awaitable[err]);
            if (err)
            {
                if (err == net::error::operation_aborted)
                {
                    co_return err;
                }
                if (is_transient_receive_error(err))
                {
                    LOG_TRACE(impl_->get_logger(), "udp receive transient error: {}", err.message());
                    continue;
                }
                LOG_ERROR(impl_->get_logger(), "udp receive failed: {}", err.message());
                co_return err;
            }
            if (n != 0)
            {
                handle_datagram(buffer.data(), n, remote);
            }
        }
    }
} // namespace httplib::server
