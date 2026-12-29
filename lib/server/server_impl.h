#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/async_event.hpp"
#include "router_impl.h"
#include "runtime_config.hpp"
#include "session.hpp"
#include "timeout_scheduler.hpp"
#include "trusted_proxies.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/intrusive/list.hpp>
#include <cstddef>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <spdlog/spdlog.h>
#include <string_view>
#include <vector>

namespace httplib::server
{
    class http_server::impl : public std::enable_shared_from_this<http_server::impl>
    {
      public:
        /// 监听端口的协议模式：明文、专用 TLS、或混合探测。
        enum class listen_protocol { plain, tls, detect };

        explicit impl(net::any_io_executor const& ex);
        ~impl();

      public:
        void listen(std::string_view host, uint16_t port);
        void listen_tls(std::string_view host, uint16_t port);

      private:
        void listen_impl(std::string_view host, uint16_t port, listen_protocol protocol);

      public:
        std::future<boost::system::error_code> run();
        net::awaitable<void> async_run(boost::system::error_code& ec);

        std::future<void> stop();
        net::awaitable<void> async_stop();

        httplib::server::router& router();
        router_impl& router_backend();

        void set_read_timeout(std::chrono::steady_clock::duration const& dur);
        void set_write_timeout(std::chrono::steady_clock::duration const& dur);
        void set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur);

        std::chrono::steady_clock::duration
        read_timeout() const noexcept
        {
            return read_timeout_.load(std::memory_order_relaxed);
        }
        std::chrono::steady_clock::duration
        write_timeout() const noexcept
        {
            return write_timeout_.load(std::memory_order_relaxed);
        }
        std::chrono::steady_clock::duration websocket_idle_timeout() const;

        tcp::endpoint const& local_endpoint() const;

        void set_compress_content_types(http_server::compress_predicate predicate);
        void set_form_data_params(httplib::form_data::param const& params);

        runtime_config const*
        config() const noexcept
        {
            return config_.load();
        }

        timeout_scheduler&
        scheduler() const noexcept
        {
            return *timeout_scheduler_;
        }

        listen_protocol
        protocol() const noexcept
        {
            return protocol_;
        }

        net::any_io_executor
        executor() const noexcept
        {
            return executor_;
        }

        spdlog::logger*
        get_logger() const noexcept
        {
            return config()->logger.get();
        }

        std::shared_ptr<spdlog::logger>
        shared_logger() const
        {
            return config()->logger;
        }

        void set_logger(std::shared_ptr<spdlog::logger> logger);

        void
        set_header_limit(std::uint32_t limit)
        {
            header_limit_.store(limit);
        }
        std::uint32_t
        header_limit() const
        {
            return header_limit_.load();
        }

        void
        set_body_limit(std::uint64_t limit)
        {
            body_limit_.store(limit);
        }
        std::uint64_t
        body_limit() const
        {
            return body_limit_.load();
        }

        /// 整体替换可信代理集合。空列表表示不采信任何 X-Forwarded-For（默认）。
        void set_trusted_proxies(std::vector<std::string> const& cidrs);
        trusted_proxies const*
        get_trusted_proxies() const noexcept
        {
            return trusted_proxies_.get();
        }

        void set_reverse_proxy(std::string_view location,
                               std::string_view upstream_url,
                               http_server::proxy_interceptor_factory factory);
        void set_reverse_proxy(std::string_view location,
                               std::shared_ptr<upstream_provider> provider,
                               http_server::proxy_interceptor_factory factory);
        void set_reverse_proxy(std::string_view location,
                               std::vector<upstream_backend> backends,
                               upstream_locator locator,
                               http_server::proxy_interceptor_factory factory);

        void set_ws_forward(std::string_view location,
                            std::string_view upstream_url,
                            http_server::ws_interceptor_factory factory);
        void set_ws_forward(std::string_view location,
                            std::shared_ptr<upstream_provider> provider,
                            http_server::ws_interceptor_factory factory);
        void set_ws_forward(std::string_view location,
                            std::vector<upstream_backend> backends,
                            upstream_locator locator,
                            http_server::ws_interceptor_factory factory);

        void use_ssl(net::const_buffer const& cert_file, net::const_buffer const& key_file, std::string passwd = {});
#ifdef HTTPLIB_ENABLED_SSL
        std::shared_ptr<ssl::context> const&
        ssl_context() const noexcept
        {
            return ssl_context_;
        }
#endif
      private:
        using session_list = boost::intrusive::list<
            session,
            boost::intrusive::member_hook<session, boost::intrusive::list_member_hook<>, &session::sessions_hook_>>;

        net::awaitable<boost::system::error_code> co_accept();
        std::size_t unlink_session(session& s);

      private:
        std::shared_ptr<spdlog::logger> default_logger_;
        runtime_config_store config_;

        /// 调用方提供的执行器与在其上派生的控制 strand；服务器不拥有底层执行器。
        net::any_io_executor executor_;
        std::shared_ptr<timeout_scheduler> timeout_scheduler_;
        net::strand<net::any_io_executor> strand_;
        /// 预挂在同一个 acceptor 上的并发 accept 循环数。
        static constexpr auto acceptor_count_ = 32;

        std::shared_ptr<router_impl> router_backend_;
        httplib::server::router router_;
        tcp::acceptor acceptor_;
        tcp::endpoint local_endpoint_;

        /// 串行化 acceptor 的 async_accept 发起与 cancel/close：accept 循环在底层
        /// 执行器上并行运行，而 Asio 的共享 acceptor 对象不支持并发成员调用。
        mutable std::mutex accept_mutex_;

        /// 保护活跃会话链表与停止标志：accept 完成与连接关闭分布在多个线程上。
        std::mutex sessions_mutex_;
        session_list sessions_;
        bool stopping_ = false;

        /// Notified when `sessions_` transitions to empty; awaited by `async_run()`
        /// while draining in-flight sessions.
        util::async_event session_event_;

        std::atomic<std::chrono::steady_clock::duration> read_timeout_ { std::chrono::seconds(30) };
        std::atomic<std::chrono::steady_clock::duration> write_timeout_ { std::chrono::seconds(30) };
        std::atomic<std::chrono::steady_clock::duration> websocket_idle_timeout_ {
            std::chrono::steady_clock::duration::zero()
        };

        std::atomic<std::uint32_t> header_limit_ = 65536;
        std::atomic<std::uint64_t> body_limit_ = 1024ULL * 1024 * 1024;
        std::atomic<bool> running_ = false;

        /// 可信代理来源。默认空指针 = 不信任任何代理，请求只按 TCP 对端地址识别
        /// 客户端。仅配置期可替换（见 set_trusted_proxies 的线程安全说明）。
        std::shared_ptr<trusted_proxies const> trusted_proxies_;

        /// Closed by `async_run()` when it exits; awaited by `async_stop()`.
        util::async_event stop_event_;

#ifdef HTTPLIB_ENABLED_SSL
        /// 仅配置期写（set_ssl / use_ssl），连接期只读。
        std::shared_ptr<ssl::context> ssl_context_;
#endif
        /// 仅配置期写（listen / listen_tls），连接期只读。
        listen_protocol protocol_ = listen_protocol::plain;

        friend class websocket_conn_impl;
        friend class session;
    };

} // namespace httplib::server
