#pragma once

#include "client/core/config.hpp"
#include "client/core/frontend.hpp"
#include "httplib/client/client.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <string_view>

namespace httplib::client
{
    /**
     * @brief 客户端逻辑端点：只保存配置与跨请求策略（重定向 / 重试 / 工厂）。
     *
     * 连接、socket、序列化/解析、超时、限速与并发能力全部交给 client_frontend
     * （http1_frontend / http2_frontend / 混合协议选择前端）。本类不感知任何线协议
     * 细节，因此业务与策略层只依赖协议无关接口。
     */
    class http_client::impl : public std::enable_shared_from_this<http_client::impl>
    {
      public:
        impl(net::any_io_executor const& ex, std::string_view host, uint16_t port, httplib::url::scheme s);

        void set_http_protocol(httplib::http_protocol protocols);

        void
        set_timeout_policy(timeout_policy const& policy)
        {
            config_->timeout_policy.store(policy);
        }

        void
        set_timeout(std::chrono::steady_clock::duration const& duration)
        {
            config_->timeout.store(duration);
        }

        void
        set_max_redirects(int n)
        {
            max_redirects_.store(n);
        }

        void
        set_header_limit(std::uint32_t limit)
        {
            config_->header_limit.store(limit);
        }

        void
        set_body_limit(std::uint64_t limit)
        {
            config_->body_limit.store(limit);
        }

        void
        set_verify_ssl(bool verify)
        {
            config_->verify_ssl.store(verify);
        }

        void
        set_ca_cert(std::string_view cert)
        {
            config_->ca_cert.store(std::make_shared<std::string const>(cert));
        }

        void set_download_rate_limit(std::uint64_t bytes_per_second);
        void set_upload_rate_limit(std::uint64_t bytes_per_second);

        std::shared_ptr<spdlog::logger>
        get_logger() const
        {
            return config_->get_logger();
        }

        void
        set_logger(std::shared_ptr<spdlog::logger> logger)
        {
            config_->set_logger(std::move(logger));
        }

      public:
        net::any_io_executor
        executor() const noexcept
        {
            return frontend_->executor();
        }

        std::string_view
        host() const noexcept
        {
            return host_;
        }

        uint16_t
        port() const noexcept
        {
            return port_;
        }

        httplib::url::scheme
        scheme() const noexcept
        {
            return scheme_;
        }

        std::future<void> close();
        net::awaitable<void> async_close();

        bool is_open() const;
        bool has_active_session() const;

        net::awaitable<bool> async_is_alive() const;

        net::awaitable<http_client::response_result> async_send_request_lazy_with_redirect(request::impl& req);
        net::awaitable<http_client::response_result> async_send_request_lazy_with_redirect(request::impl& req,
                                                                                           int max_redirects,
                                                                                           bool exhausted_is_error);

        std::shared_ptr<lazy_request> create_lazy_request();

      private:
        friend class ::httplib::client::response::impl;

        void prepare_request(request::impl& req);
        net::awaitable<http_client::response_result> async_send_request_lazy(request::impl& req);

        void rebuild_frontend();

        /// Copy the per-connection policy (timeout / limits / SSL / ca cert / logger)
        /// from `other` onto `*this`. Used when a redirect spawns a fresh impl.
        void copy_settings_from(impl const& other);

      public:
        /// 跨 origin 重定向时用于派生新 impl 的基础 executor。
        net::any_io_executor executor_;
        std::shared_ptr<client_config> config_;
        std::string host_;
        uint16_t port_ = 0;
        httplib::url::scheme scheme_ = httplib::url::scheme::plain;
        std::shared_ptr<client_frontend> frontend_;
        std::atomic<int> max_redirects_ { 0 };
    };

} // namespace httplib::client
