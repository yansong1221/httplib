#include "client/core/connection.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "stream/http_stream.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/use_future.hpp>
#include <limits>
#include <spdlog/spdlog.h>

namespace httplib::client
{
    client_connection::client_connection(net::any_io_executor const& ex,
                                         std::string_view host,
                                         uint16_t port,
                                         httplib::url::scheme s,
                                         std::shared_ptr<client_config> config)
        : strand_(net::make_strand(ex))
        , resolver_(strand_)
        , config_(std::move(config))
        , host_(host)
        , host_value_(url::make_host_value(host, port, s))
        , port_(port)
        , scheme_(s)
    {
    }

    net::any_io_executor
    client_connection::executor() const noexcept
    {
        return strand_;
    }

    std::shared_ptr<client_config> const&
    client_connection::config() const noexcept
    {
        return config_;
    }

    std::string_view
    client_connection::host() const noexcept
    {
        return host_;
    }

    std::string_view
    client_connection::host_value() const noexcept
    {
        return host_value_;
    }

    uint16_t
    client_connection::port() const noexcept
    {
        return port_;
    }

    httplib::url::scheme
    client_connection::scheme() const noexcept
    {
        return scheme_;
    }

    bool
    client_connection::is_open() const
    {
        auto s = stream_.load();
        return s && s->is_open();
    }

    net::awaitable<bool>
    client_connection::async_is_alive() const
    {
        co_await net::dispatch(strand_, net::use_awaitable);

        auto s = stream_.load();
        if (!s || !s->is_open())
        {
            co_return false;
        }
        boost::system::error_code ec;
        co_return s->is_peer_alive(ec);
    }

    net::awaitable<void>
    client_connection::async_close()
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        close_on_strand();
    }

    std::future<void>
    client_connection::close()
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
    client_connection::apply_rate_limits() const
    {
        if (auto s = stream_.load(); s)
        {
            auto config = config_;
            net::dispatch(strand_,
                          [config, s]()
                          {
                              auto to_limit = [](std::uint64_t bytes_per_second) -> std::size_t
                              {
                                  return bytes_per_second == 0 ? (std::numeric_limits<std::size_t>::max)()
                                                               : static_cast<std::size_t>(bytes_per_second);
                              };
                              s->rate_policy().read_limit(to_limit(config->download_rate_limit.load()));
                              s->rate_policy().write_limit(to_limit(config->upload_rate_limit.load()));
                          });
        }
    }

    void
    client_connection::begin_io()
    {
        auto s = stream_.load();
        if (!s)
        {
            return;
        }
        switch (config_->timeout_policy.load())
        {
            case http_client::timeout_policy::overall:
            {
                if (!overall_timer_active_.load())
                {
                    s->expires_after(config_->timeout.load());
                    overall_timer_active_.store(true);
                }
            }
            break;
            case http_client::timeout_policy::step:
                s->expires_after(config_->timeout.load());
                break;
            case http_client::timeout_policy::never:
                s->expires_never();
                break;
            default:
                break;
        }
    }

    void
    client_connection::end_io()
    {
        switch (config_->timeout_policy.load())
        {
            case http_client::timeout_policy::step:
            case http_client::timeout_policy::never:
                finish_io();
                break;
            default:
                break;
        }
    }

    void
    client_connection::finish_io()
    {
        overall_timer_active_.store(false);
        if (auto s = stream_.load())
        {
            s->expires_never();
        }
    }

    net::awaitable<void>
    client_connection::co_connect(boost::system::error_code& ec, std::span<std::string_view const> alpn)
    {
        finish_io();
        begin_io();

        if (!is_open() || !co_await async_is_alive())
        {
            co_await async_close();

            auto ca_cert = config_->ca_cert.load();
            auto stream_result
                = httplib::detail::http_stream::create(strand_,
                                                       host_,
                                                       scheme_ == url::scheme::tls,
                                                       config_->verify_ssl.load(),
                                                       ca_cert ? std::string_view(*ca_cert) : std::string_view {});
            if (!stream_result)
            {
                ec = stream_result.error();
                co_return;
            }
            auto s = std::make_shared<httplib::detail::http_stream>(std::move(*stream_result));
            if (!alpn.empty())
            {
                auto alpn_ec = s->set_alpn_protocols(alpn);
                if (alpn_ec)
                {
                    boost::system::error_code ignored;
                    s->close(ignored);
                    ec = alpn_ec;
                    co_return;
                }
            }
            stream_.store(s);

            apply_rate_limits();

            boost::system::error_code addr_ec;
            auto addr = net::ip::make_address(host_, addr_ec);
            if (!addr_ec)
            {
                co_await s->async_connect(tcp::endpoint(addr, port_), ec);
            }
            else
            {
                auto endpoints
                    = co_await resolver_.async_resolve(host_, std::to_string(port_), util::net_awaitable[ec]);
                if (!ec)
                {
                    co_await s->async_connect(endpoints, ec);
                }
            }
            if (ec)
            {
                config_->get_logger()->warn("connect [{}] error {}",
                                            url::make_url_value(host_, port_, scheme_),
                                            ec.message());
                co_await async_close();
                co_return;
            }
        }
        end_io();
    }

    net::strand<net::any_io_executor>&
    client_connection::strand() noexcept
    {
        return strand_;
    }

    std::shared_ptr<httplib::detail::http_stream>
    client_connection::stream() const noexcept
    {
        return stream_.load();
    }

    void
    client_connection::close_on_strand()
    {
        resolver_.cancel();
        if (auto s = stream_.exchange(nullptr); s)
        {
            boost::system::error_code ec;
            s->close(ec);
        }
    }

    std::shared_ptr<httplib::detail::http_stream>
    client_connection::detach_stream() noexcept
    {
        return stream_.exchange(nullptr);
    }

    void
    client_connection::close_detached_on_strand(std::shared_ptr<httplib::detail::http_stream> const& s)
    {
        resolver_.cancel();
        if (s)
        {
            boost::system::error_code ec;
            s->close(ec);
        }
    }
} // namespace httplib::client
