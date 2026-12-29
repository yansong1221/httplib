#pragma once
#include <ctime>
#include <string>
#include <string_view>

namespace httplib::http
{

    /// \brief 把时间点格式化成 HTTP Date（RFC 7231 `IMF-fixdate`）。
    std::string format_date(std::time_t const& time);

    /// \brief 解析 HTTP Date。解析失败抛 std::runtime_error。
    std::time_t parse_date(std::string const& http_date);

    /// \brief 服务端 Server 头的值（进程级静态串）。
    std::string_view server_name();

    /// \brief 当前线程按秒缓存的 HTTP Date。
    std::string_view current_http_date();

    /// \brief 当前线程按秒重建的通用响应头前缀："Server: ...\r\nDate: ...\r\n"。
    /// 指向线程本地缓存，调用方只在该线程内使用；每秒最多重建一次。
    std::string_view common_response_prefix();

} // namespace httplib::http
