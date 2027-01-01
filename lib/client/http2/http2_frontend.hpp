#pragma once
#include "client/core/connection.hpp"
#include "client/core/frontend_base.hpp"
#include "client/http2/http2_bridge.hpp"
#include "http/http2_output_queue.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace httplib::client
{
    class http2_exchange;

    /**
     * @brief HTTP/2 客户端连接前端（h2c prior-knowledge 与 TLS ALPN h2）。
     *
     * 基于共享的 @ref client_connection 维护单条 HTTP/2 连接：strand 上运行读循环
     * （async_read_some → bridge receive）与写循环（flush_event_ 唤醒 → bridge
     * serialize → async_write_some）；多路复用由 begin_exchange() 为每个请求创建独立
     * @ref http2_exchange，可同时存在多条并发流与多个 lazy writer/reader。
     *
     * 连接惰性建立（首个 begin_exchange 时）：明文直接发送连接前言，TLS 必须通过
     * ALPN 协商出 `h2`，否则返回 `protocol_not_supported` 并关闭连接。断连后下次
     * begin_exchange 自动重连并替换内部 nghttp2 会话。
     */
    class http2_frontend final
        : public client_frontend_base<http2_frontend>
        , private http2_bridge::host
    {
      public:
        explicit http2_frontend(std::shared_ptr<client_connection> connection);
        ~http2_frontend() override;

        http2_frontend(http2_frontend const&) = delete;
        http2_frontend& operator=(http2_frontend const&) = delete;

        // ---- client_frontend ----
        bool is_open() const override;
        bool has_active_session() const override;
        net::awaitable<void> async_close() override;
        net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                        boost::system::error_code& ec) override;

        // ---- 供 http2_exchange 使用（调用方必须已在 strand 上）----
        net::awaitable<void> ensure_session(boost::system::error_code& ec);
        std::int32_t submit_request(http2_exchange& ex,
                                    httplib::http::request_message const& msg,
                                    bool headers_only,
                                    boost::system::error_code& ec);
        void wake_writer() noexcept;
        void resume_stream_data(std::int32_t stream_id) noexcept;
        void consume_response_data(std::int32_t stream_id, std::size_t n, bool stream_closed) noexcept;
        void consume_connection_data(std::size_t n) noexcept;
        void reset_stream(std::int32_t stream_id, std::uint32_t error_code) noexcept;
        void unregister_exchange(http2_exchange* ex, std::int32_t stream_id) noexcept;
        void release_exchange_accounting() noexcept;
        bool
        session_active() const noexcept
        {
            return session_active_;
        }
        net::awaitable<void> reset_session_for_retry();

      private:
        // ---- http2_bridge::host ----
        void on_headers_begin(std::int32_t stream_id, bool trailers) override;
        void on_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers) override;
        void on_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream) override;
        void on_data(std::int32_t stream_id, unsigned char const* data, std::size_t len) override;
        void on_end_stream(std::int32_t stream_id) override;
        void on_stream_close(std::int32_t stream_id, std::uint32_t error_code) override;
        std::ptrdiff_t on_read_stream_data(std::int32_t stream_id,
                                           unsigned char* buf,
                                           std::size_t length,
                                           std::uint32_t* flags) override;
        bool
        direct_data_enabled() const noexcept override
        {
            return true;
        }
        std::ptrdiff_t on_read_stream_data_direct(std::int32_t stream_id,
                                                  unsigned char const** data,
                                                  std::size_t length,
                                                  std::uint32_t* flags,
                                                  std::shared_ptr<void>& owner) override;
        bool on_queued_control(unsigned char const* data, std::size_t length) override;
        bool on_queued_data_frame(unsigned char const* header,
                                  unsigned char const* data,
                                  std::size_t length,
                                  std::int32_t stream_id,
                                  bool end_stream,
                                  std::shared_ptr<void> owner) override;
        void on_output_data_frame_consumed(std::int32_t stream_id, std::size_t payload_len) noexcept;

        struct connect_attempt
        {
            explicit connect_attempt(net::any_io_executor ex) : done(std::move(ex)) {}

            httplib::util::async_event done;
            boost::system::error_code ec;
        };

        std::shared_ptr<http2_exchange> find_stream(std::int32_t stream_id);
        net::awaitable<void> start_session(boost::system::error_code& ec);
        net::awaitable<void> run_loop(std::uint64_t generation, bool is_read);
        net::awaitable<boost::system::error_code> read_loop_body(std::uint64_t generation);
        net::awaitable<boost::system::error_code> write_loop_body(std::uint64_t generation);
        void finish_loop(std::uint64_t generation, bool is_read, boost::system::error_code ec);
        void close_session(boost::system::error_code ec);
        net::awaitable<void> wait_loops_idle();

      private:
        std::unique_ptr<http2_bridge> bridge_;
        std::unordered_map<std::int32_t, std::weak_ptr<http2_exchange>> streams_;
        std::unordered_map<http2_exchange*, std::weak_ptr<http2_exchange>> exchanges_;

        httplib::util::async_event flush_event_;
        httplib::util::async_event loops_done_event_;

        std::string outgoing_;
        httplib::http::http2_output_queue output_queue_;
        std::vector<net::const_buffer> write_buffers_;
        std::shared_ptr<connect_attempt> connecting_;
        std::uint64_t generation_ = 0;
        std::size_t loop_count_ = 0;
        bool session_active_ = false;

        std::atomic<std::size_t> active_exchanges_ { 0 };
    };
} // namespace httplib::client
