#include "server_impl.h"
#include "client/client_impl.h"
#include "httplib/client/client.hpp"
#include "httplib/client/client_pool.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "proxy_util.hpp"
#include "request_impl.hpp"
#include "response_impl.hpp"
#include "reverse_proxy_impl.h"
#include "router_handle.h"
#include "upstream_group.hpp"
#include "util/logging.hpp"
#include "ws_forward_impl.h"
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <fstream>
#include <thread>

#ifdef HTTPLIB_ENABLED_SSL
#include "beast_alias.hpp"
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif
#ifndef _WIN32
#include <sched.h>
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

        /// 探测当前进程可用的 CPU 数：取 affinity、cgroup 配额与硬件线程数的最小值。
        static std::size_t
        available_cpu_count()
        {
            std::size_t count = std::thread::hardware_concurrency();
            if (count == 0)
            {
                count = 1;
            }
#ifndef _WIN32
            cpu_set_t set;
            CPU_ZERO(&set);
            if (::sched_getaffinity(0, sizeof(set), &set) == 0)
            {
                auto const affinity = static_cast<std::size_t>(CPU_COUNT(&set));
                if (affinity > 0)
                {
                    count = std::min(count, affinity);
                }
            }
            // cgroup v2：cpu.max 为 "quota period"，quota 为 max 表示不限。
            if (std::ifstream max_file("/sys/fs/cgroup/cpu.max"); max_file)
            {
                std::string quota;
                long long period = 0;
                if (max_file >> quota >> period && quota != "max" && period > 0)
                {
                    auto const quota_value = std::stoll(quota);
                    if (quota_value > 0)
                    {
                        count = std::min(count,
                                         static_cast<std::size_t>((quota_value + period - 1) / period));
                    }
                }
            }
            else if (std::ifstream quota_file("/sys/fs/cgroup/cpu/cpu.cfs_quota_us"); quota_file)
            {
                long long quota = -1;
                long long period = 0;
                if (quota_file >> quota && quota > 0)
                {
                    if (std::ifstream period_file("/sys/fs/cgroup/cpu/cpu.cfs_period_us");
                        period_file && (period_file >> period) && period > 0)
                    {
                        count = std::min(count,
                                         static_cast<std::size_t>((quota + period - 1) / period));
                    }
                }
            }
#endif
            return std::max<std::size_t>(count, 1);
        }

        static std::size_t
        resolve_io_threads(std::size_t io_threads)
        {
            return io_threads == 0 ? available_cpu_count() : io_threads;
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

    std::vector<std::shared_ptr<http_server::impl::core_state>>
    http_server::impl::make_cores(std::size_t io_threads)
    {
        std::vector<std::shared_ptr<core_state>> cores;
        cores.reserve(io_threads);
        for (std::size_t i = 0; i < io_threads; ++i)
        {
            cores.push_back(std::make_shared<core_state>(i));
        }
        return cores;
    }

    http_server::impl::impl(std::size_t io_threads)
        : default_logger_(httplib::detail::make_console_logger("httplib.server"))
        , config_(detail::make_initial_config(default_logger_))
        , accept_(std::make_shared<accept_state>())
        , cores_(make_cores(detail::resolve_io_threads(io_threads)))
        , strand_(net::make_strand(cores_.front()->executor))
        , router_backend_(std::make_shared<router_impl>())
        , router_(sub_router::impl::make_root(router_backend_))
        , stop_event_(strand_)
        , session_event_(strand_)
    {
    }

    http_server::impl::~impl()
    {
        // 停止 accept 与全部 worker 的 io_context，令线程退出；线程函数只捕获
        // 各自的共享状态，因此即使析构发生在某个 io 线程上，对应的 io_context
        // 也会存活到 run() 退出后才释放。
        auto const self = std::this_thread::get_id();
        auto stop_thread = [&](std::thread& t) {
            if (!t.joinable())
            {
                return;
            }
            if (t.get_id() == self)
            {
                t.detach();
            }
            else
            {
                t.join();
            }
        };

        accept_->work.reset();
        accept_->ioc->stop();
        for (auto& core : cores_)
        {
            core->work.reset();
            core->ioc->stop();
        }
        stop_thread(accept_thread_);
        for (auto& worker : worker_threads_)
        {
            stop_thread(worker);
        }
    }

    void
    http_server::impl::start_workers()
    {
        std::call_once(
            workers_once_,
            [this]()
            {
                worker_threads_.reserve(cores_.size());
                for (auto& core : cores_)
                {
                    worker_threads_.emplace_back([core]() { core->ioc->run(); });
                }
                auto accept = accept_;
                accept_thread_ = std::thread([accept]() { accept->ioc->run(); });
                workers_started_.store(true, std::memory_order_release);
            });
    }

    std::vector<net::any_io_executor>
    http_server::impl::executors() const noexcept
    {
        std::vector<net::any_io_executor> exs;
        exs.reserve(cores_.size());
        for (auto const& core : cores_)
        {
            exs.push_back(core->executor);
        }
        return exs;
    }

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
        tcp::resolver resolver(accept_->executor);
        auto results = resolver.resolve(host, std::to_string(port));
        auto endp = tcp::endpoint(*results.begin());
        auto ac = std::make_unique<tcp::acceptor>(accept_->executor);
        ac->open(endp.protocol());
#ifndef _WIN32
        ac->set_option(tcp::acceptor::reuse_address(true));
#endif
        ac->bind(endp);
        ac->listen(net::socket_base::max_listen_connections);
        accept_->acceptor = std::move(ac);
        protocol_ = protocol;
        boost::system::error_code ec;
        local_endpoint_ = accept_->acceptor->local_endpoint(ec);
        accept_->listening.store(true, std::memory_order_release);
        LOG_INFO(get_logger(),
                 "Http Server Listen on: [{}:{}] ({} workers)",
                 local_endpoint_.address().to_string(),
                 local_endpoint_.port(),
                 cores_.size());
    }

    std::future<boost::system::error_code>
    http_server::impl::run()
    {
        start_workers();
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
        // 从未 run() 过时没有任何线程驱动 io_context，不能向它投递停止协程。
        if (!workers_started_.load(std::memory_order_acquire))
        {
            std::promise<void> ready;
            ready.set_value();
            return ready.get_future();
        }
        return net::co_spawn(
            strand_,
            [self = shared_from_this(), this]() -> net::awaitable<void>
            {
                co_await async_stop();
                co_return;
            },
            boost::asio::use_future);
    }
    httplib::net::awaitable<void>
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
                // acceptor 只在 accept 线程操作，取消/关闭投递到该线程串行执行。
                net::post(accept_->executor,
                          [self]()
                          {
                              if (self->accept_->acceptor)
                              {
                                  boost::system::error_code ec;
                                  self->accept_->acceptor->cancel(ec);
                                  self->accept_->acceptor->close(ec);
                              }
                              self->accept_->listening.store(false, std::memory_order_release);
                          });
                // 各核的 stopping 标志与会话链表只在核线程访问：投递过去设置标志并
                // 中止在途会话，任何尚未处理的连接移交也会因 stopping 被直接关闭。
                for (auto& core : cores_)
                {
                    net::post(core->executor,
                              [self, index = core->index]()
                              {
                                  auto& c = *self->cores_[index];
                                  if (c.stopping)
                                  {
                                      return;
                                  }
                                  c.stopping = true;
                                  for (auto& s : c.sessions)
                                  {
                                      s.abort();
                                  }
                              });
                }
                LOG_TRACE(get_logger(), "[server] stopping, {} sessions remaining", active_sessions_.load());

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
        start_workers();
        co_return co_await net::co_spawn(
            strand_,
            [self = shared_from_this(), &ec, this]() -> net::awaitable<void>
            {
                if (running_.exchange(true))
                {
                    ec = net::error::make_error_code(net::error::already_started);
                    co_return;
                }
                // 重新打开完成事件，使实例在 stop() 之后可再次运行。
                stop_event_.reset();
                session_event_.reset();
                active_sessions_.store(0, std::memory_order_release);

                for (auto& core : cores_)
                {
                    net::post(core->executor,
                              [self, index = core->index]() { self->cores_[index]->stopping = false; });
                    // 每核时间轮为 single_threaded：启停必须回到所属核线程执行并等待完成。
                    co_await core->scheduler->async_start();
                }
                next_core_ = 0;

                auto const ac_ec = co_await net::co_spawn(accept_->executor, co_accept(), net::use_awaitable);

                // accept 循环退出后不再有新会话；等待各核活跃会话排空。
                // `unlink_session()` 在活跃总数归零时通知 `session_event_`，无需轮询。
                while (active_sessions_.load(std::memory_order_acquire) != 0)
                {
                    auto result = co_await session_event_.wait();
                    if (result != util::async_event::wait_result::notified)
                    {
                        break;
                    }
                }

                for (auto& core : cores_)
                {
                    co_await core->scheduler->async_stop();
                }
                router_backend_->reset();
                running_ = false;
                session_event_.close();
                stop_event_.close();
                // acceptor 被 cancel()/close() 时挂起的 async_accept 以
                // operation_aborted 完成，这是正常停机路径。
                if (ac_ec && ac_ec != boost::asio::error::operation_aborted)
                {
                    ec = ac_ec;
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
            tcp::socket sock(accept_->executor);
            auto token = util::net_awaitable[ec];
            co_await net::async_initiate<decltype(token), void(boost::system::error_code)>(
                [this, &sock](auto handler)
                {
                    accept_->acceptor->async_accept(sock, std::move(handler));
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
                    // 单次 accept 失败不应永久减少 acceptor；继续等待下一条连接。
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
            boost::system::error_code ep_ec;
            auto remote_endp = sock.remote_endpoint(ep_ec);
            LOG_TRACE(get_logger(),
                      "accept new connection [{}:{}]",
                      remote_endp.address().to_string(),
                      remote_endp.port());
            handoff_accepted(sock.release(), next_core_++ % cores_.size(), remote_endp);
        }
        LOG_TRACE(get_logger(), "async_accept: {}", ec.message());
        co_return ec;
    }

    void
    http_server::impl::handoff_accepted(tcp::socket::native_handle_type fd,
                                        std::size_t core_index,
                                        tcp::endpoint const& remote_endp)
    {
        auto self = shared_from_this();
        net::post(cores_[core_index]->executor,
                  [self, core_index, fd, remote_endp]()
                  {
                      auto& core = *self->cores_[core_index];
                      if (core.stopping)
                      {
                          detail::close_native_handle(fd);
                          return;
                      }
                      tcp::socket sock(core.executor);
                      boost::system::error_code ec;
                      sock.assign(self->local_endpoint_.protocol(), fd, ec);
                      if (ec)
                      {
                          detail::close_native_handle(fd);
                          LOG_ERROR(self->get_logger(), "assign accepted socket failed: {}", ec.message());
                          return;
                      }
                      boost::system::error_code opt_ec;
                      sock.set_option(net::ip::tcp::no_delay(true), opt_ec);

                      // socket 的构造、注册与 co_spawn 都在核线程完成，会话链表无锁。
                      // 注册在 co_spawn 之前，停机排空一定能看到所有已接受会话。
                      auto conn = std::make_shared<session>(core.executor,
                                                            std::move(sock),
                                                            self,
                                                            core_index);
                      core.sessions.push_front(*conn);
                      self->active_sessions_.fetch_add(1, std::memory_order_relaxed);
                      LOG_TRACE(self->get_logger(),
                                "[session] running, total={}",
                                self->active_sessions_.load(std::memory_order_relaxed));

                      net::co_spawn(core.executor,
                                    conn->run(),
                                    [self, conn, remote_endp](std::exception_ptr e)
                                    {
                                        auto* logger = self->get_logger();
                                        LOG_TRACE(logger,
                                                  "close connection [{}:{}]",
                                                  remote_endp.address().to_string(),
                                                  remote_endp.port());

                                        self->unlink_session(*conn);
                                        LOG_TRACE(logger,
                                                  "[session] done, total={}",
                                                  self->active_sessions_.load(std::memory_order_relaxed));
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
                  });
    }

    void
    http_server::impl::unlink_session(session& s)
    {
        // session 析构也有一份兜底摘链，用 hook 是否仍链接去重，避免重复递减计数。
        if (!s.sessions_hook_.is_linked())
        {
            return;
        }
        auto& core = *cores_[s.core_index_];
        core.sessions.erase(core.sessions.iterator_to(s));
        if (active_sessions_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            session_event_.notify_all();
        }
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
    http_server::impl::read_timeout() const
    {
        return read_timeout_.load();
    }

    std::chrono::steady_clock::duration
    http_server::impl::write_timeout() const
    {
        return write_timeout_.load();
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
        auto proxy_pool = std::make_shared<client::http_client_pool>(strand_.get_inner_executor(),
                                                                     detail::make_proxy_pool_params());

        std::string prefix = detail::strip_proxy_prefix(location);

        router_.set_lazy_http_handler<method::get,
                                      method::head,
                                      method::post,
                                      method::put,
                                      method::patch,
                                      method::delete_,
                                      method::options>(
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

    bool
    http_server::impl::is_open() const
    {
        return accept_->listening.load(std::memory_order_acquire);
    }

    bool
    http_server::impl::on_internal_thread() const noexcept
    {
        auto const id = std::this_thread::get_id();
        if (accept_thread_.joinable() && accept_thread_.get_id() == id)
        {
            return true;
        }
        for (auto const& worker : worker_threads_)
        {
            if (worker.joinable() && worker.get_id() == id)
            {
                return true;
            }
        }
        return false;
    }

    http_server::http_server(std::size_t io_threads) : impl_(std::make_shared<impl>(io_threads)) {}

    http_server::~http_server()
    {
        // 析构在外部线程上同步等待 stop() 完成，使资源确定性回收；若析构发生在
        // 内部 io 线程上（例如 handler 释放最后一份持有），则不能自等待，停止
        // 请求排队后由在途协程维持 impl 存活并收敛。
        auto future = stop();
        if (!impl_->on_internal_thread())
        {
            future.wait();
        }
    }

    net::any_io_executor
    http_server::executor() const noexcept
    {
        return impl_->executor();
    }

    std::vector<net::any_io_executor>
    http_server::executors() const noexcept
    {
        return impl_->executors();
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
