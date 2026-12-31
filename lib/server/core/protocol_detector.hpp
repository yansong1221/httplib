#pragma once
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/server.hpp"
#include "server/core/connection.hpp"
#include "server/read_buffer.hpp"
#include "server/timeout_scheduler.hpp"
#include "stream/http_stream.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <variant>

namespace httplib::server
{
    /**
     * @brief 协议无关的接入探测连接（HTTP/1 与 HTTP/2 前端的共同上游）。
     *
     * 只负责传输协商：混合监听的明文/TLS 探测、TLS 握手与 ALPN 选择、以及
     * HTTP/2 编译开启时的 h2c prior-knowledge 前导字节判定。完成判定后把已读入的
     * 前导字节作为 prebuffer 交接给平级的 @ref http1_session 或 @ref http2_session，
     * 自身随后以 closed_state 结束。协议前端之间互不感知、互不继承。
     *
     * 所有状态仅在连接所属核线程上访问；同核线程内通过
     * http_server::impl::handoff_connection() 摘旧挂新，active_sessions 计数不变。
     */
    class protocol_detector
        : public std::enable_shared_from_this<protocol_detector>
        , public server_connection
    {
      public:
        protocol_detector(tcp::socket&& socket, std::shared_ptr<http_server::impl> server_impl, std::size_t core_index);
        ~protocol_detector() override;

        protocol_detector(protocol_detector const&) = delete;
        protocol_detector& operator=(protocol_detector const&) = delete;

        // ---- server_connection ----
        net::awaitable<void> run() override;
        void abort() override;
        void check_read_idle(std::chrono::steady_clock::time_point now) noexcept override;

      private:
        struct plain_probe_state
        {
            httplib::detail::http_stream::plain_stream stream;

            explicit plain_probe_state(tcp::socket&& s) : stream(std::move(s)) {}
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

        struct closed_state
        {
        };

        using state_t = std::variant<plain_probe_state,
#ifdef HTTPLIB_ENABLED_SSL
                                     tls_handshake_state,
#endif
                                     closed_state>;

        static state_t make_initial_state(tcp::socket&& socket, http_server::impl const& server_impl);

        static net::awaitable<state_t> step(protocol_detector& self, plain_probe_state& st);
#ifdef HTTPLIB_ENABLED_SSL
        static net::awaitable<state_t> step(protocol_detector& self, tls_handshake_state& st);
#endif
        static net::awaitable<state_t> step(protocol_detector& self, closed_state& st);

        /// 取出探测期间读入缓冲的字节并归还读缓冲，作为前端的 prebuffer。
        static std::string take_buffered(httplib::detail::fixed_read_buffer& buffer);

        static void on_read_timeout(void* owner, std::uint64_t token);
        void handle_read_timeout(std::uint64_t token);

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        timeout_scheduler::entry read_timeout_entry_;
        std::uint64_t read_timeout_token_ = 0;
        std::atomic_bool abort_ = false;
        httplib::detail::fixed_read_buffer read_buffer_;
        state_t state_;
    };
} // namespace httplib::server
