#include "proxy_client_impl.h"
#include "http/error.h"
#include "http/response_parser.h"
#include "http/serializer.h"
#include "httplib/client/error.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "stream/read_buffer.hpp"
#include "stream/http_stream.hpp"
#include "util/logging.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <spdlog/spdlog.h>

namespace httplib::client
{

    proxy_client::impl::impl(net::any_io_executor const& ex, std::string_view host, uint16_t port, url::scheme s)
        : strand_(net::make_strand(ex))
        , resolver_(strand_)
        , host_(host)
        , port_(port)
        , scheme_(s)
        , httplib::detail::logger("httplib.proxy_client")
    {
    }

    net::awaitable<void>
    proxy_client::impl::async_connect(std::string_view target,
                                      httplib::headers const& headers,
                                      boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                if (is_open())
                {
                    ec = boost::system::error_code {};
                    get_logger()->warn("proxy connect ignored: already connected to {}:{}, target {} ignored (close "
                                       "first to reconnect)",
                                       host_,
                                       port_,
                                       target);
                    co_return;
                }
                http_status_.store(httplib::http::status::unknown, std::memory_order_relaxed);
                get_logger()->trace("connecting proxy {}:{} -> {}", host_, port_, target);

                // 取一致快照再读：setter 可能正从另一个线程改这两项。快照持有
                // shared_ptr，create() 期间底层缓冲区一定存活。
                auto ca = ca_cert_.load();
                auto verify = verify_ssl_.load();
                auto ca_view = ca ? std::string_view(*ca) : std::string_view {};

                auto stream_result = httplib::detail::http_stream::create(strand_,
                                                                          host_,
                                                                          scheme_ == url::scheme::tls,
                                                                          verify,
                                                                          ca_view);
                if (!stream_result)
                {
                    ec = stream_result.error();
                    get_logger()->error("proxy connect failed {}:{}: {}", host_, port_, ec.message());
                    co_return;
                }
                auto stream = std::make_shared<httplib::detail::http_stream>(std::move(*stream_result));

                auto endpoints
                    = co_await resolver_.async_resolve(host_, std::to_string(port_), util::net_awaitable[ec]);
                if (ec)
                {
                    get_logger()->error("proxy connect failed {}:{}: {}", host_, port_, ec.message());
                    co_return;
                }

                co_await stream->async_connect(endpoints, ec);
                if (ec)
                {
                    get_logger()->error("proxy connect failed {}:{}: {}", host_, port_, ec.message());
                    co_return;
                }

                httplib::http::request_message req;
                req.method(httplib::http::method::connect);
                req.target(target);
                req.version(11);
                req.set(httplib::http::field::host, target);
                for (auto const& h : headers.fields())
                {
                    req.set(h.name_string(), h.value());
                }

                httplib::http::request_serializer ser(req);
                co_await httplib::http::async_write_request_header(*stream, ser, ec);
                if (ec)
                {
                    get_logger()->error("proxy write CONNECT failed {}:{}: {}", host_, port_, ec.message());
                    co_return;
                }

                httplib::detail::fixed_read_buffer resp_buf;
                httplib::http::response_parser parser;
                for (;;)
                {
                    if (resp_buf.size() > 0)
                    {
                        auto const data = static_cast<char const*>(resp_buf.data().data());
                        auto const n = parser.feed_head(data, resp_buf.size(), ec);
                        resp_buf.consume(n);
                        if (ec || parser.is_header_done())
                        {
                            break;
                        }
                    }
                    auto mb = resp_buf.prepare(httplib::detail::fixed_read_buffer::capacity_value);
                    if (mb.size() == 0)
                    {
                        ec = make_error_code(httplib::http::error::buffer_overflow);
                        break;
                    }
                    auto const n = co_await stream->async_read_some(mb, util::net_awaitable[ec]);
                    if (ec)
                    {
                        break;
                    }
                    if (n == 0)
                    {
                        ec = make_error_code(httplib::http::error::end_of_stream);
                        break;
                    }
                    resp_buf.commit(n);
                }
                if (ec)
                {
                    get_logger()->error("proxy read CONNECT response failed {}:{}: {}", host_, port_, ec.message());
                    co_return;
                }

                auto const status = parser.get().result_int();
                http_status_.store(parser.get().result(), std::memory_order_relaxed);
                if (status < 200 || status >= 300)
                {
                    ec = make_error_code(error::http_status);
                    get_logger()->error("proxy CONNECT rejected {}:{}: status={}", host_, port_, status);
                    co_return;
                }

                stream_.store(stream);
                get_logger()->trace("proxy connected {}:{} -> {}", host_, port_, target);
                ec = {};
            },
            net::use_awaitable);
    }

    net::awaitable<std::size_t>
    proxy_client::impl::async_read_some(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<std::size_t>
            {
                auto s = get_stream(ec);
                if (ec)
                {
                    co_return 0;
                }
                auto n = co_await s->async_read_some(buffer, util::net_awaitable[ec]);
                if (ec)
                {
                    // 读失败后隧道已不可用：立刻关闭，否则底层 fd/SSL 对象会被一直占着，
                    // 下次 get_stream() 只能报 not_initialized。
                    co_await async_close();
                }
                co_return n;
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    proxy_client::impl::async_write(net::const_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                auto s = get_stream(ec);
                if (ec)
                {
                    co_return;
                }
                co_await net::async_write(*s, buffer, util::net_awaitable[ec]);
                if (ec)
                {
                    co_await async_close();
                }
            },
            net::use_awaitable);
    }

    std::future<void>
    proxy_client::impl::close()
    {
        return net::co_spawn(
            strand_,
            [this, self = shared_from_this()]() -> net::awaitable<void>
            {
                co_await async_close();
                co_return;
            },
            net::use_future);
    }

    bool
    proxy_client::impl::is_open() const noexcept
    {
        auto s = stream_.load();
        return s && s->is_open();
    }

    net::awaitable<void>
    proxy_client::impl::async_close()
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        if (auto s = stream_.exchange(nullptr); s)
        {
            boost::system::error_code ec;
            s->close(ec);
        }
    }

    std::shared_ptr<httplib::detail::http_stream>
    proxy_client::impl::get_stream(boost::system::error_code& ec) const
    {
        if (auto s = stream_.load(); s && s->is_open())
        {
            ec = {};
            return s;
        }
        ec = make_error_code(error::not_initialized);
        return nullptr;
    }

    proxy_client::proxy_client(net::io_context& ex,
                               std::string_view host,
                               uint16_t port,
                               url::scheme s /*= url::scheme::plain*/)
        : proxy_client(ex.get_executor(), host, port, s)
    {
    }

    proxy_client::proxy_client(net::any_io_executor const& ex,
                               std::string_view host,
                               uint16_t port,
                               url::scheme s /*= url::scheme::plain*/)
        : impl_(std::make_shared<proxy_client::impl>(ex, host, port, s))
    {
    }

    proxy_client::~proxy_client()
    {
        if (impl_)
        {
            impl_->close();
        }
    }

    net::awaitable<void>
    proxy_client::async_connect(std::string_view target, httplib::headers const& headers, boost::system::error_code& ec)
    {
        co_return co_await impl_->async_connect(target, headers, ec);
    }

    net::awaitable<std::size_t>
    proxy_client::async_read_some(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await impl_->async_read_some(buffer, ec);
    }

    net::awaitable<void>
    proxy_client::async_write(net::const_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await impl_->async_write(buffer, ec);
    }

    std::future<void>
    proxy_client::close()
    {
        return impl_->close();
    }

    bool
    proxy_client::is_open() const noexcept
    {
        return impl_->is_open();
    }

    httplib::http::status
    proxy_client::http_status() const
    {
        return impl_->http_status();
    }

    std::shared_ptr<spdlog::logger>
    proxy_client::logger() const
    {
        return impl_->get_logger();
    }

    void
    proxy_client::set_logger(std::shared_ptr<spdlog::logger> logger)
    {
        impl_->set_logger(std::move(logger));
    }

    void
    proxy_client::set_verify_ssl(bool verify)
    {
        impl_->set_verify_ssl(verify);
    }

    void
    proxy_client::set_ca_cert(std::string_view cert)
    {
        impl_->set_ca_cert(cert);
    }

    net::awaitable<void>
    proxy_client::async_close()
    {
        co_return co_await impl_->async_close();
    }

} // namespace httplib::client
