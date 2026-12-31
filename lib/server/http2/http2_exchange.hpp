#pragma once
#include "http/message.h"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include "server/core/exchange.hpp"
#include "server/core/timeout_scheduler.hpp"
#include "util/request_arena.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::server
{
    class http2_session;

    /**
     * @brief HTTP/2 单条 stream 上的请求/响应交换。
     *
     * 实现协议无关的 @ref http_exchange：请求头/请求体由 @ref http2_session 从
     * nghttp2 回调喂入，响应头/响应体经会话提交为 nghttp2 帧（带流控与反压）。
     * 每条 stream 持有独立的 request arena、请求/响应消息与等待事件，互不影响；
     * 所有成员只在所属核线程上访问。
     */
    class http2_exchange
        : public http_exchange
        , public std::enable_shared_from_this<http2_exchange>
    {
      public:
        http2_exchange(http2_session& connection,
                       std::int32_t stream_id,
                       std::uint64_t header_limit,
                       std::uint64_t body_limit) noexcept;
        ~http2_exchange() override;

        http2_exchange(http2_exchange const&) = delete;
        http2_exchange& operator=(http2_exchange const&) = delete;

        std::int32_t
        stream_id() const noexcept
        {
            return stream_id_;
        }

        std::pmr::memory_resource*
        arena_resource() noexcept
        {
            return arena_.resource();
        }

        // ---- 请求头 / 请求体输入（由 http2_session 从 nghttp2 回调驱动）----
        void begin_headers(bool trailers) noexcept;
        void on_header(std::string_view name, std::string_view value, bool trailers);
        void finish_headers(bool trailers, bool end_stream);
        void on_data(unsigned char const* data, std::size_t len);
        void on_end_stream() noexcept;
        void on_stream_closed(std::uint32_t error_code) noexcept;
        void on_connection_closed() noexcept;

        bool
        malformed() const noexcept
        {
            return malformed_;
        }
        bool
        header_too_large() const noexcept
        {
            return header_too_large_;
        }
        bool
        body_too_large() const noexcept
        {
            return body_too_large_;
        }
        bool
        is_closed() const noexcept
        {
            return closed_ || connection_closed_;
        }
        bool
        request_ended() const noexcept
        {
            return request_ended_;
        }
        bool
        response_fully_published() const noexcept
        {
            return no_body_response_ || response_eof_published_;
        }
        std::size_t
        pending_request_bytes() const noexcept
        {
            return request_body_buf_.size() - request_body_head_;
        }
        void clear_pending_request_bytes() noexcept;

        /// 响应体数据提供者：由 http2_bridge 的读回调经会话转发到本 exchange。
        std::ptrdiff_t on_read_response_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept;

        /// 中止本流（提交 RST_STREAM）并唤醒等待者。
        void abort_stream(std::uint32_t error_code) noexcept;

        // ---- http_exchange ----
        net::any_io_executor executor() const noexcept override;
        trusted_proxies const* get_trusted_proxies() const override;
        httplib::http::request_message& request_message() override;
        httplib::http::request_message const& request_message() const override;
        std::optional<std::uint64_t> request_content_length() const override;
        bool request_body_done() const override;
        net::awaitable<std::size_t> read_request_body(net::mutable_buffer buf, boost::system::error_code& ec) override;
        net::awaitable<void> write_response_head(httplib::http::response_message& msg,
                                                 bool headers_only,
                                                 boost::system::error_code& ec) override;
        net::awaitable<void> write_response_body(net::const_buffer data,
                                                 bool more,
                                                 boost::system::error_code& ec) override;
        void reset_response_writer() noexcept override;

      private:
        void wake_readers() noexcept;
        void wake_writers() noexcept;

        void arm_timer(std::unique_ptr<timeout_scheduler::entry>& timer,
                       std::uint64_t& token,
                       std::chrono::steady_clock::duration timeout,
                       bool is_read);
        void cancel_timer(std::unique_ptr<timeout_scheduler::entry>& timer, std::uint64_t& token) noexcept;

        static void on_read_timeout(void* owner, std::uint64_t token);
        static void on_write_timeout(void* owner, std::uint64_t token);
        void handle_timeout(std::uint64_t token, bool is_read);

      private:
        http2_session& connection_;
        std::int32_t stream_id_ = 0;
        std::uint64_t header_limit_ = 0;
        std::uint64_t body_limit_ = 0;

        /// arena 必须最后释放：先析构请求消息，再归还 arena 块（Debug 下校验计数归零）。
        httplib::detail::request_arena arena_;
        httplib::http::request_message request_msg_;

        std::uint64_t header_bytes_ = 0;
        std::uint64_t body_received_ = 0;
        bool malformed_ = false;
        bool header_too_large_ = false;
        bool body_too_large_ = false;
        bool headers_done_ = false;
        bool request_ended_ = false;
        bool has_method_ = false;
        bool has_path_ = false;
        bool has_scheme_ = false;
        bool has_authority_ = false;
        std::optional<std::uint64_t> content_length_;
        boost::system::error_code body_error_;

        /// 已到达但尚未被业务读走的请求体字节（偏移 head 避免反复搬移）。
        std::string request_body_buf_;
        std::size_t request_body_head_ = 0;

        /// 响应写出状态。
        std::string out_buf_;
        std::size_t out_head_ = 0;
        bool response_headers_sent_ = false;
        bool response_eof_ = false;
        bool response_eof_published_ = false;
        bool no_body_response_ = false;
        bool informational_response_ = false;
        bool data_deferred_ = false;

        bool closed_ = false;
        bool connection_closed_ = false;
        bool read_timed_out_ = false;
        bool write_timed_out_ = false;

        /// 仅在第一次需要阻塞等待时构造，避免普通无体请求为每条流分配事件对象。
        std::optional<httplib::util::async_event> body_event_;
        std::optional<httplib::util::async_event> progress_event_;

        std::unique_ptr<timeout_scheduler::entry> read_timer_;
        std::unique_ptr<timeout_scheduler::entry> write_timer_;
        std::uint64_t read_token_ = 0;
        std::uint64_t write_token_ = 0;
    };
} // namespace httplib::server
