#include "quic_connection.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/use_future.hpp>
#include <spdlog/spdlog.h>

namespace httplib::client
{
    quic_connection::quic_connection(net::any_io_executor const& ex,
                                     std::string_view host,
                                     uint16_t port,
                                     httplib::url::scheme s,
                                     std::shared_ptr<client_config> config)
        : strand_(net::make_strand(ex))
        , config_(std::move(config))
        , host_(host)
        , host_value_(url::make_host_value(host, port, s))
        , port_(port)
        , scheme_(s)
    {
    }

    net::any_io_executor
    quic_connection::executor() const noexcept
    {
        return strand_;
    }

    std::shared_ptr<client_config> const&
    quic_connection::config() const noexcept
    {
        return config_;
    }

    std::string_view
    quic_connection::host() const noexcept
    {
        return host_;
    }

    std::string_view
    quic_connection::host_value() const noexcept
    {
        return host_value_;
    }

    uint16_t
    quic_connection::port() const noexcept
    {
        return port_;
    }

    httplib::url::scheme
    quic_connection::scheme() const noexcept
    {
        return scheme_;
    }

    bool
    quic_connection::is_open() const
    {
        return connected_ && socket_ && socket_->is_open();
    }

    net::awaitable<bool>
    quic_connection::async_is_alive() const
    {
        // UDP 无连接级存活探测：套接字仍打开即视为可复用，真正的断连由 QUIC
        // 空闲超时/握手失败在请求路径上暴露。
        co_return is_open();
    }

    net::awaitable<void>
    quic_connection::async_close()
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        close_on_strand();
    }

    std::future<void>
    quic_connection::close()
    {
        return net::co_spawn(
            strand_,
            [self = shared_from_this()]() -> net::awaitable<void>
            {
                co_await self->async_close();
                co_return;
            },
            net::use_future);
    }

    void
    quic_connection::apply_rate_limits() const
    {
        // QUIC 拥塞控制在 ngtcp2 内部；应用层字节限速第一版不支持。
    }

    net::awaitable<void>
    quic_connection::open_socket(net::ip::udp::endpoint const& remote, boost::system::error_code& ec)
    {
        ec.clear();
        auto sock = std::make_unique<net::ip::udp::socket>(strand_);
        boost::system::error_code open_ec;
        sock->open(remote.protocol(), open_ec);
        if (open_ec)
        {
            ec = open_ec;
            co_return;
        }
        boost::system::error_code bind_ec;
        sock->bind(net::ip::udp::endpoint(remote.protocol(), 0), bind_ec);
        if (bind_ec)
        {
            ec = bind_ec;
            co_return;
        }
        co_await sock->async_connect(remote, util::net_awaitable[ec]);
        if (ec)
        {
            co_return;
        }
        boost::system::error_code local_ec;
        (void)sock->local_endpoint(local_ec);
        remote_endpoint_ = remote;
        socket_ = std::move(sock);
        connected_ = true;
    }

    net::awaitable<void>
    quic_connection::co_connect(boost::system::error_code& ec)
    {
        ec.clear();
        if (is_open())
        {
            co_return;
        }
        close_on_strand();
        resolved_.clear();
        endpoint_index_ = 0;

        // 字面量地址不走解析，与 client_connection 的 TCP 路径保持一致。
        boost::system::error_code addr_ec;
        auto const literal = net::ip::make_address(host_, addr_ec);
        if (!addr_ec)
        {
            resolved_.push_back(net::ip::udp::endpoint(literal, port_));
        }
        else
        {
            ec.clear();
            net::ip::udp::resolver resolver(strand_);
            auto endpoints = co_await resolver.async_resolve(host_, std::to_string(port_), util::net_awaitable[ec]);
            if (ec)
            {
                config_->get_logger()->warn("quic resolve [{}] error {}",
                                            url::make_url_value(host_, port_, scheme_),
                                            ec.message());
                co_return;
            }
            resolved_.reserve(static_cast<std::size_t>(std::distance(endpoints.begin(), endpoints.end())));
            for (auto const& entry : endpoints)
            {
                resolved_.push_back(entry.endpoint());
            }
        }
        if (resolved_.empty())
        {
            ec = net::error::make_error_code(net::error::not_found);
            co_return;
        }
        co_await open_socket(resolved_.front(), ec);
        if (ec)
        {
            config_->get_logger()->warn("quic connect [{}] error {}",
                                        url::make_url_value(host_, port_, scheme_),
                                        ec.message());
        }
    }

    net::awaitable<bool>
    quic_connection::co_rotate_endpoint()
    {
        if (endpoint_index_ + 1 >= resolved_.size())
        {
            co_return false;
        }
        ++endpoint_index_;
        close_on_strand();
        boost::system::error_code ec;
        co_await open_socket(resolved_[endpoint_index_], ec);
        if (ec)
        {
            config_->get_logger()->warn("quic rotate [{}] error {}",
                                        url::make_url_value(host_, port_, scheme_),
                                        ec.message());
            co_return false;
        }
        co_return true;
    }

    net::strand<net::any_io_executor>&
    quic_connection::strand() noexcept
    {
        return strand_;
    }

    net::ip::udp::socket*
    quic_connection::socket() noexcept
    {
        return socket_.get();
    }

    net::ip::udp::endpoint const&
    quic_connection::remote_endpoint() const noexcept
    {
        return remote_endpoint_;
    }

    void
    quic_connection::close_on_strand()
    {
        connected_ = false;
        remote_endpoint_ = net::ip::udp::endpoint {};
        if (socket_)
        {
            boost::system::error_code ec;
            socket_->close(ec);
            socket_.reset();
        }
    }
} // namespace httplib::client
