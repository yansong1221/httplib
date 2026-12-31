#pragma once

#include "body/body_writer.hpp"
#include "client/core/exchange.hpp"
#include "client/core/frontend.hpp"
#include "client/core/retry.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/version.hpp"
#include "response_impl.h"
#include <boost/system/error_code.hpp>
#include <memory>
#include <string_view>

namespace httplib::client
{
    class lazy_request_impl final
        : public lazy_request
        , public std::enable_shared_from_this<lazy_request_impl>
        , public httplib::detail::body_writer<true, client_exchange>
    {
        /// 仅实现层可见：relay 是反向代理的透传语义，不属于公共 lazy_request 契约。
        enum class mode
        {
            relay,
            chunked,
        };

      public:
        using body_writer_t = httplib::detail::body_writer<true, client_exchange>;

        explicit lazy_request_impl(std::shared_ptr<client_frontend> frontend) : frontend_(std::move(frontend))
        {
            if (frontend_)
            {
                frontend_->add_writer();
            }
        }
        ~lazy_request_impl() override
        {
            // writer 存活期间连接被排除在池外；最后一个 writer 释放后才能复用。
            if (frontend_)
            {
                frontend_->remove_writer();
            }
        }
        net::awaitable<void>
        write_header(httplib::http::method method,
                     std::string_view target,
                     httplib::headers const& headers,
                     boost::system::error_code& ec) override
        {
            co_await write_header_impl(method, target, headers, mode::chunked, ec);
        }

        /// \brief 反代专用：保留调用方配置的分帧，不做 chunked 包装（也不做压缩）。
        net::awaitable<void>
        write_header_relay(httplib::http::method method,
                           std::string_view target,
                           httplib::headers const& headers,
                           boost::system::error_code& ec)
        {
            co_await write_header_impl(method, target, headers, mode::relay, ec);
        }

        net::awaitable<void>
        write_body(net::const_buffer const& data, bool more, boost::system::error_code& ec) override
        {
            if (!frontend_ready())
            {
                ec = make_error_code(error::not_initialized);
                co_return;
            }
            // relay 直通原始字节；chunked 由 body_writer 按 Content-Encoding 自动压缩。
            if (mode_ == mode::relay)
            {
                ec = co_await this->write_raw(data, more);
                co_return;
            }
            ec = co_await this->write_encoded(data, more);
        }

        net::awaitable<boost::system::result<client::response>>
        read_response_lazy() override
        {
            if (!frontend_ready() || !exchange_)
            {
                co_return make_error_code(error::not_initialized);
            }
            co_return co_await response::impl::read(exchange_,
                                                    this->base().method(),
                                                    frontend_->config()->body_limit.load());
        }

        net::awaitable<boost::system::result<client::response>>
        read_response() override
        {
            if (!frontend_ready())
            {
                co_return make_error_code(error::not_initialized);
            }
            auto result = co_await read_response_lazy();
            if (result.has_error())
            {
                co_return result.error();
            }
            boost::system::error_code body_ec;
            co_await result->read_body(body_ec);
            if (body_ec)
            {
                co_return body_ec;
            }
            co_return result;
        }

      private:
        bool
        frontend_ready() const noexcept
        {
            return frontend_ != nullptr;
        }

        net::awaitable<void>
        write_header_impl(httplib::http::method method,
                          std::string_view target,
                          httplib::headers const& headers,
                          mode m,
                          boost::system::error_code& ec)
        {
            if (!frontend_)
            {
                ec = make_error_code(error::not_initialized);
                co_return;
            }

            // 真正开始发送才登记：同一 client 单飞，且上一条响应体必须已读完。
            // 失败时保持 writer 原状，不修改消息，便于调用方修正后重试。
            boost::system::error_code exchange_ec;
            auto exchange = co_await frontend_->begin_exchange(shared_from_this(), exchange_ec);
            ec = exchange_ec;
            if (ec)
            {
                co_return;
            }
            if (!exchange)
            {
                ec = make_error_code(error::not_initialized);
                co_return;
            }
            exchange_ = std::move(exchange);
            this->attach(exchange_.get(), exchange_->executor());

            this->reset();
            this->reset_header_sent();
            this->base().clear();
            this->base().method(method);
            this->base().target(target);
            this->base().version(11);
            this->base().set(httplib::http::field::user_agent, "httplib/" HTTPLIB_VERSION_STRING);
            for (auto const& f : headers.fields())
            {
                this->base().set(f.name_string(), f.value());
            }
            this->base().set(httplib::http::field::host, frontend_->host_value());
            this->keep_alive(true);
            mode_ = m;
            // chunked 自带分帧；relay 保留调用方配置的分帧。
            if (m == mode::chunked)
            {
                this->chunked(true);
            }
            ec = co_await detail::begin_stream_with_retry(*exchange_, *this);
        }

        std::shared_ptr<client_frontend> frontend_;
        std::shared_ptr<client_exchange> exchange_;
        mode mode_ = mode::chunked;
    };
} // namespace httplib::client
