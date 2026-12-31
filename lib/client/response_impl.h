#pragma once
#include "body/body_reader.hpp"
#include "body/sink.hpp"
#include "client/core/exchange.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/response.hpp"
#include <algorithm>
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <variant>

namespace httplib::client
{
    class response::impl
        : public std::enable_shared_from_this<response::impl>
        , public httplib::detail::body_reader<false, response::impl, exchange_response_view>
    {
      public:
        using body_reader_t = httplib::detail::body_reader<false, response::impl, exchange_response_view>;

        impl(std::shared_ptr<client_exchange> exchange, std::uint64_t body_limit)
            : body_reader_t(exchange->executor(),
                            this,
                            exchange_response_view { exchange.get() },
                            body_limit,
                            [this]
                            {
                                if (exchange_)
                                {
                                    exchange_->finish_response();
                                }
                            })
            , exchange_(std::move(exchange))
        {
        }
        ~impl()
        {
            if (exchange_ && !is_body_done())
            {
                exchange_->cancel();
            }
        }

        static response
        create(std::shared_ptr<client_exchange> exchange, std::uint64_t body_limit)
        {
            auto impl = std::make_shared<response::impl>(std::move(exchange), body_limit);
            impl->exchange_->attach_response(impl);
            return response(std::move(impl));
        }

        static net::awaitable<boost::system::result<response>>
        read(std::shared_ptr<client_exchange> exchange, httplib::http::method method, std::uint64_t body_limit)
        {
            boost::system::error_code ec;
            co_await exchange->read_response_head(method, ec);
            if (ec)
            {
                exchange->cancel();
                co_return ec;
            }
            co_return create(std::move(exchange), body_limit);
        }

        // body_reader 的响应体数据源：直接转发到协议交换的语义读。
        net::awaitable<std::size_t>
        read_response_body(net::mutable_buffer buffer, boost::system::error_code& ec)
        {
            if (!exchange_)
            {
                ec = make_error_code(error::not_initialized);
                co_return 0;
            }
            co_return co_await exchange_->read_response_body(buffer, ec);
        }

      private:
        std::shared_ptr<client_exchange> exchange_;
    };
} // namespace httplib::client
