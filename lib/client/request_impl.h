#pragma once
#include "body/body_writer.hpp"
#include "client/core/exchange.hpp"
#include "compress/compressor.hpp"
#include "httplib/client/request.hpp"
#include "httplib/version.hpp"
#include <boost/algorithm/string/join.hpp>
#include <string_view>

namespace httplib::client
{
    class request::impl : public httplib::detail::body_writer<true, client_exchange>
    {
      public:
        using body_writer_t = httplib::detail::body_writer<true, client_exchange>;

        impl(httplib::http::method method, std::string_view target) : body_writer_t()
        {
            this->base().method(method);
            this->base().target(target);
            this->base().version(11);

            this->base().set(httplib::http::field::user_agent, "httplib/" HTTPLIB_VERSION_STRING);
            this->base().set(httplib::http::field::accept, "*/*");

            auto const& encoding = compress::compressor_factory::instance().supported_encoding();
            if (!encoding.empty())
            {
                this->base().set(httplib::http::field::accept_encoding, boost::join(encoding, ","));
            }
            this->keep_alive(true);
        }

        /// 绑定本次发送的协议交换并保持其存活，随后由 body_writer 通过 task_ 驱动。
        void
        attach_exchange(std::shared_ptr<client_exchange> exchange)
        {
            exchange_ = std::move(exchange);
            this->attach(exchange_.get(), exchange_->executor());
        }

      private:
        std::shared_ptr<client_exchange> exchange_;
    };
} // namespace httplib::client
