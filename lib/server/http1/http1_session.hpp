#pragma once
#include "http/serializer.h"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "server/core/connection.hpp"
#include "server/read_buffer.hpp"
#include "server/router_impl.h"
#include "server/timeout_scheduler.hpp"
#include "stream/http_stream.hpp"
#include "util/request_arena.hpp"
#include "websocket/stream.hpp"
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/intrusive/list_hook.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace httplib::server
{

    class websocket_conn_impl;
    class http1_exchange;
    class trusted_proxies;

    /// HTTP/1 连接前端（与 http2_session 平级的前端实现）：只负责 HTTP/1 请求/响应、
    /// WebSocket 升级与 CONNECT 隧道、连接级写超时与请求/响应复用槽位；单个请求/响应的
    /// 协议交换由 http1_exchange 承担。传输协商（TLS / ALPN / h2c 前导）由中立的
    /// protocol_detector 完成后把连接交接过来。
    class http1_session
        : public std::enable_shared_from_this<http1_session>
        , public server_connection
    {
      public:
        // ---- 协议阶段状态：每个分支只持有该阶段的连接资源 ----
        struct http_state
        {
            httplib::detail::http_stream stream;
            // 空闲连接上的投机读取缓冲：作为连接成员保持跨请求稳定，
            // 常见小请求无需分配连接级 16KB 读缓冲。
            char speculative[512];

            explicit http_state(httplib::detail::http_stream&& s) : stream(std::move(s)) {}
        };

        struct websocket_state
        {
            std::shared_ptr<websocket_conn_impl> conn;

            explicit websocket_state(std::shared_ptr<websocket_conn_impl> c) : conn(std::move(c)) {}
        };

        struct proxy_state
        {
            // CONNECT 隧道是罕见路径：把解析器/上游 socket/请求放进按需分配的小对象，
            // 避免它们扩大每条普通连接的 state 联合体。
            struct details
            {
                tcp::resolver resolver;
                tcp::socket proxy_socket;
                request req;

                details(request&& r, net::any_io_executor ex) : resolver(ex), proxy_socket(ex), req(std::move(r)) {}
            };

            httplib::detail::http_stream stream;
            std::unique_ptr<details> details_;

            proxy_state(httplib::detail::http_stream&& s, request&& r, net::any_io_executor ex)
                : stream(std::move(s))
                , details_(std::make_unique<details>(std::move(r), std::move(ex)))
            {
            }

            // CONNECT 隧道握手响应：body_writer<false, proxy_state> 调这里。
            net::awaitable<void> write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec);
            net::awaitable<void> write(httplib::http::response_serializer& sr, boost::system::error_code& ec);
        };

        struct closed_state
        {
        };

        using state_t = std::variant<http_state, websocket_state, proxy_state, closed_state>;

        explicit http1_session(httplib::detail::http_stream stream,
                               std::shared_ptr<http_server::impl> server_impl,
                               std::size_t core_index = 0,
                               std::string prebuffer = {});
        ~http1_session();

      public:
        /// 中止本连接；必须在所属核线程上调用。
        void abort() override;
        net::awaitable<void> run() override;

        /// 本连接所属核的执行器；连接的启动与中止都投递到它上面执行。
        net::any_io_executor executor() const noexcept;

        /// 由所属核的空闲扫描器调用：等待读期间超过读超时则关闭底层 socket。
        void check_read_idle(std::chrono::steady_clock::time_point now) noexcept;

        // ---- 供 http1_exchange 使用（与 http2_session 的提交接口对称）----

        /// 服务端配置的可信代理集合，用于解析客户端真实地址。
        trusted_proxies const* get_trusted_proxies() const noexcept;

        /// 服务端配置的读 / 写超时。
        std::chrono::steady_clock::duration read_timeout() const noexcept;
        std::chrono::steady_clock::duration write_timeout() const noexcept;

        /// 当前连接是否处于 HTTP/1 请求处理阶段（状态已切换时为 false）。
        bool is_http_transport_active() const noexcept;

        /// 当前连接是否处于明文 HTTP/1 状态（同步合并写快路径的前提）。
        bool can_sync_write() const noexcept;

        /// 请求头解析阶段（或上一请求）遗留在连接读缓冲里的字节。
        std::size_t buffered_size() const noexcept;
        net::const_buffer buffered_data() const noexcept;
        void consume_buffered(std::size_t n) noexcept;

        /// 填满一次连接读缓冲；返回本次读到的字节数，0 表示 EOF 或错误（见 ec）。
        net::awaitable<std::size_t> fill_buffered(boost::system::error_code& ec);

        /// 直接从传输层读一次（供 Content-Length body 直读调用方缓冲）。
        net::awaitable<std::size_t> read_transport(net::mutable_buffer buf, boost::system::error_code& ec);

        /// 带连接级写超时地写出响应头 / 响应（HTTP/1 前端内部）。
        net::awaitable<void> write_transport_header(httplib::http::response_serializer& sr,
                                                    boost::system::error_code& ec);
        net::awaitable<void> write_transport_response(httplib::http::response_serializer& sr,
                                                      boost::system::error_code& ec);

        /// 非阻塞同步写出 response_serializer；true=写完或出错，false=需要异步续写。
        bool try_write_transport_sync(httplib::http::response_serializer& sr, boost::system::error_code& ec);

      private:
        // 每个阶段的 "then"：返回下一个 state，不分配任务对象。
        static net::awaitable<state_t> step(http1_session& self, http_state& st);
        static net::awaitable<state_t> step(http1_session& self, websocket_state& st);
        static net::awaitable<state_t> step(http1_session& self, proxy_state& st);
        static net::awaitable<state_t> step(http1_session& self, closed_state& st);

        /// 取出/原地复用本连接的 request 与 response；每 512 次请求重建一次以限制 arena 高水位。
        request& acquire_request(tcp::endpoint const& local_endp,
                                 tcp::endpoint const& remote_endp,
                                 bool is_ssl,
                                 std::uint64_t header_limit,
                                 std::uint64_t body_limit,
                                 httplib::form_data::param const* form_data_params);
        response& acquire_response(unsigned int version, bool keep_alive);

        // ---- 时间轮到期回调：在分片 strand 上触发，投递回所属核执行器后再处理 ----
        static void on_write_timeout(void* owner, std::uint64_t token);
        void handle_timeout(std::uint64_t token);

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        timeout_scheduler::entry write_timeout_entry_;
        std::atomic_bool abort_ = false;
        std::uint64_t write_timeout_token_ = 0;
        /// 最后一次读到数据的时刻与是否正在等待读；仅所属核线程访问。
        std::chrono::steady_clock::time_point last_activity_;
        bool awaiting_read_ = false;

        /// 连接级 arena：供复用的 request/response 字段集合、序列化器缓存使用，
        /// 跨 keep-alive 请求保留容量；每 512 次请求在请求边界重建槽位后 reset 一次，
        /// 防止长连接累积无界内存。必须声明在 state_ 与槽位之前（它们析构在前）。
        httplib::detail::request_arena connection_arena_;
        std::size_t http_requests_ = 0;

        /// 连接级复用的 request / response 槽位：首轮分配，后续 restart() 原地复用。
        /// 声明在 arena 之后，确保析构顺序先释放槽位再释放 arena。
        std::unique_ptr<request> req_slot_;
        std::unique_ptr<response> resp_slot_;

        /// 本连接的 HTTP/1 交换实现（成员对象，请求/响应通过别名 shared_ptr
        /// 与其共享连接生命周期）；request_parser / response_serializer 全在其内。
        std::unique_ptr<http1_exchange> exchange_;

        /// 连接级读缓冲：HTTP 头部与 chunked 分帧共用，固定容量，跨 keep-alive 请求保留
        /// 未消费的预读字节（管道化下一请求、body 前缀），也承接 protocol_detector 探测
        /// 期间读入的前导字节。存储按需从线程本地池借用：空闲等下一请求或常见小请求
        /// 走栈上投机读、不分配堆缓冲。必须声明在 state_ 之前：state_ 内的协议对象
        /// （如 websocket）不引用它。
        httplib::detail::fixed_read_buffer read_buffer_;

        /// 仅在所属核线程上访问（run()、时间轮回调与 abort()）。
        state_t state_;

        friend class http_server::impl;
        friend class worker_group;
    };

} // namespace httplib::server
