#include "http3_exchange.hpp"
#include "http/http3_bridge.hpp"
#include <boost/system/error_code.hpp>

namespace httplib::client
{
    boost::system::error_code
    http3_exchange::stream_error(std::uint64_t code) noexcept
    {
        switch (code)
        {
            case http::http3_bridge::request_cancelled:
                return net::error::make_error_code(net::error::operation_aborted);
            case http::http3_bridge::request_rejected:
                return net::error::make_error_code(net::error::connection_refused);
            case http::http3_bridge::excessive_load:
                return net::error::make_error_code(net::error::timed_out);
            default:
                return net::error::make_error_code(net::error::connection_reset);
        }
    }
} // namespace httplib::client
