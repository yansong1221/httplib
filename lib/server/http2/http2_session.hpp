#pragma once
#include "http/http2_output_queue.hpp"
#include "http2_bridge.hpp"
#include "http2_exchange.hpp"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/async_event.hpp"
#include "server/core/connection.hpp"
#include "server/core/read_idle.hpp"
#include "server/core/session_stream_callbacks.hpp"
#include "server/core/timeout_scheduler.hpp"
#include "stream/http_stream.hpp"
#include <boost/asio/awaitable.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace httplib::server
{
    /**
     * @brief HTTP/2 服务端连接前端（h2c prior-knowledge 与 TLS ALPN h2）。
     *
     * 只负责传输层与 HTTP/2 连接级编排：单读循环喂 nghttp2，单写循环序列化并
     * 冲刷帧（含流控反压与写超时）；每收到一条完整请求头就创建 @ref http2_exchange
     * 并 co_spawn 独立的 handler 协程，调用协议无关的 dispatcher。
     *
     * 所有状态仅在该连接所属核线程上访问；读、写协程在同一单线程执行器上
     * 通过 co_await 协作，不对 socket I/O 加互斥锁。
     */
    class http2_session
        : public std::enable_shared_from_this<http2_session>
        , public server_connection
        , public session_stream_callbacks<http2_session, http2_exchange, std::int32_t>
        , private http2_bridge::host
    {
      public:
        http2_session(httplib::detail::http_stream stream,
                      std::shared_ptr<http_server::impl> server_impl,
                      std::size_t core_index,
                      std::string prebuffer);
        ~http2_session() override;

        http2_session(http2_session const&) = delete;
        http2_session& operator=(http2_session const&) = delete;

        // ---- server_connection ----
        net::awaitable<void> run() override;
        void abort() override;
        void check_read_idle(std::chrono::steady_clock::time_point now) noexcept override;

        // ---- 供 http2_exchange 使用 ----
        net::any_io_executor executor() const noexcept;
        timeout_scheduler& scheduler() const noexcept;
        std::chrono::steady_clock::duration read_timeout() const noexcept;
        std::chrono::steady_clock::duration write_timeout() const noexcept;
        trusted_proxies const* get_trusted_proxies() const noexcept;

        bool submit_response(std::int32_t stream_id,
                             httplib::http::response_message const& msg,
                             bool end_stream_with_headers) noexcept;
        bool submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept;
        bool resume_response_data(std::int32_t stream_id) noexcept;
        void wake_writer() noexcept;
        void consume_request_data(std::int32_t stream_id, std::size_t n) noexcept;
        void reset_stream(std::int32_t stream_id, std::uint32_t error_code) noexcept;
        void cancel_stream(std::int32_t stream_id) noexcept;

      private:
        friend class session_stream_callbacks<http2_session, http2_exchange, std::int32_t>;

        /// 传输层是否已失效（请求流回调的共用前置判断，见 session_stream_callbacks）。
        bool
        transport_dead() const noexcept
        {
            return transport_closed_;
        }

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

        net::awaitable<void> read_loop();
        net::awaitable<void> write_loop();
        net::awaitable<void> run_stream(std::shared_ptr<http2_exchange> exchange);

        http2_exchange* find_stream(std::int32_t stream_id) noexcept;
        void start_stream(std::shared_ptr<http2_exchange> exchange);
        void reject_stream(std::int32_t stream_id, unsigned int status_code) noexcept;
        void close_transport() noexcept;
        void on_writer_done() noexcept;

        static void on_connection_write_timeout(void* owner, std::uint64_t token);
        void handle_connection_write_timeout(std::uint64_t token);

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        httplib::detail::http_stream stream_;
        std::unique_ptr<http2_bridge> bridge_;
        std::unordered_map<std::int32_t, std::shared_ptr<http2_exchange>> streams_;

        httplib::util::async_event flush_event_;
        httplib::util::async_event shutdown_event_;

        std::string prebuffer_;
        std::string outgoing_;
        httplib::http::http2_output_queue output_queue_;
        std::vector<net::const_buffer> write_buffers_;
        tcp::endpoint local_endpoint_;
        tcp::endpoint remote_endpoint_;
        bool is_ssl_ = false;

        std::size_t pending_handlers_ = 0;
        bool writer_done_ = false;
        bool aborting_ = false;
        bool transport_closed_ = false;

        /// 连接读空闲判定状态（仅所属核线程访问）。
        detail::read_idle_watcher read_idle_;

        timeout_scheduler::entry write_timeout_entry_;
        std::uint64_t write_timeout_token_ = 0;
        bool write_timeout_expired_ = false;
    };
} // namespace httplib::server
