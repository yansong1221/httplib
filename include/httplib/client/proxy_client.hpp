#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/url/scheme.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <future>
#include <memory>
#include <string_view>

namespace httplib::client
{

    class HTTPLIB_API proxy_client
    {
      public:
        explicit proxy_client(net::io_context& ex,
                              std::string_view host,
                              uint16_t port,
                              url::scheme s = url::scheme::plain);
        explicit proxy_client(net::any_io_executor const& ex,
                              std::string_view host,
                              uint16_t port,
                              url::scheme s = url::scheme::plain);
        ~proxy_client();

        /// \brief 建立到目标的 CONNECT 隧道。
        /// \note 已连接时直接返回成功，不重新发起 CONNECT；此时 @p target 与
        ///       @p headers 被忽略。需要切换目标时先调用 @ref close "close()"。
        net::awaitable<void> async_connect(std::string_view target,
                                           httplib::headers const& headers,
                                           boost::system::error_code& ec);

        net::awaitable<std::size_t> async_read_some(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<void> async_write(net::const_buffer const& buffer, boost::system::error_code& ec);

        std::future<void> close();
        net::awaitable<void> async_close();

        bool is_open() const noexcept;

        /// \brief 最近一次 CONNECT 响应的状态码。
        /// \details 代理同意隧道时是 2xx 状态；拒绝时是代理返回的状态（如 407）。
        /// 传输失败、取消或尚未发起 CONNECT 时为 http::status::unknown。
        /// 每次实际发起 CONNECT 握手时重置。
        httplib::http::status http_status() const;

        std::shared_ptr<spdlog::logger> logger() const;
        void set_logger(std::shared_ptr<spdlog::logger> logger);

        void set_verify_ssl(bool verify);
        void set_ca_cert(std::string_view cert);

      private:
        proxy_client(proxy_client const&) = delete;
        proxy_client& operator=(proxy_client const&) = delete;

        class impl;
        std::shared_ptr<impl> impl_;
    };

} // namespace httplib::client
