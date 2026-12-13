#pragma once

#include "httplib/export.hpp"
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::db
{

    /// UTC 时间点（TIMESTAMP 等时区敏感列专用，与 \ref datetime 无时区墙上时钟区分）。
    using timestamp = std::chrono::system_clock::time_point;

    /**
     * \brief 日期（年/月/日）。
     */
    struct HTTPLIB_API date
    {
        unsigned year = 0, month = 0, day = 0;

        /// 是否为合法日期（含闰年/大小月校验）。
        bool is_valid() const noexcept;
        /// 是否闰年。
        bool is_leap_year() const noexcept;
        /// 该年该月的天数（month 非法返回 0）。
        unsigned days_in_month() const noexcept;

        /// 转为 std::chrono::sys_days（自纪元起的天数）。
        std::chrono::sys_days to_sys_days() const;
        /// 由 std::chrono::sys_days 构造。
        static date from_sys_days(std::chrono::sys_days ds) noexcept;

        date& operator+=(std::chrono::days n);
        date& operator-=(std::chrono::days n);

        /// 格式化为 ISO 8601（YYYY-MM-DD）。
        std::string to_string() const;
        /// 解析 ISO 8601（YYYY-MM-DD），非法返回 nullopt。
        static std::optional<date> from_string(std::string_view sv);

        auto operator<=>(date const&) const = default;
        bool operator==(date const&) const = default;
    };

    HTTPLIB_API date operator+(date d, std::chrono::days n);
    HTTPLIB_API date operator-(date d, std::chrono::days n);
    HTTPLIB_API std::chrono::days operator-(date const& a, date const& b);

    /**
     * \brief 时间（时/分/秒/微秒）。
     */
    struct HTTPLIB_API time
    {
        unsigned hour = 0, minute = 0, second = 0;
        unsigned long microsecond = 0;
        bool negative = false; ///< 是否整体为负（负 TIME）。

        /// 是否为合法时间（hour 可为任意非负值，分钟/秒 < 60，微秒 < 1e6）。
        bool is_valid() const noexcept;
        /// 转为 std::chrono::microseconds 时长（可为负）。
        std::chrono::microseconds to_duration() const noexcept;
        /// 总微秒数（可为负）。
        int64_t total_microseconds() const noexcept;
        /// 由时长构造（支持负值）。
        static time from_duration(std::chrono::microseconds d) noexcept;
        /// 格式化为 [-]HH:MM:SS[.ffffff]。
        std::string to_string() const;
        /// 解析 [-]HH:MM:SS[.ffffff]，非法返回 nullopt。
        static std::optional<time> from_string(std::string_view sv);

        std::strong_ordering operator<=>(time const& other) const noexcept;
        bool operator==(time const& other) const noexcept;
    };

    /**
     * \brief 日期时间（date 与 time 的组合）。
     */
    struct HTTPLIB_API datetime
        : date
        , time
    {
        /// 是否为合法日期时间。
        bool is_valid() const noexcept;
        /// 把墙上时钟当作 UTC 时间点（无时区换算）。
        timestamp to_utc_time_point() const;
        /// 由 UTC 时间点构造（无时区换算）。
        static datetime from_utc_time_point(timestamp tp) noexcept;
        /// 把本地时区墙上时钟转成 UTC 时间点（运行时按本地时区换算）。
        timestamp to_local_time_point() const;
        /// 把 UTC 时间点转成本地时区墙上时钟（运行时按本地时区换算）。
        static datetime from_local_time_point(timestamp tp) noexcept;
        /// 格式化为 YYYY-MM-DD HH:MM:SS[.ffffff]。
        std::string to_string() const;
        /// 解析 YYYY-MM-DD HH:MM:SS[.ffffff]，非法返回 nullopt。
        static std::optional<datetime> from_string(std::string_view sv);

        auto operator<=>(datetime const&) const = default;
        bool operator==(datetime const&) const = default;
    };

    /// 两个日期时间的差值（微秒）。
    HTTPLIB_API std::chrono::microseconds operator-(datetime const& a, datetime const& b);

} // namespace httplib::db

namespace std
{
    template <>
    struct hash<httplib::db::date>
    {
        size_t
        operator()(httplib::db::date const& d) const noexcept
        {
            size_t h = std::hash<unsigned> {}(d.year);
            h = h * 31u + std::hash<unsigned> {}(d.month);
            h = h * 31u + std::hash<unsigned> {}(d.day);
            return h;
        }
    };

    template <>
    struct hash<httplib::db::time>
    {
        size_t
        operator()(httplib::db::time const& t) const noexcept
        {
            return std::hash<int64_t> {}(t.to_duration().count());
        }
    };

    template <>
    struct hash<httplib::db::datetime>
    {
        size_t
        operator()(httplib::db::datetime const& dt) const noexcept
        {
            size_t h = std::hash<httplib::db::date> {}(static_cast<httplib::db::date const&>(dt));
            h = h * 31u + std::hash<httplib::db::time> {}(static_cast<httplib::db::time const&>(dt));
            return h;
        }
    };
} // namespace std
