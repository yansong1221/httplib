#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/async_event.hpp"
#include "router_impl.h"
#include "server/core/server_context.hpp"
#include "server/core/trusted_proxies.hpp"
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
#include <string>
#include <string_view>
#include <vector>

struct ssl_ctx_st;

namespace httplib::server
{
    class http2_session;
    class http2_exchange;
    class http3_session;
    class quic_listener;
    class protocol_detector;

    class http_server::impl
        : public server_context
        , public std::enable_shared_from_this<http_server::impl>
    {
      public:
        enum class listen_transport
        {
            plain,
            tls,
            detect
        };

        explicit impl(std::size_t io_threads);
        impl(net::any_io_executor const& ex, std::size_t concurrency);
        ~impl();

      public:
        void listen(std::string_view host, uint16_t port, http_protocol protocols);
        void listen_tls(std::string_view host, uint16_t port, http_protocol protocols);

      private:
        void listen_impl(std::string_view host, uint16_t port, listen_transport transport, http_protocol protocols);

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
        void set_alt_svc(bool enabled);

        /// 监听含 http3 且自动注入开启时的 Alt-Svc 头值；否则为空。
        std::string_view
        alt_svc_header() const noexcept
        {
            return alt_svc_header_;
        }

#ifdef HTTPLIB_ENABLED_HTTP3
        /// 供 HTTP/3 连接使用的 QUIC SSL_CTX（TLS 1.3 + ALPN h3）。
        ssl_ctx_st* quic_ssl_ctx() const noexcept;
#endif

        tcp::endpoint const& local_endpoint() const;

        using server_context::set_compress_content_types;
        using server_context::set_form_data_params;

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

        listen_transport
        transport() const noexcept
        {
            return transport_;
        }

        http_protocol
        protocols() const noexcept
        {
            return protocols_;
        }

        net::any_io_executor
        executor() const noexcept
        {
            return workers_.executor();
        }

        std::vector<net::any_io_executor> executors() const noexcept;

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

        /// 把已注册的连接交给其 run() 协程执行（调用方已完成链表挂入与计数）。
        void spawn_connection(std::shared_ptr<server_connection> conn, tcp::endpoint const& remote_endp);

        /// 协议协商/升级时的连接对象交接：同核线程内摘旧挂新，active_sessions 计数保持不变。
        void handoff_connection(server_connection& old_conn,
                                std::shared_ptr<server_connection> new_conn,
                                tcp::endpoint const& remote_endp);

        /// 每核接受循环：只在本核 acceptor 上接受连接，就地登记本核 session。
        net::awaitable<boost::system::error_code> accept_loop_core(std::size_t core_index);

        /// 在核线程上登记一个新建立的 UDP/QUIC 会话并启动其 run() 协程。
        void install_udp_session(std::shared_ptr<http3_session> session, tcp::endpoint const& remote_endp);

        /// 取消除 except_core 之外所有核的 TCP/UDP 监听循环（致命错误时用）。
        void cancel_listen_loops(std::size_t except_core);

        /// 根据当前监听协议与端口重算 Alt-Svc 头值。
        void refresh_alt_svc_header();

        void unlink_session(server_connection& s);

      private:
        /// 每核 worker 状态与全部线程的所有权/生命周期。
        /// 必须在依赖首个执行器的成员之前构造。
        worker_group workers_;
        /// 仍有活跃会话的核数：每核自己维护普通计数，只在 0↔1 转换时碰这条
        /// 原子量，避免每条连接建立/关闭都争用同一条全局缓存行。
        std::atomic<std::size_t> active_cores_ { 0 };

        httplib::server::router router_;
        tcp::endpoint local_endpoint_;

        /// 活跃核数归零时通知，供 async_run() 排空等待。
        util::async_event session_event_;

        std::atomic<bool> running_ = false;

        /// Closed by `async_run()` when it exits; awaited by `async_stop()`.
        util::async_event stop_event_;

#ifdef HTTPLIB_ENABLED_SSL
        /// 仅配置期写（set_ssl / use_ssl），连接期只读。
        std::shared_ptr<ssl::context> ssl_context_;
#ifdef HTTPLIB_ENABLED_HTTP3
        /// QUIC 专用 SSL_CTX（TLS 1.3、ALPN h3）；与 ssl_context_ 同时由 use_ssl 建立。
        std::shared_ptr<ssl::context> quic_ssl_context_;
#endif
#endif
        /// 仅配置期写（listen / listen_tls），连接期只读。
        listen_transport transport_ = listen_transport::plain;
        /// 监听端口允许的 HTTP 协议集合；连接期只读。
        http_protocol protocols_ = http_protocol::http1;
        /// 是否在 HTTP/1、HTTP/2 响应中自动注入 Alt-Svc；配置期写。
        bool alt_svc_enabled_ = true;
        /// 预计算的 Alt-Svc 头值（监听含 http3 且自动注入开启时非空）。
        std::string alt_svc_header_;

        friend class websocket_conn_impl;
        friend class protocol_detector;
        friend class http1_session;
        friend class http2_session;
        friend class http2_exchange;
        friend class http3_session;
        friend class quic_listener;
    };

} // namespace httplib::server
