#pragma once
#include "client/core/connection.hpp"
#include "client/core/frontend_base.hpp"
#include "httplib/forward.hpp"
#include "stream/http_stream.hpp"
#include "stream/read_buffer.hpp"
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>

namespace httplib::client
{
    class http1_exchange;

    /**
     * @brief HTTP/1 协议前端：单飞交换槽位与 HTTP/1 连接级读缓冲。
     *
     * 连接、DNS resolver、strand、超时/限速由共享的 @ref client_connection 承载；
     * 线协议细节（request_serializer、picohttpparser 响应解析、chunked / Content-Length）
     * 全部封装在 http1_exchange 内。同一时刻只允许一个请求在途：begin_exchange()
     * 在写槽位或读槽位仍被占用时返回 error::already_in_use。
     */
    class http1_frontend : public client_frontend_base<http1_frontend>
    {
      public:
        explicit http1_frontend(std::shared_ptr<client_connection> connection);

        // ---- client_frontend ----
        bool has_active_session() const override;
        net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                        boost::system::error_code& ec) override;

      private:
        friend class http1_exchange;

        /// 供 http1_exchange 使用；委托给共享连接。
        net::strand<net::any_io_executor>& strand() noexcept;
        std::shared_ptr<httplib::detail::http_stream> stream() const noexcept;
        net::awaitable<void> co_connect(boost::system::error_code& ec);
        void begin_io();
        void end_io();
        void finish_io();

        void release_write_slot(void const* token) noexcept;
        void release_read_slot(void const* token) noexcept;
        void attach_response_slot(void const* write_token, std::shared_ptr<void> const& response_token);
        void cancel_exchange(void const* write_token, void const* read_token) noexcept;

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
    };
} // namespace httplib::client
