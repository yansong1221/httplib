#pragma once
#include "client/core/frontend_base.hpp"
#include "client/http3/quic_connection.hpp"
#include "http/http3_bridge.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string_view>
#include <unordered_map>

namespace httplib::client
{
    class http3_exchange;

    /**
     * @brief HTTP/3 客户端连接前端（QUIC prior-knowledge，仅显式 http3 协议）。
     *
     * 基于 @ref quic_connection 维护单条 QUIC 连接：strand 上的唯一循环同时负责
     * UDP 数据报接收、桥接器 flush 与 QUIC 定时器；多路复用由 begin_exchange() 为
     * 每个请求创建独立 @ref http3_exchange。连接惰性建立：首个 begin_exchange 时
     * 建 UDP 传输并等待 QUIC/TLS 握手完成（含 HTTP/3 控制流建立）后才返回交换。
     * 断连（空闲超时/致命错误）后下次 begin_exchange 自动重连并替换内部会话。
     */
    class http3_frontend final
        : public client_frontend_base<http3_frontend, quic_connection>
        , private httplib::http::http3_bridge::host
    {
      public:
        explicit http3_frontend(std::shared_ptr<quic_connection> connection);
        ~http3_frontend() override;

        http3_frontend(http3_frontend const&) = delete;
        http3_frontend& operator=(http3_frontend const&) = delete;

        // ---- client_frontend ----
        bool is_open() const override;
        bool has_active_session() const override;
        net::awaitable<void> async_close() override;
        net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                        boost::system::error_code& ec) override;

        // ---- 供 http3_exchange 使用（调用方必须已在 strand 上）----
        net::awaitable<void> ensure_session(boost::system::error_code& ec);
        std::int64_t submit_request(http3_exchange& ex,
                                    httplib::http::request_message const& msg,
                                    bool headers_only,
                                    boost::system::error_code& ec);
        void wake_writer() noexcept;
        void resume_stream_data(std::int64_t stream_id) noexcept;
        void consume_response_data(std::int64_t stream_id, std::size_t n, bool stream_closed) noexcept;
        void consume_connection_data(std::size_t n) noexcept;
        void reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept;
        void unregister_exchange(http3_exchange* ex, std::int64_t stream_id) noexcept;
        void release_exchange_accounting() noexcept;
        net::awaitable<void> reset_session_for_retry();

      private:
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

        struct connect_attempt
        {
            explicit connect_attempt(net::any_io_executor ex) : done(std::move(ex)) {}

            httplib::util::async_event done;
            boost::system::error_code ec;
        };

        std::shared_ptr<http3_exchange> find_stream(std::int64_t stream_id);
        net::awaitable<void> start_session(boost::system::error_code& ec);
        net::awaitable<void> run_loop(std::uint64_t generation);
        net::awaitable<boost::system::error_code> loop_body(std::uint64_t generation);
        void finish_loop(std::uint64_t generation, boost::system::error_code ec);
        void close_session(boost::system::error_code ec);
        net::awaitable<void> wait_loop_idle();

      private:
        std::unique_ptr<httplib::http::http3_bridge> bridge_;
        std::unordered_map<std::int64_t, std::weak_ptr<http3_exchange>> streams_;
        std::unordered_map<http3_exchange*, std::weak_ptr<http3_exchange>> exchanges_;

        httplib::util::async_event handshake_event_;
        httplib::util::async_event loop_done_event_;
        net::steady_timer wake_timer_;

        std::shared_ptr<connect_attempt> connecting_;
        std::uint64_t generation_ = 0;
        bool loop_running_ = false;
        bool session_active_ = false;
        bool flush_requested_ = false;

        std::atomic<std::size_t> active_exchanges_ { 0 };
    };
} // namespace httplib::client
