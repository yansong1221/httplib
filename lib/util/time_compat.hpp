#pragma once
#include <ctime>

namespace httplib::detail
{

    /// \brief 平台无关的 localtime：Windows 走 localtime_s，POSIX 走 localtime_r。
    inline void
    localtime_safe(std::tm* tm, std::time_t const* time)
    {
#ifdef _WIN32
        localtime_s(tm, time);
#else
        localtime_r(time, tm);
#endif
    }

    /// \brief 平台无关的 gmtime：Windows 走 gmtime_s，POSIX 走 gmtime_r。
    inline void
    gmtime_safe(std::tm* tm, std::time_t const* time)
    {
#ifdef _WIN32
        gmtime_s(tm, time);
#else
        gmtime_r(time, tm);
#endif
    }

} // namespace httplib::detail
