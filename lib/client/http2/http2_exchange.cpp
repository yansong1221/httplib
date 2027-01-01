#include "http2_exchange.hpp"
#include "client/http2/http2_bridge.hpp"
#include <boost/system/error_code.hpp>

namespace httplib::client
{
    boost::system::error_code
    http2_exchange::stream_error(std::uint32_t code) noexcept
    {
        switch (code)
        {
            case http2_bridge::cancel:
                return net::error::make_error_code(net::error::operation_aborted);
            case http2_bridge::refused_stream:
                return net::error::make_error_code(net::error::connection_refused);
            case http2_bridge::enhance_your_calm:
                return net::error::make_error_code(net::error::timed_out);
            default:
                return net::error::make_error_code(net::error::connection_reset);
        }
    }
} // namespace httplib::client
