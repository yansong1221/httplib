#pragma once
#include "client/core/config.hpp"
#include "client/core/exchange.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::client
{
    class http2_frontend;

    /**
     * @brief HTTP/2 单条 stream 上的客户端请求/响应交换。
     *
     * 实现协议无关的 @ref client_exchange：请求头/请求体经 @ref http2_frontend
     * 提交为 nghttp2 帧（请求体数据由桥接器回调按需拉取），响应头/响应体由前端
     * 从 nghttp2 回调喂入，业务侧只看到语义消息与字节流。每条 stream 独立计时：
     * 超时只对本流提交 RST_STREAM(CANCEL)，不影响同连接其他流。
     *
     * 所有状态只在连接 strand 上访问；cancel()/finish_response() 等生命周期入口
     * 可从任意线程调用，内部投递回 strand。exchange 持有前端 shared_ptr（前端
     * 只以 weak_ptr 记录活动流），避免循环引用的同时保证响应存活期不依赖 client 对象。
     */
    class http2_exchange final
        : public client_exchange
        , public std::enable_shared_from_this<http2_exchange>
    {
      public:
        http2_exchange(std::shared_ptr<http2_frontend> frontend,
                       std::shared_ptr<client_config> config,
                       net::any_io_executor executor) noexcept;
        ~http2_exchange() override;

        http2_exchange(http2_exchange const&) = delete;
        http2_exchange& operator=(http2_exchange const&) = delete;

        // ---- client_exchange ----
        net::any_io_executor executor() const noexcept override;

        net::awaitable<void> write_request_head(httplib::http::request_message& msg,
                                                bool headers_only,
                                                boost::system::error_code& ec) override;
        net::awaitable<void> write_request_body(net::const_buffer data,
                                                bool more,
                                                boost::system::error_code& ec) override;
        void reset_request_writer() noexcept override;

        net::awaitable<void> read_response_head(httplib::http::method method, boost::system::error_code& ec) override;
        httplib::http::response_message& response_message() override;
        httplib::http::response_message const& response_message() const override;
        std::optional<std::uint64_t> response_content_length() const override;
        bool response_body_done() const override;
        net::awaitable<std::size_t> read_response_body(net::mutable_buffer buf, boost::system::error_code& ec) override;

        net::awaitable<void> reset_for_retry() override;
        void cancel() noexcept override;
        void release_request() noexcept override;
        void attach_response(std::shared_ptr<void> response_token) override;
        void finish_response() noexcept override;

      private:
        friend class http2_frontend;

        // ---- 由 http2_frontend 的回调驱动（均在 strand 上）----
        void on_response_headers_begin() noexcept;
        void on_response_header(std::string_view name, std::string_view value);
        void on_response_headers_complete(bool end_stream);
        void on_response_data(unsigned char const* data, std::size_t len);
        void on_response_end_stream() noexcept;
        void on_stream_closed(std::uint32_t error_code) noexcept;
        void on_connection_closed(boost::system::error_code ec) noexcept;
        std::ptrdiff_t on_read_request_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept;
        std::int32_t
        stream_id() const noexcept
        {
            return stream_id_;
        }

        net::awaitable<void> write_request_head_on_strand(httplib::http::request_message& msg,
                                                          bool headers_only,
                                                          boost::system::error_code& ec);
        net::awaitable<void> write_request_body_on_strand(net::const_buffer data,
                                                          bool more,
                                                          boost::system::error_code& ec);
        net::awaitable<void> read_response_head_on_strand(httplib::http::method method, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_response_body_on_strand(net::mutable_buffer buf,
                                                                 boost::system::error_code& ec);

        net::awaitable<httplib::util::async_event::wait_result> wait_event();
        void handle_wait_result(httplib::util::async_event::wait_result result);
        void set_error_abort(boost::system::error_code ec, std::uint32_t rst_code) noexcept;
        void cancel_on_strand() noexcept;
        void release_request_on_strand() noexcept;
        void finish_response_on_strand() noexcept;
        void unregister_from_frontend() noexcept;
        void release_accounting() noexcept;
        void discard_buffered_response() noexcept;
        void update_body_done() noexcept;
        void post_to_strand(void (http2_exchange::*fn)() noexcept) noexcept;

      private:
        std::shared_ptr<http2_frontend> frontend_;
        std::shared_ptr<client_config> config_;
        net::any_io_executor executor_;
        /// 请求开始时间（overall 超时策略的固定起点）。
        std::chrono::steady_clock::time_point started_at_;

        httplib::util::async_event state_event_;

        std::atomic<std::int32_t> stream_id_ { 0 };
        std::atomic<bool> accounted_ { true };
        std::atomic<bool> response_body_done_ { false };
        std::atomic<bool> has_content_length_ { false };
        std::atomic<std::uint64_t> content_length_ { 0 };

        /// 以下状态仅在 strand 上读写。
        bool headers_received_ = false;
        bool response_eof_ = false;
        bool ignore_body_ = false;
        bool stream_closed_ = false;
        bool connection_closed_ = false;
        bool aborted_ = false;
        bool finished_ = false;
        bool stream_error_set_ = false;
        boost::system::error_code stream_error_;

        // ---- 请求侧 ----
        httplib::http::method request_method_ = httplib::http::method::unknown;
        std::string request_body_;
        std::size_t request_body_head_ = 0;
        std::size_t request_bytes_queued_ = 0;
        std::size_t request_bytes_consumed_ = 0;
        bool request_eof_ = false;
        bool request_eof_delivered_ = false;
        bool provider_deferred_ = false;

        // ---- 响应侧 ----
        httplib::http::response_message response_msg_;
        std::vector<std::pair<std::string, std::string>> pending_headers_;
        int pending_status_ = 0;
        bool pending_has_status_ = false;
        std::size_t header_bytes_ = 0;
        std::string response_body_;
        std::size_t response_body_head_ = 0;
        std::uint64_t response_body_received_ = 0;
    };
} // namespace httplib::client
