#include "http2_bridge.hpp"

namespace httplib::server
{
    http2_bridge::http2_bridge(host& owner) noexcept : httplib::http::http2_bridge(role::server, owner) {}

    bool
    http2_bridge::submit_response(std::int32_t stream_id,
                                  httplib::http::response_message const& msg,
                                  bool end_stream_with_headers) noexcept
    {
        return submit_response_headers(stream_id, msg, end_stream_with_headers);
    }

    bool
    http2_bridge::submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept
    {
        return submit_informational_headers(stream_id, msg);
    }

    bool
    http2_bridge::submit_status_only(std::int32_t stream_id, unsigned int status_code) noexcept
    {
        return submit_status_only_headers(stream_id, status_code);
    }
} // namespace httplib::server
