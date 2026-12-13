#pragma once

#include "beast_alias.hpp"
#include "body/body_writer.hpp"
#include "client_impl.h"
#include "enum_conv.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "response_impl.h"
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/serializer.hpp>
#include <boost/beast/version.hpp>
#include <limits>
#include <memory>

namespace httplib::client
{
    class http_client::impl::lazy_request_impl final
        : public lazy_request
        , public std::enable_shared_from_this<lazy_request_impl>
        , public httplib::detail::body_writer<true, http_client::impl>
    {
        /// 仅实现层可见：relay 是反向代理的透传语义，不属于公共 lazy_request 契约。
        enum class mode
        {
            relay,
            chunked,
        };

      public:
        using body_writer_t = httplib::detail::body_writer<true, http_client::impl>;

        explicit lazy_request_impl(net::any_io_executor ex, std::shared_ptr<http_client::impl> parent)
            : parent_(std::move(parent))
        {
            attach(parent_.get(), std::move(ex));
            ++parent_->live_writers_;
        }
        ~lazy_request_impl() override
        {
            // writer 存活期间连接被排除在池外；最后一个 writer 释放后才能复用。
            --parent_->live_writers_;
        }
        net::awaitable<void>
        write_header(httplib::method method,
                     std::string_view target,
                     httplib::headers const& headers,
                     boost::system::error_code& ec) override
        {
            co_await write_header_impl(method, target, headers, mode::chunked, ec);
        }

        /// \brief 反代专用：保留调用方配置的分帧，不做 chunked 包装（也不做压缩）。
        net::awaitable<void>
        write_header_relay(httplib::method method,
                           std::string_view target,
                           httplib::headers const& headers,
                           boost::system::error_code& ec)
        {
            co_await write_header_impl(method, target, headers, mode::relay, ec);
        }

        net::awaitable<void>
        write_body(net::const_buffer const& data, bool more, boost::system::error_code& ec) override
        {
            if (!parent_)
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
            if (!parent_)
            {
                co_return make_error_code(error::not_initialized);
            }
            co_return co_await parent_->read_response_lazy(this->base().method());
        }

        net::awaitable<boost::system::result<client::response>>
        read_response() override
        {
            if (!parent_)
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
        net::awaitable<void>
        write_header_impl(httplib::method method,
                          std::string_view target,
                          httplib::headers const& headers,
                          mode m,
                          boost::system::error_code& ec)
        {
            if (!parent_)
            {
                ec = make_error_code(error::not_initialized);
                co_return;
            }

            // 真正开始发送才登记：同一 client 单飞，且上一条响应体必须已读完。
            // 失败时保持 writer 原状，不修改消息，便于调用方修正后重试。
            ec = parent_->begin_write(shared_from_this());
            if (ec)
            {
                co_return;
            }

            this->reset();
            this->base().clear();
            this->base().method(httplib::detail::to_verb(method));
            this->base().target(target);
            this->base().version(11);
            this->base().set(http::field::user_agent, BOOST_BEAST_VERSION_STRING);
            for (auto const& f : headers.fields())
            {
                this->base().set(f.name_string(), f.value());
            }
            this->base().set(http::field::host, parent_->host_value_);
            this->keep_alive(true);
            mode_ = m;
            // chunked 自带分帧；relay 保留调用方配置的分帧。
            if (m == mode::chunked)
            {
                this->chunked(true);
            }
            ec = co_await this->begin_stream();
        }

        std::shared_ptr<http_client::impl> parent_;
        mode mode_ = mode::chunked;
    };
} // namespace httplib::client
