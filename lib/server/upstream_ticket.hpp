#pragma once
#include <cstdint>
#include <string_view>

namespace httplib::server::detail
{
    /// \brief least_conn 在 url(req) 阶段已预留的 ticket，随 request 流转到 lease。
    struct reserved_upstream_ticket
    {
        std::uint64_t value = 0;
    };

    inline constexpr std::string_view reserved_upstream_ticket_tag = "httplib.upstream.reserved_ticket";

} // namespace httplib::server::detail
