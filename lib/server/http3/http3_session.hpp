#pragma once
#include "http/http3_bridge.hpp"
#include "http3_exchange.hpp"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/server.hpp"
#include "server/core/connection.hpp"
#include "server/core/read_idle.hpp"
#include "server/core/session_stream_callbacks.hpp"
#include "server/core/timeout_scheduler.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace httplib::server
{
    class quic_listener;

    /**
     * @brief HTTP/3 服务端连接前端（QUIC over UDP）。
     *
     * 与 HTTP/1、HTTP/2 并列继承 @ref server_connection：由 @ref quic_listener 把
     * 发往本连接的数据报投递到 @ref receive_packet，桥接器驱动 ngtcp2/nghttp3 完成
     * 握手、HTTP/3 帧编解码与流控；每条请求流创建一个 @ref http3_exchange 并
     * co_spawn 独立的 handler 协程，调用协议无关的 dispatcher。
     *
     * 所有状态仅在连接所属核线程上访问：数据报接收、定时器与 handler 协程都在
     * 同一执行器上串行，不对桥接器加锁。
     */
    class http3_session
        : public std::enable_shared_from_this<http3_session>
        , public server_connection
        , public session_stream_callbacks<http3_session, http3_exchange, std::int64_t>
        , private httplib::http::http3_bridge::host
    {
      public:
        http3_session(std::shared_ptr<http_server::impl> server_impl,
                      std::size_t core_index,
                      std::shared_ptr<quic_listener> listener,
                      std::vector<unsigned char> initial_packet,
                      std::vector<unsigned char> retry_odcid,
                      net::ip::udp::endpoint local_endpoint,
                      net::ip::udp::endpoint remote_endpoint);
        ~http3_session() override;

        http3_session(http3_session const&) = delete;
        http3_session& operator=(http3_session const&) = delete;

        /// 桥接器是否初始化成功。
        bool initialized() const noexcept;

        /**
         * @brief 注册连接 ID 并处理首个 Initial 数据报；返回会话是否仍存活。
         *
         * 必须在共享指针建立之后、投递 @ref run 之前由监听器在核线程上调用。
         */
        bool start();

        /// 收到发往本连接的一个 UDP 数据报（仅所属核线程调用）。
        void receive_packet(unsigned char const* data, std::size_t len) noexcept;

        bool
        is_closed() const noexcept
        {
            return closed_;
        }

        // ---- server_connection ----
        net::awaitable<void> run() override;
        void abort() override;
        void check_read_idle(std::chrono::steady_clock::time_point now) noexcept override;

        // ---- 供 http3_exchange 使用 ----
        net::any_io_executor executor() const noexcept;
        timeout_scheduler& scheduler() const noexcept;
        std::chrono::steady_clock::duration read_timeout() const noexcept;
        std::chrono::steady_clock::duration write_timeout() const noexcept;
        trusted_proxies const* get_trusted_proxies() const noexcept;

        bool submit_response(std::int64_t stream_id,
                             httplib::http::response_message const& msg,
                             bool end_stream_with_headers) noexcept;
        bool submit_informational(std::int64_t stream_id, httplib::http::response_message const& msg) noexcept;
        bool resume_response_data(std::int64_t stream_id) noexcept;
        void wake_writer() noexcept;
        void consume_request_data(std::int64_t stream_id, std::size_t n) noexcept;
        void reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept;
        void cancel_stream(std::int64_t stream_id) noexcept;

      private:
        friend class session_stream_callbacks<http3_session, http3_exchange, std::int64_t>;

        /// 传输层是否已失效（请求流回调的共用前置判断，见 session_stream_callbacks）。
        bool
        transport_dead() const noexcept
        {
            return transport_closed_ || closed_;
        }

        // ---- http3_bridge::host ----
        void on_send_packet(unsigned char const* data, std::size_t len) override;
        void on_handshake_complete() override;
        void on_headers_begin(std::int64_t stream_id, bool trailers) override;
        void on_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool trailers) override;
        void on_headers_complete(std::int64_t stream_id, bool trailers, bool end_stream) override;
        void on_data(std::int64_t stream_id, unsigned char const* data, std::size_t len) override;
        void on_end_stream(std::int64_t stream_id) override;
        void on_stream_close(std::int64_t stream_id, std::uint64_t error_code) override;
        void on_stream_reset(std::int64_t stream_id, std::uint64_t error_code) override;
        void on_stream_stop_sending(std::int64_t stream_id, std::uint64_t error_code) override;
        std::ptrdiff_t on_read_stream_data_direct(std::int64_t stream_id,
                                                  unsigned char const** data,
                                                  std::size_t length,
                                                  std::uint32_t* flags,
                                                  std::shared_ptr<void>& owner) override;
        void on_direct_bytes_queued(std::int64_t stream_id, std::size_t len) override;
        void on_direct_bytes_written(std::int64_t stream_id, std::size_t len) override;
        void on_stream_data_acked(std::int64_t stream_id, std::size_t len) override;
        void on_add_connection_id(unsigned char const* cid, std::size_t len) override;
        void on_remove_connection_id(unsigned char const* cid, std::size_t len) override;
        void on_connection_closed() override;

        net::awaitable<void> run_stream(std::shared_ptr<http3_exchange> exchange);
        http3_exchange* find_stream(std::int64_t stream_id) noexcept;
        void start_stream(std::shared_ptr<http3_exchange> exchange);
        void reject_stream(std::int64_t stream_id, unsigned int status_code) noexcept;
        void flush_pending_actions() noexcept;
        void wake_run() noexcept;
        void register_cids();
        void unregister_cids() noexcept;
        void close_transport() noexcept;

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        std::shared_ptr<quic_listener> listener_;
        std::unique_ptr<httplib::http::http3_bridge> bridge_;
        std::unordered_map<std::int64_t, std::shared_ptr<http3_exchange>> streams_;
        std::unordered_set<std::string> cids_;
        std::vector<unsigned char> initial_packet_;
        net::ip::udp::endpoint local_udp_endpoint_;
        net::ip::udp::endpoint remote_udp_endpoint_;
        tcp::endpoint local_endpoint_;
        tcp::endpoint remote_endpoint_;

        net::steady_timer expiry_timer_;
        bool flush_requested_ = false;
        std::size_t pending_connection_credit_ = 0;
        std::vector<std::pair<std::int64_t, unsigned int>> pending_rejects_;
        std::vector<std::pair<std::int64_t, std::uint64_t>> pending_resets_;
        std::size_t pending_handlers_ = 0;
        bool aborting_ = false;
        bool closed_ = false;
        bool transport_closed_ = false;

        /// 连接级读空闲判定状态（仅所属核线程访问）。
        detail::read_idle_watcher read_idle_;
    };
} // namespace httplib::server
