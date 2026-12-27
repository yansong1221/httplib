#pragma once
#include "beast_alias.hpp"
#include "http/fields.hpp"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "router_impl.h"
#include "stream/http_stream.hpp"
#include "stream/websocket_stream.hpp"
#include "timeout_scheduler.hpp"
#include "util/inline_buffer_allocator.hpp"
#include "util/request_arena.hpp"
#include <array>
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/intrusive/list_hook.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace httplib::server
{

    class websocket_conn_impl;
    class trusted_proxies;
    struct runtime_config;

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
            template <typename Serializer>
            net::awaitable<void>
            write_header(Serializer& sr, boost::system::error_code& ec)
            {
                co_await http::async_write_header(stream, sr, util::net_awaitable[ec]);
            }

            template <typename Serializer>
            net::awaitable<void>
            write_some(Serializer& sr, boost::system::error_code& ec)
            {
                co_await http::async_write_some(stream, sr, util::net_awaitable[ec]);
            }

            template <typename Serializer>
            net::awaitable<void>
            write(Serializer& sr, boost::system::error_code& ec)
            {
                co_await http::async_write(stream, sr, util::net_awaitable[ec]);
            }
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

        explicit session(net::any_io_executor ex,
                         tcp::socket&& stream,
                         std::shared_ptr<http_server::impl> server_impl,
                         std::size_t core_index = 0);
        ~session();

      public:
        void abort();
        net::awaitable<void> run();

        /// 本连接绑定的 strand executor；连接的启动与中止都投递到它上面执行。
        net::any_io_executor
        executor() const noexcept
        {
            return executor_;
        }

        // 连接级读取接口（对照 client 的 http_client::impl::async_read_some）
        // session 拥有当前协议阶段与本连接的读取超时；request::impl 的 lazy body
        // 读取与 header/body 解析都经由这里完成。调用方必须已经在连接 strand 上
        // （handler / session::step 的协程），这里直接执行 Beast I/O，不再额外
        // co_spawn，避免每次读写都分配一层协程帧；debug 构建下入口会断言当前
        // 协程 executor 与 executor_ 一致，跨 strand 调用会直接触发断言。
        //
        // 参数类型固定（header 用 empty_body、body 用 buffer_body），实现放在
        // session.cpp：Beast 的 async_read/write 操作链按 Stream×Parser 类型实例化，
        // 没有理由让每个包含本头的 TU 各展开一遍。
        net::awaitable<void> read_header(httplib::detail::request_parser<http::empty_body>& parser,
                                         boost::system::error_code& ec);
        net::awaitable<void> read_some(httplib::detail::request_parser<http::buffer_body>& parser,
                                       boost::system::error_code& ec);

        // ---- 连接级写入接口（与读取接口对称，内部统一带写超时）----
        // response 的 stream_writer 与 connection 的全量回写都经由这里调用。
        // 实现同样在 session.cpp（serializer 恒为 serializer<false, buffer_body>）；
        // 与读取接口一样要求调用方位于连接 strand 上，debug 构建下入口有断言。
        net::awaitable<void> write_header(httplib::detail::response_serializer<http::buffer_body>& sr,
                                          boost::system::error_code& ec);
        net::awaitable<void> write_some(httplib::detail::response_serializer<http::buffer_body>& sr,
                                        boost::system::error_code& ec);
        net::awaitable<void> write(httplib::detail::response_serializer<http::buffer_body>& sr,
                                   boost::system::error_code& ec);

        // 读取/写入配置由本连接统一提供（request 的 reader_ / response 的 session_ 均经此取值）。
        std::uint64_t body_limit() const;
        trusted_proxies const* get_trusted_proxies() const;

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

        // ---- 时间轮到期回调：在分片 strand 上触发，投递回连接 strand 后再处理 ----
        static void on_read_timeout(void* owner, std::uint64_t token);
        static void on_write_timeout(void* owner, std::uint64_t token);
        void handle_timeout(std::uint64_t token, timeout_kind kind);

      private:
        net::any_io_executor executor_;
        std::shared_ptr<http_server::impl> server_impl_;
        std::size_t core_index_ = 0;
        timeout_scheduler::entry read_timeout_entry_;
        timeout_scheduler::entry write_timeout_entry_;
        std::atomic_bool abort_ = false;
        std::uint64_t read_timeout_token_ = 0;
        std::uint64_t write_timeout_token_ = 0;

        /// 请求级 arena，在 HTTP 请求循环每轮开始前 reset；必须声明在 header_parser_
        /// 与 state_ 之前（先析构后两者），因为它们持有的字段集合/请求对象可能分配
        /// 自该 arena。
        httplib::detail::request_arena request_arena_;

        /// 读缓冲的内联存储：覆盖常规小请求的首次 512 字节分配，更大请求自动扩容到堆。
        /// 必须声明在 buffer_ 之前，保证 buffer_ 析构时仍可访问它。
        alignas(std::max_align_t) std::array<std::byte, 512> read_buffer_;
        beast::basic_flat_buffer<httplib::detail::inline_buffer_allocator<char>> buffer_;
        std::optional<httplib::detail::request_parser<http::empty_body>> header_parser_;

        /// 仅在 executor_（strand）上访问；abort_ 可能来自任意线程。
        state_t state_;

        /// 用于挂入 http_server::impl 所属核的活跃会话侵入式链表，由 core_state::sessions_mutex 保护。
        boost::intrusive::list_member_hook<> sessions_hook_;

        friend class http_server::impl;
    };

} // namespace httplib::server
