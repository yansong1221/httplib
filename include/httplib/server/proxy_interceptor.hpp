#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/server/server_fwd.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>

namespace httplib::server
{
    class HTTPLIB_API proxy_interceptor
    {
      public:
        virtual ~proxy_interceptor() = default;

        virtual net::awaitable<void>
        on_upstream_request(request& req, httplib::headers& upstream_headers, std::string const& upstream_url)
        {
            co_return;
        }
        virtual net::awaitable<void>
        on_upstream_request_body(net::const_buffer buffer, bool more)
        {
            co_return;
        }
        virtual net::awaitable<void>
        on_upstream_response(request& req,
                             httplib::status upstream_status,
                             httplib::headers const& upstream_resp_headers)
        {
            co_return;
        }
        virtual net::awaitable<void>
        on_upstream_response_body(net::const_buffer buffer, bool more)
        {
            co_return;
        }
    };
} // namespace httplib::server
