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
#include "server/core/alt_svc.hpp"
#include "server/core/protocol_detector.hpp"
#include "server/http1/http1_session.hpp"
#ifdef HTTPLIB_ENABLED_HTTP2
#include "server/http2/http2_session.hpp"
#endif
#ifdef HTTPLIB_ENABLED_HTTP3
#include "server/http3/http3_session.hpp"
#include "server/http3/quic_listener.hpp"
#endif
#include "upstream_group.hpp"
#include "util/logging.hpp"
#include "ws_forward_impl.h"
#include <algorithm>
#include <boost/algorithm/string/join.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <cerrno>
#include <fstream>
#include <mutex>
#include <spdlog/spdlog.h>
#include <stdexcept>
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

        /// 监听默认协议集合：兼容入口在 HTTP/2 编译开启时允许 h1/h2/h2c 全集，
        /// 由各传输侧自行筛选（明文忽略 h2，TLS 忽略 h2c）。
        constexpr http_protocol
        default_listen_protocols() noexcept
        {
#ifdef HTTPLIB_ENABLED_HTTP2
            return http_protocol::http1 | http_protocol::http2 | http_protocol::h2c;
#else
            return http_protocol::http1;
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

        /// 等齐各核接受循环退出：每核结束后递减计数，最后一个通知完成事件。
        struct accept_loop_group
        {
            std::atomic<std::size_t> remaining { 0 };
            std::mutex mutex;
            boost::system::error_code error;
            std::shared_ptr<util::async_event> done;

            void
            finish(boost::system::error_code ec)
            {
                if (ec && ec != net::error::operation_aborted)
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!error)
                    {
                        error = ec;
                    }
                }
                if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    done->notify_all();
                }
            }
        };
    } // namespace detail

    http_server::impl::impl(std::size_t io_threads)
        : server_context(std::make_shared<router_impl>())
        , workers_(io_threads)
        , router_(sub_router::impl::make_root(router_backend_ptr()))
        , stop_event_(workers_.control_executor())
        , session_event_(workers_.control_executor())
    {
        set_read_timeout(read_timeout());
    }

    http_server::impl::impl(net::any_io_executor const& ex, std::size_t concurrency)
        : server_context(std::make_shared<router_impl>())
        , workers_(ex, concurrency)
        , router_(sub_router::impl::make_root(router_backend_ptr()))
        , stop_event_(workers_.control_executor())
        , session_event_(workers_.control_executor())
    {
        set_read_timeout(read_timeout());
    }

    http_server::impl::~impl() { workers_.shutdown(); }

    std::vector<net::any_io_executor>
    http_server::impl::executors() const noexcept
    {
        return workers_.executors();
    }

    void
    http_server::impl::listen(std::string_view host, uint16_t port, http_protocol protocols)
    {
        if (protocols == http_protocol::none)
        {
#ifdef HTTPLIB_ENABLED_SSL
            listen_impl(host,
                        port,
                        ssl_context_ ? listen_transport::detect : listen_transport::plain,
                        detail::default_listen_protocols());
#else
            listen_impl(host, port, listen_transport::plain, detail::default_listen_protocols());
#endif
            return;
        }
        if (has_protocol(protocols, http_protocol::http2))
        {
            throw std::invalid_argument("http_protocol::http2 is only valid for TLS listeners");
        }
        if (has_protocol(protocols, http_protocol::http3))
        {
            throw std::invalid_argument("http_protocol::http3 is only valid for TLS listeners");
        }
#ifndef HTTPLIB_ENABLED_HTTP2
        if (has_protocol(protocols, http_protocol::h2c))
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
#endif
        listen_impl(host, port, listen_transport::plain, protocols);
    }

    void
    http_server::impl::listen_tls(std::string_view host, uint16_t port, http_protocol protocols)
    {
        if (protocols == http_protocol::none)
        {
#ifdef HTTPLIB_ENABLED_SSL
            if (!ssl_context_)
            {
                throw boost::system::system_error(
                    boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
            }
            listen_impl(host, port, listen_transport::tls, detail::default_listen_protocols());
#else
            (void)host;
            (void)port;
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
#endif
            return;
        }
        if (has_protocol(protocols, http_protocol::h2c))
        {
            throw std::invalid_argument("http_protocol::h2c is only valid for plaintext listeners");
        }
#ifndef HTTPLIB_ENABLED_HTTP3
        if (has_protocol(protocols, http_protocol::http3))
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
#endif
#ifdef HTTPLIB_ENABLED_SSL
#ifndef HTTPLIB_ENABLED_HTTP2
        if (has_protocol(protocols, http_protocol::http2))
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
#endif
        if (!ssl_context_)
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
        listen_impl(host, port, listen_transport::tls, protocols);
#else
        (void)host;
        (void)port;
        (void)protocols;
        throw boost::system::system_error(
            boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
#endif
    }

    void
    http_server::impl::listen_impl(std::string_view host,
                                   uint16_t port,
                                   listen_transport transport,
                                   http_protocol protocols)
    {
        tcp::resolver resolver(workers_.control_executor());
        auto results = resolver.resolve(host, std::to_string(port));
        auto endp = tcp::endpoint(*results.begin());
        boost::system::error_code ec;

        bool const want_udp = has_protocol(protocols, http_protocol::http3);
        bool const want_tcp = !want_udp || has_protocol(protocols, http_protocol::http1)
                              || has_protocol(protocols, http_protocol::http2)
                              || has_protocol(protocols, http_protocol::h2c);
        if (!want_tcp && !want_udp)
        {
            throw std::invalid_argument("at least one listen protocol is required");
        }

        // 每核一个绑定同一地址端口的监听 acceptor，接受循环跑在本核线程上，接受后
        // 就地登记本核 session，无跨核投递。Linux/BSD/macOS 用 SO_REUSEPORT，内核按
        // 四元组哈希把新连接分发到各核；Windows 没有 SO_REUSEPORT，多监听同端口时
        // 连接会集中到单个 acceptor，因此只在 core 0 建立一个监听 acceptor，接受后
        // 再把连接轮询投递到各核（见 accept_loop_core）。
        tcp::endpoint bind_endp = endp;
        if (want_tcp)
        {
            for (auto& core : workers_.cores())
            {
#ifdef _WIN32
                if (core->index != 0)
                {
                    break;
                }
#endif
                auto ac = std::make_unique<tcp::acceptor>(core->executor);
                ac->open(endp.protocol());
                ac->set_option(tcp::acceptor::reuse_address(true));
#ifdef SO_REUSEPORT
                int const one = 1;
                if (::setsockopt(ac->native_handle(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0)
                {
                    throw boost::system::system_error(
                        boost::system::error_code(errno, boost::system::system_category()));
                }
#endif
                if (bind_endp.port() == 0)
                {
                    // 端口 0：首个核先绑定拿到内核分配的端口，其余核绑定同一端口。
                    ac->bind(bind_endp);
                    local_endpoint_ = ac->local_endpoint(ec);
                    if (!ec)
                    {
                        bind_endp = local_endpoint_;
                    }
                }
                else
                {
                    ac->bind(bind_endp);
                }
                ac->listen(net::socket_base::max_listen_connections);
                core->acceptor = std::move(ac);
            }
            local_endpoint_ = workers_.core(0).acceptor->local_endpoint(ec);
        }

#ifdef HTTPLIB_ENABLED_HTTP3
        if (want_udp)
        {
            using udp = net::ip::udp;
            udp::endpoint udp_endp(endp.address(), want_tcp ? local_endpoint_.port() : port);
            for (auto& core : workers_.cores())
            {
#ifdef _WIN32
                if (core->index != 0)
                {
                    break;
                }
#endif
                udp::socket sock(core->executor);
                sock.open(udp_endp.protocol());
                sock.set_option(udp::socket::reuse_address(true));
#ifdef SO_REUSEPORT
                int const one = 1;
                if (::setsockopt(sock.native_handle(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0)
                {
                    throw boost::system::system_error(
                        boost::system::error_code(errno, boost::system::system_category()));
                }
#endif
                if (udp_endp.port() == 0)
                {
                    sock.bind(udp_endp);
                    auto const bound = sock.local_endpoint(ec);
                    if (!ec)
                    {
                        udp_endp = bound;
                        local_endpoint_ = tcp::endpoint(bound.address(), bound.port());
                    }
                }
                else
                {
                    sock.bind(udp_endp);
                }
                core->udp_listener = std::make_shared<quic_listener>(std::move(sock), this, core->index);
            }
        }
#else
        if (want_udp)
        {
            throw boost::system::system_error(
                boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported));
        }
#endif
        transport_ = transport;
        protocols_ = protocols;
        refresh_alt_svc_header();
        workers_.set_listening(true);
#ifdef _WIN32
        constexpr char const* acceptor_desc = "single acceptor";
#else
        constexpr char const* acceptor_desc = "per-core acceptors";
#endif
        LOG_INFO(get_logger(),
                 "Http Server Listen on: [{}:{}] ({} workers, {}{})",
                 local_endpoint_.address().to_string(),
                 local_endpoint_.port(),
                 workers_.core_count(),
                 want_tcp ? acceptor_desc : "udp only",
                 want_udp ? (want_tcp ? ", udp/quic" : "") : "");
    }

    std::future<boost::system::error_code>
    http_server::impl::run()
    {
        workers_.start();
        return net::co_spawn(
            workers_.control_executor(),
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
        // 从未 run() 过时没有任何线程驱动执行器，不能向它投递停止协程。
        if (!workers_.started())
        {
            std::promise<void> ready;
            ready.set_value();
            return ready.get_future();
        }
        auto weak = weak_from_this();
        return net::co_spawn(
            workers_.control_executor(),
            [weak]() -> net::awaitable<void>
            {
                // 借用外部执行器时，停止请求可能投递到已停转的 io_context 上永不执行；
                // 只持 weak_ptr，避免析构路径让 impl 被挂起的停止协程拖住。
                if (auto self = weak.lock())
                {
                    co_await self->async_stop();
                }
                co_return;
            },
            boost::asio::use_future);
    }
    httplib::net::awaitable<void>
    http_server::impl::async_stop()
    {
        co_return co_await net::co_spawn(
            workers_.control_executor(),
            [self = shared_from_this(), this]() -> net::awaitable<void>
            {
                if (!running_)
                {
                    co_return;
                }
                workers_.set_listening(false);
                // 各核的 acceptor、stopping 标志与会话链表只在核线程访问：投递过去
                // 取消本核 acceptor（打断挂起的 async_accept）、设置停止标志并中止
                // 在途会话，尚未登记的连接会因 stopping 被直接关闭。
                for (auto& core : workers_.cores())
                {
                    net::post(core->executor,
                              [self, index = core->index]()
                              {
                                  auto& c = self->workers_.core(index);
                                  if (c.acceptor)
                                  {
                                      boost::system::error_code ac_ec;
                                      c.acceptor->cancel(ac_ec);
                                      c.acceptor->close(ac_ec);
                                  }
                                  if (c.stopping)
                                  {
#ifdef HTTPLIB_ENABLED_HTTP3
                                      if (c.udp_listener)
                                      {
                                          c.udp_listener->stop();
                                      }
#endif
                                      return;
                                  }
                                  c.stopping = true;
                                  for (auto& s : c.sessions)
                                  {
                                      s.abort();
                                  }
#ifdef HTTPLIB_ENABLED_HTTP3
                                  if (c.udp_listener)
                                  {
                                      c.udp_listener->stop();
                                  }
#endif
                              });
                }
                LOG_TRACE(get_logger(), "[server] stopping, {} cores with active sessions", active_cores_.load());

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
        return server_context::router_backend();
    }

    net::awaitable<void>
    http_server::impl::async_run(boost::system::error_code& ec)
    {
        workers_.start();
        co_return co_await net::co_spawn(
            workers_.control_executor(),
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
                active_cores_.store(0, std::memory_order_release);

                for (auto& core : workers_.cores())
                {
                    net::post(core->executor,
                              [self, index = core->index]() { self->workers_.core(index).stopping = false; });
                    net::post(core->executor, [c = core.get()]() { c->start_idle_scan(); });
                    // 每核时间轮为 single_threaded：启停必须回到所属核线程执行并等待完成。
                    co_await core->scheduler->async_start();
                }
                // 每核一个绑定同端口的监听器（TCP acceptor 与/或 QUIC UDP 监听器），
                // 各核在本核线程上接受连接并就地登记本核 session；等全部监听循环因停机
                // 退出后再排空会话。
                auto group = std::make_shared<detail::accept_loop_group>();
                std::size_t loop_count = 0;
                for (auto& core : workers_.cores())
                {
                    if (core->acceptor)
                    {
                        ++loop_count;
                    }
#ifdef HTTPLIB_ENABLED_HTTP3
                    if (core->udp_listener)
                    {
                        ++loop_count;
                    }
#endif
                }
                group->remaining.store(loop_count, std::memory_order_release);
                group->done = std::make_shared<util::async_event>(workers_.control_executor());
                if (loop_count == 0)
                {
                    (void)group->done->notify_all();
                }
                for (auto& core : workers_.cores())
                {
                    // 协程 lambda 必须整体交给 co_spawn（由 Asio 把闭包移入协程帧）；
                    // 若先调用成 awaitable 再传，闭包仍在本轮循环的栈上，下一轮覆写
                    // 捕获值会让各核协程读到同一个 index。
                    if (core->acceptor)
                    {
                        net::co_spawn(
                            core->executor,
                            [self = shared_from_this(), index = core->index, group]() -> net::awaitable<void>
                            {
                                boost::system::error_code loop_ec;
                                try
                                {
                                    loop_ec = co_await self->accept_loop_core(index);
                                }
                                catch (std::exception const& e)
                                {
                                    LOG_ERROR(self->get_logger(), "accept loop exception: {}", e.what());
                                    loop_ec = net::error::make_error_code(net::error::fault);
                                }
                                catch (...)
                                {
                                    LOG_ERROR(self->get_logger(), "accept loop unknown exception");
                                    loop_ec = net::error::make_error_code(net::error::fault);
                                }
                                if (loop_ec && loop_ec != net::error::operation_aborted)
                                {
                                    // 任一核遇到致命接受错误：取消其余核的监听循环，让所有
                                    // 循环一起退出并走正常停机/错误上报路径。
                                    self->cancel_listen_loops(index);
                                }
                                group->finish(loop_ec);
                            },
                            net::detached);
                    }
#ifdef HTTPLIB_ENABLED_HTTP3
                    if (auto listener = core->udp_listener)
                    {
                        net::co_spawn(
                            core->executor,
                            [self = shared_from_this(), listener, index = core->index, group]() -> net::awaitable<void>
                            {
                                boost::system::error_code loop_ec;
                                try
                                {
                                    loop_ec = co_await listener->run();
                                }
                                catch (std::exception const& e)
                                {
                                    LOG_ERROR(self->get_logger(), "udp listener exception: {}", e.what());
                                    loop_ec = net::error::make_error_code(net::error::fault);
                                }
                                catch (...)
                                {
                                    LOG_ERROR(self->get_logger(), "udp listener unknown exception");
                                    loop_ec = net::error::make_error_code(net::error::fault);
                                }
                                if (loop_ec && loop_ec != net::error::operation_aborted)
                                {
                                    self->cancel_listen_loops(index);
                                }
                                group->finish(loop_ec);
                            },
                            net::detached);
                    }
#endif
                }
                auto const wait_result = co_await group->done->wait();
                (void)wait_result;
                boost::system::error_code accept_err;
                {
                    std::lock_guard<std::mutex> lock(group->mutex);
                    accept_err = group->error;
                }
                LOG_TRACE(get_logger(), "async_accept: {}", accept_err.message());

                // accept 循环退出后不再有新会话；等待各核活跃会话排空。
                // `unlink_session()` 在活跃核数归零时通知 `session_event_`，无需轮询。
                while (active_cores_.load(std::memory_order_acquire) != 0)
                {
                    auto result = co_await session_event_.wait();
                    if (result != util::async_event::wait_result::notified)
                    {
                        break;
                    }
                }

                for (auto& core : workers_.cores())
                {
                    net::post(core->executor, [c = core.get()]() { c->stop_idle_scan(); });
                    co_await core->scheduler->async_stop();
                }
                router_backend().reset();
                running_ = false;
                session_event_.close();
                stop_event_.close();
                // acceptor 被 cancel()/close() 时挂起的 async_accept 以
                // operation_aborted 完成，这是正常停机路径。
                if (accept_err && accept_err != boost::asio::error::operation_aborted)
                {
                    ec = accept_err;
                }
            },
            net::use_awaitable);
    }
    net::awaitable<boost::system::error_code>
    http_server::impl::accept_loop_core(std::size_t core_index)
    {
        auto& core = workers_.core(core_index);
        boost::system::error_code accept_err;
        boost::system::error_code err;
#ifdef _WIN32
        auto self = shared_from_this();
        std::size_t next_core = 0;
#endif
        for (;;)
        {
            if (!core.acceptor)
            {
                accept_err = net::error::make_error_code(net::error::operation_aborted);
                break;
            }
            tcp::socket sock(core.executor);
            co_await core.acceptor->async_accept(sock, util::net_awaitable[err]);
            if (err)
            {
                if (err == boost::system::errc::too_many_files_open
                    || err == boost::system::errc::too_many_files_open_in_system)
                {
                    err = {};
                    using namespace std::chrono_literals;
                    net::steady_timer retry_timer(co_await net::this_coro::executor);
                    retry_timer.expires_after(100ms);
                    co_await retry_timer.async_wait(util::net_awaitable[err]);
                    if (!err)
                    {
                        continue;
                    }
                }
                else if (detail::is_transient_accept_error(err))
                {
                    // 单次 accept 失败不应永久减少 acceptor；继续等待下一条连接。
                    LOG_TRACE(get_logger(), "accept transient error: {}", err.message());
                    err = {};
                    continue;
                }
                else if (err != net::error::operation_aborted)
                {
                    LOG_ERROR(get_logger(), "accept failed: {}", err.message());
                }
                accept_err = err;
                break;
            }
            boost::system::error_code ep_ec;
            auto remote_endp = sock.remote_endpoint(ep_ec);
            LOG_TRACE(get_logger(),
                      "accept new connection [{}:{}]",
                      remote_endp.address().to_string(),
                      remote_endp.port());
#ifdef _WIN32
            // Windows 单 acceptor：释放 fd 后轮询投递到目标核，由目标核在自身 strand
            // 上完成 socket assign 与会话登记（跨 io_context 的句柄会重新绑定到
            // 目标核的 IOCP）。
            auto const target_core = next_core++ % workers_.core_count();
            auto const fd = sock.release();
            if (target_core == core_index)
            {
                install_session(fd, core_index, remote_endp);
            }
            else
            {
                net::post(workers_.core(target_core).executor,
                          [self, fd, target_core, remote_endp]()
                          { self->install_session(fd, target_core, remote_endp); });
            }
#else
            install_session(sock.release(), core_index, remote_endp);
#endif
        }
        co_return accept_err;
    }

    void
    http_server::impl::install_session(tcp::socket::native_handle_type fd,
                                       std::size_t core_index,
                                       tcp::endpoint const& remote_endp)
    {
        auto& core = workers_.core(core_index);
        if (core.stopping)
        {
            detail::close_native_handle(fd);
            return;
        }
        tcp::socket sock(core.executor);
        boost::system::error_code ec;
        sock.assign(local_endpoint_.protocol(), fd, ec);
        if (ec)
        {
            detail::close_native_handle(fd);
            LOG_ERROR(get_logger(), "assign accepted socket failed: {}", ec.message());
            return;
        }
        boost::system::error_code opt_ec;
        sock.set_option(net::ip::tcp::no_delay(true), opt_ec);
        // assign() 接管的 fd 可能继承阻塞标志；连接级投机同步读/写要求非阻塞，
        // 否则无数据可读时会卡住整个核线程的 reactor。
        sock.non_blocking(true, opt_ec);

        // socket 的构造、注册与 co_spawn 都在核线程完成，会话链表无锁。
        // 注册在 co_spawn 之前，停机排空一定能看到所有已接受会话。
        auto self = shared_from_this();
        std::shared_ptr<server_connection> conn;
        if (transport_ == listen_transport::plain && protocols_ == http_protocol::http1)
        {
            // 仅明文 HTTP/1：无需协议探测，直接进入 HTTP/1 前端。
            auto stream = httplib::detail::http_stream(httplib::detail::http_stream::plain_stream(std::move(sock)));
            conn = std::make_shared<http1_session>(std::move(stream), self, core_index);
        }
#ifdef HTTPLIB_ENABLED_HTTP2
        else if (transport_ == listen_transport::plain && protocols_ == http_protocol::h2c)
        {
            // 仅 h2c prior knowledge：无需探测，直接进入 HTTP/2 前端。
            auto stream = httplib::detail::http_stream(httplib::detail::http_stream::plain_stream(std::move(sock)));
            conn = std::make_shared<http2_session>(std::move(stream), self, core_index, std::string {});
        }
#endif
        else
        {
            // 混合明文探测、TLS 握手/ALPN 或 h1+h2c 自动识别由中立的 protocol_detector 完成。
            conn = std::make_shared<protocol_detector>(std::move(sock), self, core_index);
        }
        core.sessions.push_front(*conn);
        if (core.active_sessions++ == 0)
        {
            active_cores_.fetch_add(1, std::memory_order_acq_rel);
        }
        LOG_TRACE(get_logger(), "[session] running on core {}, total={}", core_index, core.active_sessions);

        spawn_connection(std::move(conn), remote_endp);
    }

    void
    http_server::impl::spawn_connection(std::shared_ptr<server_connection> conn, tcp::endpoint const& remote_endp)
    {
        auto self = shared_from_this();
        auto& core = workers_.core(conn->core_index_);
        net::co_spawn(
            core.executor,
            conn->run(),
            [self, conn, remote_endp](std::exception_ptr e)
            {
                auto* logger = self->get_logger();
                LOG_TRACE(logger, "close connection [{}:{}]", remote_endp.address().to_string(), remote_endp.port());

                self->unlink_session(*conn);
                LOG_TRACE(logger,
                          "[session] done on core {}, total={}",
                          conn->core_index_,
                          self->workers_.core(conn->core_index_).active_sessions);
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

    void
    http_server::impl::handoff_connection(server_connection& old_conn,
                                          std::shared_ptr<server_connection> new_conn,
                                          tcp::endpoint const& remote_endp)
    {
        auto& core = workers_.core(new_conn->core_index_);
        // 同一核线程上同步完成摘旧挂新：active_sessions 计数不变，排空事件不会被误触发。
        if (old_conn.sessions_hook_.is_linked())
        {
            core.sessions.erase(core.sessions.iterator_to(old_conn));
        }
        core.sessions.push_front(*new_conn);
        spawn_connection(std::move(new_conn), remote_endp);
    }

    void
    http_server::impl::install_udp_session(std::shared_ptr<http3_session> session, tcp::endpoint const& remote_endp)
    {
#ifdef HTTPLIB_ENABLED_HTTP3
        auto& core = workers_.core(session->core_index_);
        if (core.stopping)
        {
            return;
        }
        std::shared_ptr<server_connection> conn = std::move(session);
        core.sessions.push_front(*conn);
        if (core.active_sessions++ == 0)
        {
            active_cores_.fetch_add(1, std::memory_order_acq_rel);
        }
        LOG_TRACE(get_logger(), "[session] running on core {}, total={}", conn->core_index_, core.active_sessions);
        spawn_connection(std::move(conn), remote_endp);
#else
        (void)session;
        (void)remote_endp;
#endif
    }

    void
    http_server::impl::cancel_listen_loops(std::size_t except_core)
    {
        for (auto& other : workers_.cores())
        {
            if (other->index == except_core)
            {
                continue;
            }
            net::post(other->executor,
                      [self = shared_from_this(), other_index = other->index]()
                      {
                          auto& c = self->workers_.core(other_index);
                          if (c.stopping)
                          {
                              return;
                          }
                          if (c.acceptor)
                          {
                              boost::system::error_code cancel_ec;
                              c.acceptor->cancel(cancel_ec);
                              c.acceptor->close(cancel_ec);
                          }
#ifdef HTTPLIB_ENABLED_HTTP3
                          if (c.udp_listener)
                          {
                              c.udp_listener->stop();
                          }
#endif
                      });
        }
    }

    void
    http_server::impl::unlink_session(server_connection& s)
    {
        // session 析构也有一份兜底摘链，用 hook 是否仍链接去重，避免重复递减计数。
        if (!s.sessions_hook_.is_linked())
        {
            return;
        }
        auto& core = workers_.core(s.core_index_);
        core.sessions.erase(core.sessions.iterator_to(s));
        if (--core.active_sessions == 0)
        {
            if (active_cores_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                session_event_.notify_all();
            }
        }
    }

    void
    http_server::impl::set_read_timeout(std::chrono::steady_clock::duration const& dur)
    {
        server_context::set_read_timeout(dur);
        auto const ns = static_cast<std::int64_t>(dur.count());
        for (auto& core : workers_.cores())
        {
            core->idle_timeout_ns.store(ns, std::memory_order_relaxed);
        }
    }

    void
    http_server::impl::set_write_timeout(std::chrono::steady_clock::duration const& dur)
    {
        server_context::set_write_timeout(dur);
    }

    void
    http_server::impl::set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur)
    {
        server_context::set_websocket_idle_timeout(dur);
    }

    void
    http_server::impl::set_alt_svc(bool enabled)
    {
        alt_svc_enabled_ = enabled;
        refresh_alt_svc_header();
    }

    void
    http_server::impl::refresh_alt_svc_header()
    {
        if (!alt_svc_enabled_ || !has_protocol(protocols_, http_protocol::http3) || local_endpoint_.port() == 0)
        {
            alt_svc_header_.clear();
            return;
        }
        alt_svc_header_.clear();
        alt_svc_header_.append("h3=\":");
        alt_svc_header_.append(std::to_string(local_endpoint_.port()));
        alt_svc_header_.append("\"; ma=86400");
    }

#ifdef HTTPLIB_ENABLED_HTTP3
    ssl_ctx_st*
    http_server::impl::quic_ssl_ctx() const noexcept
    {
#ifdef HTTPLIB_ENABLED_SSL
        return quic_ssl_context_ ? quic_ssl_context_->native_handle() : nullptr;
#else
        return nullptr;
#endif
    }
#endif

    tcp::endpoint const&
    http_server::impl::local_endpoint() const
    {
        return local_endpoint_;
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
        // ALPN 选择：按监听协议集合决定服务端提供的协议列表与优先级（h2 优先于 http/1.1）。
        // protocols_ 仅在配置期写入，回调在握手时只读；提到协议集合外（如 TLS 仅 http1）时
        // 只提供对应协议，客户端无法协商到 h2。
        SSL_CTX_set_alpn_select_cb(
            ssl_ctx->native_handle(),
            [](SSL* /*ssl*/,
               unsigned char const** out,
               unsigned char* outlen,
               unsigned char const* in,
               unsigned int inlen,
               void* arg) -> int
            {
                auto const* impl = static_cast<http_server::impl*>(arg);
#ifdef HTTPLIB_ENABLED_HTTP2
                bool const allow_h2 = has_protocol(impl->protocols(), http_protocol::http2);
#else
                bool const allow_h2 = false;
#endif
                bool const allow_h1 = has_protocol(impl->protocols(), http_protocol::http1);
                static unsigned char const h1_proto[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
                static unsigned char const h2_proto[] = { 2, 'h', '2' };
                static unsigned char const h2_h1_proto[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
                unsigned char const* server_protos = nullptr;
                unsigned int server_protos_len = 0;
                if (allow_h2 && allow_h1)
                {
                    server_protos = h2_h1_proto;
                    server_protos_len = static_cast<unsigned int>(sizeof(h2_h1_proto));
                }
                else if (allow_h2)
                {
                    server_protos = h2_proto;
                    server_protos_len = static_cast<unsigned int>(sizeof(h2_proto));
                }
                else if (allow_h1)
                {
                    server_protos = h1_proto;
                    server_protos_len = static_cast<unsigned int>(sizeof(h1_proto));
                }
                else
                {
                    return SSL_TLSEXT_ERR_NOACK;
                }
                if (SSL_select_next_proto(const_cast<unsigned char**>(out),
                                          outlen,
                                          server_protos,
                                          server_protos_len,
                                          in,
                                          inlen)
                    == OPENSSL_NPN_NEGOTIATED)
                {
                    return SSL_TLSEXT_ERR_OK;
                }
                return SSL_TLSEXT_ERR_NOACK;
            },
            this);
#if OPENSSL_VERSION_NUMBER >= 0x1010100fL
        SSL_CTX_set_num_tickets(ssl_ctx->native_handle(), 2);
#endif

        if (!passwd.empty())
        {
            ssl_ctx->set_password_callback(
                [pass = passwd](auto, auto)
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

#ifdef HTTPLIB_ENABLED_HTTP3
        // QUIC 专用 SSL_CTX：必须 TLS 1.3，且只通过 ALPN 提供 h3。
        auto quic_ctx = std::make_shared<ssl::context>(ssl::context::sslv23);
        quic_ctx->set_options(ssl_options);
        SSL_CTX_set_min_proto_version(quic_ctx->native_handle(), TLS1_3_VERSION);
        SSL_CTX_set_alpn_select_cb(
            quic_ctx->native_handle(),
            [](SSL* /*ssl*/,
               unsigned char const** out,
               unsigned char* outlen,
               unsigned char const* in,
               unsigned int inlen,
               void* /*arg*/) -> int
            {
                static unsigned char const h3_proto[] = { 2, 'h', '3' };
                if (SSL_select_next_proto(const_cast<unsigned char**>(out),
                                          outlen,
                                          h3_proto,
                                          static_cast<unsigned int>(sizeof(h3_proto)),
                                          in,
                                          inlen)
                    == OPENSSL_NPN_NEGOTIATED)
                {
                    return SSL_TLSEXT_ERR_OK;
                }
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            },
            nullptr);
        if (!passwd.empty())
        {
            quic_ctx->set_password_callback(
                [pass = passwd](auto, auto)
                {
                    if (pass.empty())
                    {
                        throw std::runtime_error("ssl password is empty!");
                    }
                    return pass;
                });
        }
        quic_ctx->use_certificate(cert_file, ssl::context_base::pem);
        quic_ctx->use_rsa_private_key(key_file, ssl::context::pem);
        quic_ssl_context_ = std::move(quic_ctx);
#endif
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
        auto proxy_pool
            = std::make_shared<client::http_client_pool>(workers_.executor(), detail::make_proxy_pool_params());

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

    bool
    http_server::impl::is_open() const
    {
        return workers_.is_listening();
    }

    bool
    http_server::impl::on_internal_thread() const noexcept
    {
        return workers_.on_internal_thread();
    }

    http_server::http_server(std::size_t io_threads) : impl_(std::make_shared<impl>(io_threads)) {}

    http_server::http_server(net::io_context& ioc, std::size_t concurrency)
        : impl_(std::make_shared<impl>(net::any_io_executor(ioc.get_executor()), concurrency))
    {
    }

    http_server::http_server(net::any_io_executor const& ex, std::size_t concurrency)
        : impl_(std::make_shared<impl>(ex, concurrency))
    {
    }

    http_server::~http_server()
    {
        auto future = stop();
        // 自持模式在外部线程上同步等待 stop() 完成，使资源确定性回收；若析构发生在
        // 内部 io 线程上（例如 handler 释放最后一份持有），则不能自等待，停止
        // 请求排队后由在途协程维持 impl 存活并收敛。借用模式同理只投递停止请求：
        // 外部执行器可能已停转或尚未被驱动，同步等待会死锁，由调用方保证 stop()
        // 就绪后再销毁执行器。
        if (!impl_->borrowed_executor() && !impl_->on_internal_thread())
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
    http_server::listen(std::string_view host, uint16_t port, http_protocol protocols)
    {
        impl_->listen(host, port, protocols);
        return *this;
    }

    http_server&
    http_server::listen(uint16_t port, http_protocol protocols)
    {
        return listen("0.0.0.0", port, protocols);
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

    void
    http_server::set_alt_svc(bool enabled)
    {
        impl_->set_alt_svc(enabled);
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
    http_server::listen_tls(std::string_view host, uint16_t port, http_protocol protocols)
    {
        impl_->listen_tls(host, port, protocols);
        return *this;
    }

    http_server&
    http_server::listen_tls(uint16_t port, http_protocol protocols)
    {
        return listen_tls("0.0.0.0", port, protocols);
    }

    net::awaitable<void>
    http_server::async_stop()
    {
        co_return co_await impl_->async_stop();
    }
} // namespace httplib::server
