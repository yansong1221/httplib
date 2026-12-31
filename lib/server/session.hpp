#pragma once
#include "http/serializer.h"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "read_buffer.hpp"
#include "router_impl.h"
#include "stream/http_stream.hpp"
#include "timeout_scheduler.hpp"
#include "util/request_arena.hpp"
#include "websocket/stream.hpp"
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/intrusive/list_hook.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

namespace httplib::server
{

    class websocket_conn_impl;
    class http1_exchange;

    /// HTTP/1 连接前端：只负责传输阶段（探测 / TLS / WebSocket / CONNECT 隧道）、
    /// 连接级超时与请求/响应复用槽位；单个请求/响应的协议交换由 http1_exchange 承担。
    class session : public std::enable_shared_from_this<session>
    {
      public:
        // ---- 协议阶段状态：每个分支只持有该阶段的连接资源 ----
        struct detect_state
        {
            httplib::detail::http_stream::plain_stream stream;

            explicit detect_state(tcp::socket&& s) : stream(std::move(s)) {}
        };

#ifdef HTTPLIB_ENABLED_SSL
        struct tls_handshake_state
        {
            // TLS 握手是瞬态阶段，堆持有大尺寸 TLS stream 以缩小所有连接的 state 联合体。
            std::unique_ptr<httplib::detail::http_stream::tls_stream> stream;

            explicit tls_handshake_state(httplib::detail::http_stream::tls_stream&& s)
                : stream(std::make_unique<httplib::detail::http_stream::tls_stream>(std::move(s)))
            {
            }
        };
#endif

        struct http_state
        {
            httplib::detail::http_stream stream;
            // 空闲连接上的投机读取缓冲：作为连接成员保持跨请求稳定，使请求头值
            // 可直接借用其中字节，且无需为常见小请求分配连接级 16KB 读缓冲。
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

        using state_t = std::variant<detect_state,
#ifdef HTTPLIB_ENABLED_SSL
                                     tls_handshake_state,
#endif
                                     http_state,
                                     websocket_state,
                                     proxy_state,
                                     closed_state>;

        explicit session(tcp::socket&& stream,
                         std::shared_ptr<http_server::impl> server_impl,
                         std::size_t core_index = 0);
        ~session();

      public:
        /// 中止本连接；必须在所属核线程上调用。
        void abort();
        net::awaitable<void> run();

        /// 本连接所属核的执行器；连接的启动与中止都投递到它上面执行。
        net::any_io_executor executor() const noexcept;

        /// 由所属核的空闲扫描器调用：等待读期间超过读超时则关闭底层 socket。
        void check_read_idle(std::chrono::steady_clock::time_point now) noexcept;

      private:
        static state_t make_initial_state(tcp::socket&& stream, http_server::impl const& server_impl);

        // 每个阶段的 "then"：返回下一个 state，不分配任务对象。
        static net::awaitable<state_t> step(session& self, detect_state& st);
#ifdef HTTPLIB_ENABLED_SSL
        static net::awaitable<state_t> step(session& self, tls_handshake_state& st);
#endif
        static net::awaitable<state_t> step(session& self, http_state& st);
        static net::awaitable<state_t> step(session& self, websocket_state& st);
        static net::awaitable<state_t> step(session& self, proxy_state& st);
        static net::awaitable<state_t> step(session& self, closed_state& st);

        /// 取出/原地复用本连接的 request 与 response；每 512 次请求重建一次以限制 arena 高水位。
        request& acquire_request(tcp::endpoint const& local_endp,
                                 tcp::endpoint const& remote_endp,
                                 bool is_ssl,
                                 std::uint64_t header_limit,
                                 std::uint64_t body_limit,
                                 httplib::form_data::param const* form_data_params);
        response& acquire_response(unsigned int version, bool keep_alive);

        // 超时配置仅供以上模板内部使用（server_impl_->xxx 定义见 session.cpp）。
        std::chrono::steady_clock::duration read_timeout() const;
        std::chrono::steady_clock::duration write_timeout() const;

        /// 为连接上某类 I/O 挂上时间轮超时；析构时无条件取消。
        class timeout_scope
        {
          public:
            timeout_scope(timeout_scheduler::entry& entry,
                          std::uint64_t& token_slot,
                          std::chrono::steady_clock::duration timeout)
                : entry_(entry)
                , token_slot_(token_slot)
            {
                entry_.schedule_after(timeout, ++token_slot_);
            }

            timeout_scope(timeout_scope const&) = delete;
            timeout_scope& operator=(timeout_scope const&) = delete;

            ~timeout_scope() noexcept
            {
                entry_.cancel();
                ++token_slot_;
            }

          private:
            timeout_scheduler::entry& entry_;
            std::uint64_t& token_slot_;
        };

        /// 超时节点的读/写类别，用于选择对应的 token 槽位。
        enum class timeout_kind
        {
            read,
            write,
        };

        // ---- 时间轮到期回调：在分片 strand 上触发，投递回所属核执行器后再处理 ----
        static void on_read_timeout(void* owner, std::uint64_t token);
        static void on_write_timeout(void* owner, std::uint64_t token);
        void handle_timeout(std::uint64_t token, timeout_kind kind);

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        std::size_t core_index_ = 0;
        timeout_scheduler::entry read_timeout_entry_;
        timeout_scheduler::entry write_timeout_entry_;
        std::atomic_bool abort_ = false;
        std::uint64_t read_timeout_token_ = 0;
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

        /// 连接级读缓冲：TLS 探测/握手与 HTTP 头部、chunked 分帧共用，固定容量，
        /// 跨 keep-alive 请求保留未消费的预读字节（管道化下一请求、body 前缀）。
        /// 存储按需从线程本地池借用：空闲等下一请求时不持有，常见小请求走栈上
        /// 投机读、完全不分配。必须声明在 state_ 之前：state_ 内的协议对象
        /// （如 websocket）不引用它。
        httplib::detail::fixed_read_buffer read_buffer_;

        /// 仅在所属核线程上访问（run()、时间轮回调与 abort()）。
        state_t state_;

        /// 用于挂入所属核的活跃会话侵入式链表；链表只在该核线程访问，无锁。
        boost::intrusive::list_member_hook<> sessions_hook_;

        friend class http_server::impl;
        friend class worker_group;
        friend class http1_exchange;
    };

} // namespace httplib::server
