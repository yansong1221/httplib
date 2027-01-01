#include "http2_bridge.hpp"

namespace httplib::client
{
    http2_bridge::http2_bridge(host& owner) noexcept : httplib::http::http2_bridge(role::client, owner) {}

    std::int32_t
    http2_bridge::submit_request(httplib::http::request_message const& msg,
                                 std::string_view scheme,
                                 std::string_view authority,
                                 bool end_stream_with_headers) noexcept
    {
        return submit_request_headers(msg, scheme, authority, end_stream_with_headers);
    }
} // namespace httplib::client
