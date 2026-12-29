#include "server_impl.h"
#include "client/client_impl.h"
#include "httplib/client/client.hpp"
#include "httplib/client/client_pool.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "httplib/util/when_all.hpp"
#include "proxy_util.hpp"
#include "request_impl.hpp"
#include "response_impl.hpp"
#include "reverse_proxy_impl.h"
#include "router_handle.h"
#include "upstream_group.hpp"
#include "util/logging.hpp"
#include "ws_forward_impl.h"
#include <algorithm>
#include <boost/algorithm/string/join.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <cerrno>
#include <fstream>
#include <mutex>
#include <spdlog/spdlog.h>
#ifndef _WIN32
#include <sys/socket.h>
#endif

#ifdef HTTPLIB_ENABLED_SSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

namespace httplib::server
{
    namespace detail
    {
        static bool
        is_transient_accept_error(boost::system::error_code const& ec)
        {
            return ec == boost::system::errc::connection_aborted || ec == boost::system::errc::connection_reset
                   || ec == boost::system::errc::interrupted || ec == boost::system::errc::operation_would_block
                   || ec == boost::system::errc::resource_unavailable_try_again;
        }

        static void
        close_native_handle(tcp::socket::native_handle_type fd)
        {
#ifdef _WIN32
            ::closesocket(fd);
#else
            ::close(fd);
#endif
        }

        /// 反向代理内部连接池参数。
        ///
        /// 上游交换的时长由“数据是否还在流动”决定，而不是总耗时：默认的
        /// `timeout_policy::overall` 从建连起固定计时，到期即取消在途操作，流式 body
        /// （SSE、分块大文件、慢上传）必然在中途被截断。`step` 只要求相邻两次读/写之间
        /// 的停顿不超过 `timeout`，语义等价于 nginx 的 proxy_read_timeout /
        /// proxy_send_timeout：只要上游还在出数据就继续转发，真正卡死才断开。
        static client::pool_params
        make_proxy_pool_params()
        {
            client::pool_params params;
            params.timeout_policy = client::http_client::timeout_policy::step;
            params.timeout = std::chrono::seconds(60);
            return params;
        }

        static bool
        default_compress_content_type(std::string_view content_type)
        {
            return content_type.starts_with("text/") || content_type.starts_with("application/json")
                   || content_type.starts_with("application/javascript") || content_type.starts_with("application/xml")
                   || content_type.starts_with("application/xhtml+xml") || content_type.starts_with("image/svg+xml")
                   || content_type.starts_with("application/ld+json");
        }

        static runtime_config
        make_initial_config(std::shared_ptr<spdlog::logger> logger)
        {
            runtime_config cfg;
            cfg.logger = std::move(logger);
            cfg.compress = &default_compress_content_type;
            cfg.form_data = { .max_file_size = 10 * 1024 * 1024, .remove_uploaded_files = true };
            return cfg;
        }

        static std::string
        read_file_fast(fs::path const& path)
        {
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file)
            {
                throw std::runtime_error("Cannot open file: " + path.string());
            }

            std::streamsize size = file.tellg();
            file.seekg(0, std::ios::beg);

            std::string buffer(size, 0);
            if (!file.read(buffer.data(), size))
            {
                throw std::runtime_error("Failed to read file: " + path.string());
            }

