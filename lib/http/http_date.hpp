#pragma once
#include <ctime>
#include <string>

namespace httplib::detail
{

    /// \brief 把时间点格式化成 HTTP Date（RFC 7231 `IMF-fixdate`）。
    std::string format_http_gmt_date(std::time_t const& time);

    /// \brief 解析 HTTP Date。解析失败抛 std::runtime_error。
    std::time_t parse_http_gmt_date(std::string const& http_date);

} // namespace httplib::detail
