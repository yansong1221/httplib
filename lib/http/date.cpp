#include "date.hpp"
#include "httplib/version.hpp"
#include "util/time_compat.hpp"
#include <array>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#if defined(__linux__)
#include <time.h>
#endif

namespace httplib::http
{
    using httplib::detail::gmtime_safe;
    using httplib::detail::localtime_safe;

    namespace
    {
        inline std::time_t
        coarse_now_seconds() noexcept
        {
#if defined(__linux__)
            timespec ts {};
            if (::clock_gettime(CLOCK_REALTIME_COARSE, &ts) == 0)
            {
                return static_cast<std::time_t>(ts.tv_sec);
            }
#endif
            return std::time(nullptr);
        }
    } // namespace

    namespace
    {

        /// 本机时区相对 GMT 的偏移（秒）。首次调用时求一次，之后复用。
        inline long
        gmt_timezone_offset()
        {
            static long const offset = []()
            {
                std::time_t now = std::time(nullptr);
                std::tm local_tm;
                std::tm gmt_tm;
                localtime_safe(&local_tm, &now);
                gmtime_safe(&gmt_tm, &now);
                return std::mktime(&local_tm) - std::mktime(&gmt_tm);
            }();
            return offset;
        }

    } // namespace

    std::string
    format_date(std::time_t const& time)
    {
        std::tm tm {};

        gmtime_safe(&tm, &time);

        static std::array<char const*, 7> const WEEKDAY = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static std::array<char const*, 12> const MONTH
            = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

        char buf[64] = { 0 };
        std::snprintf(buf,
                      sizeof(buf),
                      "%s, %02d %s %04d %02d:%02d:%02d GMT",
                      WEEKDAY[tm.tm_wday],
                      tm.tm_mday,
                      MONTH[tm.tm_mon],
                      tm.tm_year + 1900,
                      tm.tm_hour,
                      tm.tm_min,
                      tm.tm_sec);
        return buf;
    }

    std::time_t
    parse_date(std::string const& http_date)
    {
        std::tm tm = {};
        std::istringstream iss(http_date);

        // Parse the HTTP date string into a tm struct
        iss >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S GMT");

        if (iss.fail())
        {
            throw std::runtime_error("Failed to parse HTTP date string");
        }
        // Convert tm to time_t (seconds since epoch)
        std::time_t tt = mktime(&tm); // timegm is not standard but widely available

        tt += gmt_timezone_offset();

        // Convert time_t to system_clock::time_point
        return tt;
    }

    std::string_view
    server_name()
    {
        static std::string const value = std::string("httplib/") + HTTPLIB_VERSION_STRING;
        return value;
    }

    namespace
    {
        struct date_cache
        {
            std::time_t last_time = 0;
            std::string date;
            std::string prefix;

            void
            refresh()
            {
                auto const now = coarse_now_seconds();
                if (now != last_time)
                {
                    date = format_date(now);
                    auto const name = server_name();
                    prefix.clear();
                    prefix.append("Server: ");
                    prefix.append(name.data(), name.size());
                    prefix.append("\r\nDate: ");
                    prefix.append(date);
                    prefix.append("\r\n");
                    last_time = now;
                }
            }
        };
    } // namespace

    std::string_view
    current_http_date()
    {
        static thread_local date_cache cache = []()
        {
            date_cache c;
            c.refresh();
            return c;
        }();
        cache.refresh();
        return cache.date;
    }

    std::string_view
    common_response_prefix()
    {
        static thread_local date_cache cache = []()
        {
            date_cache c;
            c.refresh();
            return c;
        }();
        cache.refresh();
        return cache.prefix;
    }

} // namespace httplib::http
