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
#include "websocket/stream.hpp"
#include "timeout_scheduler.hpp"
#include "util/request_arena.hpp"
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
    class trusted_proxies;
    struct runtime_config;
    class server_request_parser;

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

                details(request&& r, net::any_io_executor ex)
                    : resolver(ex)
                    , proxy_socket(ex)
                    , req(std::move(r))
                {
                }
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

        using state_t = std::variant<
            detect_state,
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
        net::io_context::executor_type executor() const noexcept;

        // 连接级读取接口（对照 client 的 http_client::impl::async_read_some）
        // session 拥有当前协议阶段与本连接的读取超时；request::impl 的 lazy body
        // 读取与 header/body 解析都经由这里完成。调用方必须已经在所属核执行器上
        // （handler / session::step 的协程），这里直接执行底层 I/O，不再额外
        // co_spawn，避免每次读写都分配一层协程帧；debug 构建下入口会断言当前
        // 协程 executor 与所属核执行器一致，跨执行器调用会直接触发断言。
        //
        // 请求解析由 llhttp 驱动的 server_request_parser 完成：头部读完后停在头部
        // 结束处，body 由这里按分帧模式直接写入调用方目标缓冲（Content-Length 直读，
        // chunked 只经 llhttp 解帧），未消费字节留在连接级固定读缓冲中供下一请求复用。
        // 头部读取在 step(http_state&) 内原地展开，不再每请求多套一层协程帧。
        net::awaitable<void> read_some(server_request_parser& parser, boost::system::error_code& ec);

        // ---- 连接级写入接口（与读取接口对称，内部统一带写超时）----
        // response 的 stream_writer 与 connection 的全量回写都经由这里调用。
        // 实现同样在 session.cpp（serializer 恒为服务端 response_serializer）；
        // 与读取接口一样要求调用方位于所属核执行器上，debug 构建下入口有断言。
        net::awaitable<void> write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec);
        net::awaitable<void> write(httplib::http::response_serializer& sr, boost::system::error_code& ec);

        /// 同步写快路径：非阻塞 socket 一次 write_some 能写完（绝大多数小响应）时直接完成，
        /// 跳过协程帧、async_compose 包装与写超时排程。返回 false 表示需要回退异步写
        /// （EAGAIN/部分写出，或 TLS 流）；此时已写出的字节已计入序列化器状态。
        bool try_write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec);
        bool try_write(httplib::http::response_serializer& sr, boost::system::error_code& ec);

        /// 整响应同步写尝试：非 TLS 且走合并写快路径时直接同步完成，返回 done；需要异步
        /// 续写返回 resume（由 resume_write_response 补完）；无法走快路径返回 fallback，
        /// 调用方回退 async_write。
        enum class sync_write_status
        {
            fallback,
            done,
            resume,
        };
        sync_write_status try_write_response(request const& req,
                                             response& resp,
                                             runtime_config const* config,
                                             boost::system::error_code& ec);
        net::awaitable<boost::system::error_code> resume_write_response(response& resp, runtime_config const* config);

        // 读取/写入配置由本连接统一提供（request 的 reader_ / response 的 session_ 均经此取值）。
        std::uint64_t body_limit() const;
        trusted_proxies const* get_trusted_proxies() const;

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

        net::awaitable<bool> async_write(request const& req, response& resp, runtime_config const* config);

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
    };

} // namespace httplib::server
