#include "http1_frontend.hpp"
#include "http1_exchange.hpp"
#include "httplib/client/error.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/error_code.hpp>
#include <limits>
#include <spdlog/spdlog.h>
#include <string>

namespace httplib::client
{
    http1_frontend::http1_frontend(net::any_io_executor const& ex,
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
    http1_frontend::executor() const noexcept
    {
        return strand_;
    }

    std::shared_ptr<client_config> const&
    http1_frontend::config() const noexcept
    {
        return config_;
    }

    std::string_view
    http1_frontend::host() const noexcept
    {
        return host_;
    }

    std::string_view
    http1_frontend::host_value() const noexcept
    {
        return host_value_;
    }

    uint16_t
    http1_frontend::port() const noexcept
    {
        return port_;
    }

    httplib::url::scheme
    http1_frontend::scheme() const noexcept
    {
        return scheme_;
    }

    bool
    http1_frontend::is_open() const
    {
        auto s = stream_.load();
        return s && s->is_open();
    }

    bool
    http1_frontend::has_active_session() const
    {
        // 只要还有一个 writer 活着，连接就不能回池：它在任意时刻都可能开始新的请求。
        // 这是对象寿命约束，不是“是否有请求在途”——writer 空闲也算占用。
        if (live_writers_.load() != 0)
        {
            return true;
        }
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        return !read_impl_.expired() || !write_impl_.expired();
    }

    net::awaitable<bool>
    http1_frontend::async_is_alive() const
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
    http1_frontend::async_close()
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        close_on_strand();
    }

    std::future<void>
    http1_frontend::close()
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
    http1_frontend::apply_rate_limits() const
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
    http1_frontend::add_writer() noexcept
    {
        ++live_writers_;
    }

    void
    http1_frontend::remove_writer() noexcept
    {
        --live_writers_;
    }

    net::awaitable<std::shared_ptr<client_exchange>>
    http1_frontend::begin_exchange(std::shared_ptr<void> writer_token, boost::system::error_code& ec)
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        ec.clear();

        auto exchange = std::make_shared<http1_exchange>(shared_from_this());
        {
            std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
            if (!read_impl_.expired() || !write_impl_.expired())
            {
                ec = make_error_code(error::already_in_use);
                co_return nullptr;
            }
            // 清掉已过期槽位残留的身份裸指针，避免地址复用造成误匹配。
            read_impl_.reset();
            read_token_ptr_ = nullptr;
            write_impl_.reset();
            write_token_ptr_ = nullptr;

            auto token = writer_token ? std::move(writer_token) : std::static_pointer_cast<void>(exchange);
            write_impl_ = token;
            write_token_ptr_ = token.get();
            exchange->write_token_.store(token.get());
        }
        co_return exchange;
    }

    net::awaitable<void>
    http1_frontend::co_connect(boost::system::error_code& ec)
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

    void
    http1_frontend::begin_io()
    {
        auto s = stream_.load();
        if (!s)
        {
            return;
        }
        switch (config_->timeout_policy.load())
        {
            case httplib::client::http_client::timeout_policy::overall:
            {
                if (!overall_timer_active_.load())
                {
                    s->expires_after(config_->timeout.load());
                    overall_timer_active_.store(true);
                }
            }
            break;
            case httplib::client::http_client::timeout_policy::step:
                s->expires_after(config_->timeout.load());
                break;
            case httplib::client::http_client::timeout_policy::never:
                s->expires_never();
                break;
            default:
                break;
        }
    }

    void
    http1_frontend::end_io()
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
    http1_frontend::finish_io()
    {
        overall_timer_active_.store(false);
        if (auto s = stream_.load())
        {
            s->expires_never();
        }
    }

    void
    http1_frontend::close_on_strand()
    {
        resolver_.cancel();
        if (auto s = stream_.exchange(nullptr); s)
        {
            boost::system::error_code ec;
            s->close(ec);
        }
    }

    void
    http1_frontend::release_write_slot(void const* token) noexcept
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (token && token == write_token_ptr_)
        {
            write_impl_.reset();
            write_token_ptr_ = nullptr;
        }
    }

    void
    http1_frontend::release_read_slot(void const* token) noexcept
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (token && token == read_token_ptr_)
        {
            read_impl_.reset();
            read_token_ptr_ = nullptr;
        }
    }

    void
    http1_frontend::attach_response_slot(void const* write_token, std::shared_ptr<void> const& response_token)
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (write_token && write_token == write_token_ptr_)
        {
            write_impl_.reset();
            write_token_ptr_ = nullptr;
        }
        read_impl_ = response_token;
        read_token_ptr_ = response_token.get();
    }

    void
    http1_frontend::cancel_exchange(void const* write_token, void const* read_token) noexcept
    {
        std::shared_ptr<httplib::detail::http_stream> s;
        bool matched = false;
        {
            std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
            if (write_token && write_token == write_token_ptr_)
            {
                write_impl_.reset();
                write_token_ptr_ = nullptr;
                matched = true;
            }
            if (read_token && read_token == read_token_ptr_)
            {
                read_impl_.reset();
                read_token_ptr_ = nullptr;
                matched = true;
            }
            if (!matched)
            {
                return;
            }
            s = stream_.exchange(nullptr);
        }

        try
        {
            auto self = shared_from_this();
            net::post(strand_,
                      [self, s]()
                      {
                          self->resolver_.cancel();
                          if (s)
                          {
                              boost::system::error_code ec;
                              s->close(ec);
                          }
                      });
        }
        catch (...)
        {
            if (s)
            {
                boost::system::error_code ec;
                s->close(ec);
            }
        }
    }
} // namespace httplib::client
