#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/server/server_fwd.hpp"
#include <boost/asio/awaitable.hpp>

namespace httplib::server
{
    class HTTPLIB_API ws_interceptor
    {
      public:
        virtual ~ws_interceptor() = default;

        virtual net::awaitable<void>
        on_upstream_request(request& req, httplib::headers& upstream_headers, std::string const& upstream_url)
        {
            co_return;
        }
        virtual net::awaitable<void>
        on_upstream_send(std::string_view data, bool binary)
        {
            co_return;
        }
        virtual net::awaitable<void>
        on_upstream_recv(std::string_view data, bool binary)
        {
            co_return;
        }
    };
} // namespace httplib::server