            return buffer;
        }

    } // namespace detail

    http_server::impl::impl(net::any_io_executor const& ex)
        : default_logger_(httplib::detail::make_console_logger("httplib.server"))
        , config_(detail::make_initial_config(default_logger_))
        , executor_(ex)
        , timeout_scheduler_(std::make_shared<timeout_scheduler>(ex))
        , strand_(net::make_strand(executor_))
        , router_backend_(std::make_shared<router_impl>())
        , router_(sub_router::impl::make_root(router_backend_))
        , acceptor_(executor_)
        , stop_event_(strand_)
        , session_event_(strand_)
    {
        set_read_timeout(read_timeout());
    }

    http_server::impl::~impl() = default;

    void
    http_server::impl::listen(std::string_view host, uint16_t port)
    {
#ifdef HTTPLIB_ENABLED_SSL
        listen_impl(host, port, ssl_context_ ? listen_protocol::detect : listen_protocol::plain);
#else
        listen_impl(host, port, listen_protocol::plain);
#endif
    }

    void
    http_server::impl::listen_tls(std::string_view host, uint16_t port)
    {
#ifdef HTTPLIB_ENABLED_SSL
        if (!ssl_context_)
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
        listen_impl(host, port, listen_protocol::tls);
#else
        (void)host;
        (void)port;
        throw boost::system::system_error(
            boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
#endif
    }

    void
    http_server::impl::listen_impl(std::string_view host, uint16_t port, listen_protocol protocol)
    {
        tcp::resolver resolver(strand_);
        auto results = resolver.resolve(host, std::to_string(port));
        auto endp = tcp::endpoint(*results.begin());
        acceptor_.open(endp.protocol());
#ifndef _WIN32
        acceptor_.set_option(tcp::acceptor::reuse_address(true));
#endif
        acceptor_.bind(endp);
        acceptor_.listen(net::socket_base::max_listen_connections);

        boost::system::error_code ec;
        local_endpoint_ = acceptor_.local_endpoint(ec);
        protocol_ = protocol;
        LOG_INFO(get_logger(),
                 "Http Server Listen on: [{}:{}] ({} accept loops)",
                 local_endpoint_.address().to_string(),
                 local_endpoint_.port(),
                 acceptor_count_);
    }

    std::future<boost::system::error_code>
    http_server::impl::run()
    {
        return net::co_spawn(
            strand_,
            [self = shared_from_this(), this]() -> net::awaitable<boost::system::error_code>
            {
                boost::system::error_code ec;
                co_await async_run(ec);
                co_return ec;
            },
            boost::asio::use_future);
    }

    std::future<void>
    http_server::impl::stop()
    {
        return net::co_spawn(
            strand_,
            [self = shared_from_this(), this]() -> net::awaitable<void>
            {
                co_await async_stop();
                co_return;
            },
            boost::asio::use_future);
    }

    net::awaitable<void>
    http_server::impl::async_stop()
    {
        co_return co_await net::co_spawn(
            strand_,
            [self = shared_from_this(), this]() -> net::awaitable<void>
            {
                if (!running_)
                {
                    co_return;
                }
                boost::system::error_code ec;
                {
                    std::lock_guard lock(accept_mutex_);
                    acceptor_.cancel(ec);
                    acceptor_.close(ec);
                }

                std::vector<std::shared_ptr<session>> sessions;
                {
                    std::lock_guard lock(sessions_mutex_);
                    stopping_ = true;
                    sessions.reserve(sessions_.size());
                    for (auto& s : sessions_)
                    {
                        sessions.push_back(s.shared_from_this());
                    }
                }
                LOG_TRACE(get_logger(), "[server] stopping, {} sessions remaining", sessions.size());
                for (auto& s : sessions)
                {
                    s->abort();
                }

                // `async_run()` closes `stop_event_` on exit, so every caller observes
                // completion without polling.
                (void)co_await stop_event_.wait();
            },
            net::use_awaitable);
    }

    httplib::server::router&
    http_server::impl::router()
    {
        return router_;
    }

    router_impl&
    http_server::impl::router_backend()
    {
        return *router_backend_;
    }

    net::awaitable<void>
    http_server::impl::async_run(boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [self = shared_from_this(), &ec, this]() -> net::awaitable<void>
            {
                if (running_.exchange(true))
                {
                    ec = net::error::make_error_code(net::error::already_started);
                    co_return;
                }
                {
                    std::lock_guard lock(sessions_mutex_);
                    stopping_ = false;
                    sessions_.clear();
                }

                // 重新打开完成事件，使实例在 stop() 之后可再次运行。
                stop_event_.reset();
                session_event_.reset();
                timeout_scheduler_->start();

                // accept 循环跑在底层执行器上并行处理新连接；acceptor 成员调用由
                // accept_mutex_ 串行化。全部退出后不会再有新会话注册，再等待排空。
                std::vector<net::awaitable<boost::system::error_code>> ops;
                ops.reserve(acceptor_count_);
                for (std::size_t i = 0; i < acceptor_count_; ++i)
                {
                    ops.push_back(net::co_spawn(executor_, co_accept(), net::use_awaitable));
                }

                auto&& results = co_await util::when_all(std::move(ops));

                // Wait for every in-flight session to finish. `unlink_session()` notifies
                // `session_event_` when the last session leaves `sessions_`.
                for (;;)
                {
                    {
                        std::lock_guard lock(sessions_mutex_);
                        if (sessions_.empty())
                        {
                            break;
                        }
                    }
                    auto result = co_await session_event_.wait();
                    if (result != util::async_event::wait_result::notified)
                    {
                        break;
                    }
                }

                timeout_scheduler_->stop();
                router_backend_->reset();
                running_ = false;
                session_event_.close();
                stop_event_.close();
                for (auto const& ac_ec : results)
                {
                    // acceptor 被 cancel()/close() 时挂起的 async_accept 以
                    // operation_aborted 完成，这是正常停机路径，不算错误。
                    if (ac_ec && ac_ec != boost::asio::error::operation_aborted)
                    {
                        ec = ac_ec;
                        co_return;
                    }
                }
            },
            net::use_awaitable);
    }

    net::awaitable<boost::system::error_code>
    http_server::impl::co_accept()
    {
        boost::system::error_code ec;
        for (;;)
        {
            // 每条连接一个 strand：socket/stream 与 abort 都绑定到它，连接内串行执行。
            auto strand = net::make_strand(executor_);
            tcp::socket sock(strand);
            auto token = util::net_awaitable[ec];
            co_await net::async_initiate<decltype(token), void(boost::system::error_code)>(
                [this, &sock](auto handler)
                {
                    // 仅把 acceptor 的 async_accept 发起纳入锁内；等待与后续会话
                    // 初始化在底层执行器的多个线程上并行进行。
                    std::lock_guard lock(accept_mutex_);
                    acceptor_.async_accept(sock, std::move(handler));
                },
                token);
            if (ec)
            {
                if (ec == boost::system::errc::too_many_files_open
                    || ec == boost::system::errc::too_many_files_open_in_system)
                {
                    ec = {};
                    using namespace std::chrono_literals;
                    net::steady_timer retry_timer(co_await net::this_coro::executor);
                    retry_timer.expires_after(100ms);
                    co_await retry_timer.async_wait(util::net_awaitable[ec]);
                    if (!ec)
                    {
                        continue;
                    }
                }
                else if (detail::is_transient_accept_error(ec))
                {
                    // 单次 accept 失败不应永久减少接受循环；继续等待下一条连接。
                    LOG_TRACE(get_logger(), "accept transient error: {}", ec.message());
                    ec = {};
                    continue;
                }
                else if (ec != net::error::operation_aborted)
                {
                    LOG_ERROR(get_logger(), "accept failed: {}", ec.message());
                }
                break;
            }
            boost::system::error_code opt_ec;
            // 同步乐观写（session::try_write / try_write_header）依赖非阻塞 socket：
            // 否则发送缓冲满时会把驱动该连接的线程整个卡住。
            sock.non_blocking(true, opt_ec);
            sock.set_option(net::ip::tcp::no_delay(true), opt_ec);

            auto* logger = get_logger();
            boost::system::error_code ep_ec;
            auto remote_endp = sock.remote_endpoint(ep_ec);
            LOG_TRACE(logger, "accept new connection [{}:{}]", remote_endp.address().to_string(), remote_endp.port());

            // 会话注册与连接关闭分布在多个线程上，会话链表由 sessions_mutex_ 保护。
            // 注册在 co_spawn 之前完成，保证 async_run() 的 drain 一定能看到所有已接受会话；
            // 若停机已开始则丢弃该连接。
            auto conn = std::make_shared<session>(std::move(sock), shared_from_this());
            std::size_t total = 0;
            bool registered = false;
            {
                std::lock_guard lock(sessions_mutex_);
                if (!stopping_)
                {
                    sessions_.push_front(*conn);
                    total = sessions_.size();
                    registered = true;
                }
            }
            if (!registered)
            {
                break;
            }
            LOG_TRACE(logger, "[session] running, total={}", total);

            net::co_spawn(strand,
                          conn->run(),
                          [this, self = shared_from_this(), conn, remote_endp](std::exception_ptr e)
                          {
                              auto* logger = self->get_logger();
                              LOG_TRACE(logger,
                                        "close connection [{}:{}]",
                                        remote_endp.address().to_string(),
                                        remote_endp.port());

                              auto const remaining = self->unlink_session(*conn);
                              LOG_TRACE(logger, "[session] done, total={}", remaining);
                              if (!e)
                              {
                                  return;
                              }
                              try
                              {
                                  std::rethrow_exception(e);
                              }
                              catch (std::exception const& ex)
                              {
                                  LOG_ERROR(logger, "session::run() exception: {}", ex.what());
                              }
                              catch (...)
                              {
                                  LOG_ERROR(logger, "session::run() unknown exception");
                              }
                          });
        }
        LOG_TRACE(get_logger(), "async_accept: {}", ec.message());
        co_return ec;
    }

    std::size_t
    http_server::impl::unlink_session(session& s)
    {
        bool notify = false;
        std::size_t remaining = 0;
        {
            std::lock_guard lock(sessions_mutex_);
            if (s.sessions_hook_.is_linked())
            {
                sessions_.erase(sessions_.iterator_to(s));
                notify = sessions_.empty();
            }
            remaining = sessions_.size();
        }
        if (notify)
        {
            session_event_.notify_all();
        }
        return remaining;
    }

    void
    http_server::impl::set_read_timeout(std::chrono::steady_clock::duration const& dur)
    {
        read_timeout_.store(dur);
    }

    void
    http_server::impl::set_write_timeout(std::chrono::steady_clock::duration const& dur)
    {
        write_timeout_.store(dur);
    }

    void
    http_server::impl::set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur)
    {
        websocket_idle_timeout_.store(dur);
    }

    std::chrono::steady_clock::duration
    http_server::impl::websocket_idle_timeout() const
    {
        return websocket_idle_timeout_.load();
    }

    tcp::endpoint const&
    http_server::impl::local_endpoint() const
    {
        return local_endpoint_;
    }

    void
    http_server::impl::set_compress_content_types(http_server::compress_predicate predicate)
    {
        config_.update([&](runtime_config& cfg) {
            cfg.compress = predicate ? std::move(predicate) : &detail::default_compress_content_type;
        });
    }

    void
    http_server::impl::set_form_data_params(httplib::form_data::param const& params)
    {
        config_.update([&](runtime_config& cfg) { cfg.form_data = params; });
    }

    void
    http_server::impl::set_logger(std::shared_ptr<spdlog::logger> logger)
    {
        if (!logger)
        {
            logger = default_logger_;
        }
        config_.update([&](runtime_config& cfg) { cfg.logger = std::move(logger); });
    }

    void
    http_server::impl::use_ssl(net::const_buffer const& cert_file,
                               net::const_buffer const& key_file,
                               std::string passwd /*= {}*/)
    {
#ifdef HTTPLIB_ENABLED_SSL
        unsigned long ssl_options
            = ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::single_dh_use;

        auto ssl_ctx = std::make_shared<ssl::context>(ssl::context::sslv23);
        ssl_ctx->set_options(ssl_options);

        // 握手之外释放 SSL 内部读写缓冲，降低大量空闲 TLS 连接的常驻内存。
        SSL_CTX_set_mode(ssl_ctx->native_handle(), SSL_MODE_RELEASE_BUFFERS);
        // 开启服务端会话复用：会话缓存与 TLS 1.3 tickets 减少重复握手开销。
        SSL_CTX_set_session_cache_mode(ssl_ctx->native_handle(), SSL_SESS_CACHE_SERVER);
        SSL_CTX_sess_set_cache_size(ssl_ctx->native_handle(), 1024);
#if OPENSSL_VERSION_NUMBER >= 0x1010100fL
        SSL_CTX_set_num_tickets(ssl_ctx->native_handle(), 2);
#endif

        if (!passwd.empty())
        {
            ssl_ctx->set_password_callback(
                [pass = std::move(passwd)](auto, auto)
                {
                    if (pass.empty())
                    {
                        throw std::runtime_error("ssl password is empty!");
                    }
                    return pass;
                });
        }
        ssl_ctx->use_certificate(cert_file, ssl::context_base::pem);
        ssl_ctx->use_rsa_private_key(key_file, ssl::context::pem);

        ssl_context_ = std::move(ssl_ctx);
#else
        throw boost::system::system_error(
            boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
#endif
    }

    void
    http_server::impl::set_reverse_proxy(std::string_view location,
                                         std::string_view upstream_url,
                                         http_server::proxy_interceptor_factory factory)
    {
        set_reverse_proxy(location,
                          std::make_shared<detail::static_upstream_provider>(std::string(upstream_url)),
                          std::move(factory));
    }

    void
    http_server::impl::set_reverse_proxy(std::string_view location,
                                         std::vector<upstream_backend> backends,
                                         upstream_locator locator,
                                         http_server::proxy_interceptor_factory factory)
    {
        auto group = std::make_shared<upstream_group>(make_backends(backends), locator, shared_logger());
        set_reverse_proxy(location, group, std::move(factory));
    }

    void
    http_server::impl::set_reverse_proxy(std::string_view location,
                                         std::shared_ptr<upstream_provider> provider,
                                         http_server::proxy_interceptor_factory factory)
    {
        auto proxy_pool = std::make_shared<client::http_client_pool>(executor_, detail::make_proxy_pool_params());

        std::string prefix = detail::strip_proxy_prefix(location);

        router_.set_lazy_http_handler<http::method::get,
                                      http::method::head,
                                      http::method::post,
                                      http::method::put,
                                      http::method::patch,
                                      http::method::delete_,
                                      http::method::options>(
            location,
            [this,
             self = shared_from_this(),
             proxy_pool,
             prefix,
             provider = std::move(provider),
             factory = std::move(factory)](request& req, response& resp) -> net::awaitable<void>
            {
                detail::reverse_proxy_context ctx(proxy_pool, prefix, provider, factory, shared_logger());
                co_await ctx.run(req, resp);
            });
    }

    void
    http_server::impl::set_ws_forward(std::string_view location,
                                      std::string_view upstream_url,
                                      http_server::ws_interceptor_factory factory)
    {
        set_ws_forward(location,
                       std::make_shared<detail::static_upstream_provider>(std::string(upstream_url)),
                       std::move(factory));
    }

    void
    http_server::impl::set_ws_forward(std::string_view location,
                                      std::vector<upstream_backend> backends,
                                      upstream_locator locator,
                                      http_server::ws_interceptor_factory factory)
    {
        auto group = std::make_shared<upstream_group>(make_backends(backends), locator, shared_logger());
        set_ws_forward(location, group, std::move(factory));
    }

    void
    http_server::impl::set_ws_forward(std::string_view location,
                                      std::shared_ptr<upstream_provider> provider,
                                      http_server::ws_interceptor_factory factory)
    {
        std::string prefix = detail::strip_proxy_prefix(location);

        router_.set_ws_handler(
            location,
            [prefix, provider, factory, self = shared_from_this()](websocket_conn::weak_ptr wp) -> net::awaitable<void>
            {
                detail::ws_forward_context ctx(prefix, provider, factory, self);
                co_await ctx.run(wp);
            },
            [](websocket_conn::weak_ptr wp, websocket_message msg) -> net::awaitable<void>
            {
                co_await detail::ws_forward_context::send_to_upstream(wp, msg);
                co_return;
            },
            [](websocket_conn::weak_ptr wp, boost::system::error_code) -> net::awaitable<void>
            {
                co_await detail::ws_forward_context::close_upstream(wp);
                co_return;
            });
    }

    http_server::http_server(net::io_context& ioc) : http_server(net::any_io_executor(ioc.get_executor())) {}

    http_server::http_server(net::any_io_executor const& ex) : impl_(std::make_shared<impl>(ex)) {}

    http_server::~http_server()
    {
        // 契约：析构不等待停止完成（见 server.hpp）。等待会在两种情况下必然死锁：
        // 析构发生在 io 线程上时等待自己所在的 strand；io_context 已停转时停止
        // 协程永远不会执行。这里只发出请求，impl 由在途协程的 shared_ptr 维持。
        stop();
    }

    net::any_io_executor
    http_server::executor() const noexcept
    {
        return impl_->executor();
    }

    http_server&
    http_server::listen(std::string_view host, uint16_t port)
    {
        impl_->listen(host, port);
        return *this;
    }

    http_server&
    http_server::listen(uint16_t port)
    {
        return listen("0.0.0.0", port);
    }

    net::awaitable<void>
    http_server::async_run(boost::system::error_code& ec)
    {
        co_return co_await impl_->async_run(ec);
    }

    std::future<boost::system::error_code>
    http_server::run()
    {
        return impl_->run();
    }

    std::future<void>
    http_server::stop()
    {
        return impl_->stop();
    }
    httplib::server::router&
    http_server::router()
    {
        return impl_->router();
    }

    tcp::endpoint const&
    http_server::local_endpoint() const
    {
        return impl_->local_endpoint();
    }

    void
    http_server::set_read_timeout(std::chrono::steady_clock::duration const& dur)
    {
        impl_->set_read_timeout(dur);
    }

    void
    http_server::set_write_timeout(std::chrono::steady_clock::duration const& dur)
    {
        impl_->set_write_timeout(dur);
    }

    void
    http_server::set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur)
    {
        impl_->set_websocket_idle_timeout(dur);
    }

    std::chrono::steady_clock::duration
    http_server::read_timeout() const
    {
        return impl_->read_timeout();
    }

    std::chrono::steady_clock::duration
    http_server::write_timeout() const
    {
        return impl_->write_timeout();
    }

    std::chrono::steady_clock::duration
    http_server::websocket_idle_timeout() const
    {
        return impl_->websocket_idle_timeout();
    }

    std::shared_ptr<spdlog::logger>
    http_server::logger() const
    {
        return impl_->shared_logger();
    }
    void
    http_server::set_logger(std::shared_ptr<spdlog::logger> logger)
    {
        impl_->set_logger(std::move(logger));
    }

    void
    http_server::set_compress_content_types(compress_predicate predicate)
    {
        impl_->set_compress_content_types(std::move(predicate));
    }

    void
    http_server::set_form_data_config(httplib::form_data::param const& params)
    {
        impl_->set_form_data_params(params);
    }

    void
    http_server::set_header_limit(std::uint32_t limit)
    {
        impl_->set_header_limit(limit);
    }

    void
    http_server::set_body_limit(std::uint64_t limit)
    {
        impl_->set_body_limit(limit);
    }

    void
    http_server::set_trusted_proxies(std::vector<std::string> const& cidrs)
    {
        impl_->set_trusted_proxies(cidrs);
    }

    void
    http_server::impl::set_trusted_proxies(std::vector<std::string> const& cidrs)
    {
        // 空列表归一化成空指针：get_client_ip() 用它表示「不采信任何 XFF」，
        // 避免每个请求都带着一个空的可信集合到处传。
        if (cidrs.empty())
        {
            trusted_proxies_.reset();
        }
        else
        {
            trusted_proxies_ = std::make_shared<trusted_proxies>(cidrs);
        }
    }

    void
    http_server::set_reverse_proxy(std::string_view location, std::string_view url, proxy_interceptor_factory factory)
    {
        impl_->set_reverse_proxy(location, url, std::move(factory));
    }

    void
    http_server::set_reverse_proxy(std::string_view location,
                                   std::shared_ptr<upstream_provider> provider,
                                   proxy_interceptor_factory factory)
    {
        impl_->set_reverse_proxy(location, std::move(provider), std::move(factory));
    }

    void
    http_server::set_reverse_proxy(std::string_view location,
                                   std::vector<upstream_backend> backends,
                                   upstream_locator locator,
                                   proxy_interceptor_factory factory)
    {
        impl_->set_reverse_proxy(location, std::move(backends), locator, std::move(factory));
    }

    void
    http_server::set_ws_forward(std::string_view location, std::string_view url, ws_interceptor_factory factory)
    {
        impl_->set_ws_forward(location, url, std::move(factory));
    }

    void
    http_server::set_ws_forward(std::string_view location,
                                std::shared_ptr<upstream_provider> provider,
                                ws_interceptor_factory factory)
    {
        impl_->set_ws_forward(location, std::move(provider), std::move(factory));
    }

    void
    http_server::set_ws_forward(std::string_view location,
                                std::vector<upstream_backend> backends,
                                upstream_locator locator,
                                ws_interceptor_factory factory)
    {
        impl_->set_ws_forward(location, std::move(backends), locator, std::move(factory));
    }

    void
    http_server::set_ssl(std::span<char const> const& cert_file,
                         std::span<char const> const& key_file,
                         std::string passwd /*= {}*/)
    {
        impl_->use_ssl(cert_file, key_file, passwd);
    }

    void
    http_server::set_ssl_file(fs::path const& cert_file, fs::path const& key_file, std::string passwd /*= {}*/)
    {
        set_ssl(detail::read_file_fast(cert_file), detail::read_file_fast(key_file), passwd);
    }

    http_server&
    http_server::listen_tls(std::string_view host, uint16_t port)
    {
        impl_->listen_tls(host, port);
        return *this;
    }

    http_server&
    http_server::listen_tls(uint16_t port)
    {
        return listen_tls("0.0.0.0", port);
    }

    net::awaitable<void>
    http_server::async_stop()
    {
        co_return co_await impl_->async_stop();
    }
} // namespace httplib::server
