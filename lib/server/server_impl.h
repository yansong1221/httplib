#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/async_event.hpp"
#include "router_impl.h"
#include "session.hpp"
#include "trusted_proxies.hpp"
#include "util/snapshot_store.hpp"
#include "worker_group.h"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <cstddef>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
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

        explicit impl(std::size_t io_threads);
        impl(net::any_io_executor const& ex, std::size_t concurrency);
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
        /// 当前线程是否为服务器自己创建的 worker 线程（借用模式恒为 false）。
        bool on_internal_thread() const noexcept;
        /// 执行器是否归调用方所有（借用模式）。
        bool
        borrowed_executor() const noexcept
        {
            return workers_.borrowed();
        }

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

        http_server::compress_predicate const&
        get_compress_predicate() const noexcept
        {
            return *compress_.load();
        }

        httplib::form_data::param const*
        get_form_data_params() const noexcept
        {
            return form_data_.load();
        }

        timeout_scheduler&
        scheduler() const noexcept
        {
            return *workers_.core(0).scheduler;
        }

        /// 取会话所属核的时间轮。
        timeout_scheduler&
        scheduler_for(std::size_t core_index) const noexcept
        {
            return *workers_.core(core_index).scheduler;
        }

        listen_protocol
        protocol() const noexcept
        {
            return protocol_;
        }

        net::any_io_executor
        executor() const noexcept
        {
            return workers_.executor();
        }

        std::vector<net::any_io_executor> executors() const noexcept;

        spdlog::logger*
        get_logger() const noexcept
        {
            return logger_.load()->get();
        }

        std::shared_ptr<spdlog::logger>
        shared_logger() const
        {
            return *logger_.load();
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
        /// 在指定核线程上就地完成 socket 接管、session 注册与运行。
        void install_session(tcp::socket::native_handle_type fd,
                             std::size_t core_index,
                             tcp::endpoint const& remote_endp);

        /// 每核接受循环：只在本核 acceptor 上接受连接，就地登记本核 session。
        net::awaitable<boost::system::error_code> accept_loop_core(std::size_t core_index);

        void unlink_session(session& s);

      private:
        using logger_store = httplib::detail::snapshot_store<std::shared_ptr<spdlog::logger>>;
        using compress_store = httplib::detail::snapshot_store<http_server::compress_predicate>;
        using form_data_store = httplib::detail::snapshot_store<httplib::form_data::param>;

        std::shared_ptr<spdlog::logger> default_logger_;
        /// 三个互不相关的运行期可替换配置各自独立发布，读侧无锁且零引用计数。
        logger_store logger_;
        compress_store compress_;
        form_data_store form_data_;

        /// 每核 worker 状态与全部线程的所有权/生命周期。
        /// 必须在依赖首个执行器的成员之前构造。
        worker_group workers_;
        /// 仍有活跃会话的核数：每核自己维护普通计数，只在 0↔1 转换时碰这条
        /// 原子量，避免每条连接建立/关闭都争用同一条全局缓存行。
        std::atomic<std::size_t> active_cores_ { 0 };

        std::shared_ptr<router_impl> router_backend_;
        httplib::server::router router_;
        tcp::endpoint local_endpoint_;

        /// 活跃核数归零时通知，供 async_run() 排空等待。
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
