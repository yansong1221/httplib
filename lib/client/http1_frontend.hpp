#pragma once
#include "client/core/frontend.hpp"
#include "httplib/forward.hpp"
#include "server/read_buffer.hpp"
#include "stream/http_stream.hpp"
#include <atomic>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace httplib::client
{
    class http1_exchange;

    /**
     * @brief HTTP/1 协议前端：单条 TCP/TLS 连接与单飞交换槽位。
     *
     * 持有连接、DNS resolver、串行 strand、连接级读缓冲与超时/限速状态；
     * 线协议细节（request_serializer、picohttpparser 响应解析、chunked / Content-Length）
     * 全部封装在 http1_exchange 内。同一时刻只允许一个请求在途：begin_exchange()
     * 在写槽位或读槽位仍被占用时返回 error::already_in_use。
     */
    class http1_frontend
        : public client_frontend
        , public std::enable_shared_from_this<http1_frontend>
    {
      public:
        http1_frontend(net::any_io_executor const& ex,
                       std::string_view host,
                       uint16_t port,
                       httplib::url::scheme s,
                       std::shared_ptr<client_config> config);

        // ---- client_frontend ----
        net::any_io_executor executor() const noexcept override;
        std::shared_ptr<client_config> const& config() const noexcept override;
        std::string_view host() const noexcept override;
        std::string_view host_value() const noexcept override;
        uint16_t port() const noexcept override;
        httplib::url::scheme scheme() const noexcept override;
        bool is_open() const override;
        bool has_active_session() const override;
        net::awaitable<bool> async_is_alive() const override;
        net::awaitable<void> async_close() override;
        std::future<void> close() override;
        void apply_rate_limits() const override;
        void add_writer() noexcept override;
        void remove_writer() noexcept override;
        net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                        boost::system::error_code& ec) override;

      private:
        friend class http1_exchange;

        net::awaitable<void> co_connect(boost::system::error_code& ec);
        void begin_io();
        void end_io();
        void finish_io();

        void close_on_strand();
        void release_write_slot(void const* token) noexcept;
        void release_read_slot(void const* token) noexcept;
        void attach_response_slot(void const* write_token, std::shared_ptr<void> const& response_token);
        void cancel_exchange(void const* write_token, void const* read_token) noexcept;

        net::strand<net::any_io_executor> strand_;
        tcp::resolver resolver_;
        std::shared_ptr<client_config> config_;
        std::string const host_;
        std::string const host_value_;
        uint16_t const port_;
        httplib::url::scheme const scheme_;

        std::atomic<bool> overall_timer_active_ { false };
        std::atomic<std::shared_ptr<httplib::detail::http_stream>> stream_;
        mutable std::recursive_mutex stream_mutex_;
        /// 仅由 strand 串行访问：所有基于响应解析器的读取都共享该缓冲。
        httplib::detail::fixed_read_buffer buffer_;
        /// 仅由 stream_mutex_ 保护。写槽位（lazy writer 或 eager exchange）
        /// 与读槽位（response::impl）均以 weak_ptr 跟踪存活期；裸指针用于
        /// 在不锁弱引用的前提下按身份释放槽位。
        std::weak_ptr<void> write_impl_;
        std::weak_ptr<void> read_impl_;
        void const* write_token_ptr_ = nullptr;
        void const* read_token_ptr_ = nullptr;
        /// 存活的 lazy_request 数（含从未发送、已完成交换的空闲 writer）。
        std::atomic<std::size_t> live_writers_ { 0 };
    };
} // namespace httplib::client
