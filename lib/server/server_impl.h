#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/async_event.hpp"
#include "router_impl.h"
#include "runtime_config.hpp"
#include "session.hpp"
#include "trusted_proxies.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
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
#include <thread>
#include <vector>

namespace httplib::server
{
    class http_server::impl : public std::enable_shared_from_this<http_server::impl>
    {
      public:
        /// 监听端口的协议模式：明文、专用 TLS、或混合探测。
        enum class listen_protocol { plain, tls, detect };

        explicit impl(std::size_t io_threads);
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
        bool is_open() const;
        /// 当前线程是否为服务器自己创建的 accept / worker 线程。
        bool on_internal_thread() const noexcept;

        httplib::server::router& router();
        router_impl& router_backend();

        void set_read_timeout(std::chrono::steady_clock::duration const& dur);
        void set_write_timeout(std::chrono::steady_clock::duration const& dur);
        void set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur);

        std::chrono::steady_clock::duration read_timeout() const;
        std::chrono::steady_clock::duration write_timeout() const;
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
            return *cores_.front()->scheduler;
        }

        /// 取会话所属核的时间轮。
        timeout_scheduler&
        scheduler_for(std::size_t core_index) const noexcept
        {
            return *cores_[core_index]->scheduler;
        }

        listen_protocol
        protocol() const noexcept
        {
            return protocol_;
        }

        net::any_io_executor
        executor() const noexcept
        {
            return cores_.front()->executor;
        }

        std::vector<net::any_io_executor> executors() const noexcept;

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
            boost::intrusive::member_hook<session,
                                          boost::intrusive::list_member_hook<>,
                                          &session::sessions_hook_>>;

        /// 独立的 accept reactor：单线程只做 accept 与连接分发，不跑 session。
        /// 由 accept 线程与 impl 共同持有，确保 io_context 的生命周期长于 run()。
        struct accept_state
        {
            accept_state()
                : ioc(std::make_shared<net::io_context>())
                , executor(ioc->get_executor())
                , work(net::make_work_guard(ioc->get_executor()))
            {
            }

            std::shared_ptr<net::io_context> ioc;
            net::any_io_executor executor;
            net::executor_work_guard<net::io_context::executor_type> work;
            /// 仅在 accept 线程访问。
            std::unique_ptr<tcp::acceptor> acceptor;
            std::atomic<bool> listening { false };
        };

        /// 一个 worker 核的完整状态：单线程 io_context、时间轮与活跃会话。
        /// sessions 与 stopping 仅在所属核线程访问，不需要锁；ioc 由核线程与
        /// impl 共同持有，确保 io_context 的生命周期长于 run()。
        struct core_state
        {
            explicit core_state(std::size_t index)
                : ioc(std::make_shared<net::io_context>())
                , executor(ioc->get_executor())
                , work(net::make_work_guard(ioc->get_executor()))
                , scheduler(std::make_shared<timeout_scheduler>(
                      executor,
                      timeout_scheduler_options { .single_threaded = true }))
                , index(index)
            {
            }

            std::shared_ptr<net::io_context> ioc;
            net::any_io_executor executor;
            net::executor_work_guard<net::io_context::executor_type> work;
            std::shared_ptr<timeout_scheduler> scheduler;
            session_list sessions;
            bool stopping = false;

            std::size_t index = 0;
        };

        static std::vector<std::shared_ptr<core_state>>
        make_cores(std::size_t io_threads);

        /// 启动 accept 线程与每核工作线程；幂等，首次 run()/async_run() 时调用。
        void start_workers();

        /// 把已接受连接的原生句柄投递到指定核，由核线程构造 socket 与 session。
        void handoff_accepted(tcp::socket::native_handle_type fd,
                              std::size_t core_index,
                              tcp::endpoint const& remote_endp);

        net::awaitable<boost::system::error_code> co_accept();
        void unlink_session(session& s);

      private:
        std::shared_ptr<spdlog::logger> default_logger_;
        runtime_config_store config_;

        /// 独立 accept reactor 与每核 worker 的共享状态。
        std::shared_ptr<accept_state> accept_;

        /// cores_ 必须在依赖首个执行器的成员之前构造。
        std::vector<std::shared_ptr<core_state>> cores_;
        net::strand<net::any_io_executor> strand_;

        /// accept 线程与每核一个工作线程；通过 once_flag 幂等启动。
        std::once_flag workers_once_;
        std::atomic<bool> workers_started_ { false };
        std::thread accept_thread_;
        std::vector<std::thread> worker_threads_;

        /// 仅 accept 线程访问：按核轮转分发新连接。
        std::size_t next_core_ = 0;
        /// 活跃会话总数，供协调协程无锁等待排空；增减均发生在核线程。
        std::atomic<std::size_t> active_sessions_ { 0 };

        std::shared_ptr<router_impl> router_backend_;
        httplib::server::router router_;
        tcp::endpoint local_endpoint_;

        /// 活跃会话链表清空时通知，供 async_run() 排空等待。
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
        /// 客户端。仅配置期可替换（见 set_trusted_proxies 的线程安全说明），请求期
        /// 直接读取裸指针，不产生引用计数流量。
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
