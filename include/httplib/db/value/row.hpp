#pragma once

#include "httplib/db/error.hpp"
#include "httplib/db/value/field.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/export.hpp"
#include <boost/json/value.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace httplib::db
{

    /**
     * \brief 结果集中的一行。
     * \details
     * 通过 \ref result::operator[] 或 \ref result::iterator 获取。
     * \n
     * 标量/日期列值为拥有型；文本/二进制列值可为拥有或借用（借用时指向后端 buffer，由
     * \ref text / \ref blob 内部锚点保活），均随 result 存活；行本身是 result 的视图，
     * result 销毁后行即失效。
     */
    class HTTPLIB_API row
    {
      public:
        /// 该行的列数。
        size_t size() const;
        /// 按列名查找列下标，找不到抛异常。
        size_t column(std::string_view name) const;
        /// 判断指定列是否为 NULL。
        bool is_null(size_t col) const;
        bool is_null(std::string_view name) const;

        std::optional<std::string_view> as_string(size_t col) const;
        std::optional<std::string_view> as_string(std::string_view name) const;

        /// 按 text（拥有/借用一体）取值，返回存储值的拷贝（共享底层锚点）；
        /// 返回的 text 自带锚点，其 data() 在 text 存活期内有效（不随 result 销毁失效）。
        std::optional<text> as_text(size_t col) const;
        std::optional<text> as_text(std::string_view name) const;

        std::optional<int64_t> as_int64(size_t col) const;
        std::optional<int64_t> as_int64(std::string_view name) const;

        std::optional<uint64_t> as_uint64(size_t col) const;
        std::optional<uint64_t> as_uint64(std::string_view name) const;

        std::optional<double> as_double(size_t col) const;
        std::optional<double> as_double(std::string_view name) const;

        std::optional<float> as_float(size_t col) const;
        std::optional<float> as_float(std::string_view name) const;

        std::optional<bool> as_bool(size_t col) const;
        std::optional<bool> as_bool(std::string_view name) const;

        std::optional<std::span<std::byte const>> as_blob(size_t col) const;
        std::optional<std::span<std::byte const>> as_blob(std::string_view name) const;

        /// 按 blob（拥有/借用一体）取值，返回存储值的拷贝（共享底层锚点）；
        /// 返回的 blob 自带锚点，其 data() 在 blob 存活期内有效（不随 result 销毁失效）。
        std::optional<blob> as_blob_value(size_t col) const;
        std::optional<blob> as_blob_value(std::string_view name) const;

        std::optional<boost::json::value> as_json(size_t col) const;
        std::optional<boost::json::value> as_json(std::string_view name) const;

        std::optional<date> as_date(size_t col) const;
        std::optional<date> as_date(std::string_view name) const;

        std::optional<datetime> as_datetime(size_t col) const;
        std::optional<datetime> as_datetime(std::string_view name) const;

        std::optional<time> as_time(size_t col) const;
        std::optional<time> as_time(std::string_view name) const;

        std::optional<timestamp> as_timestamp(size_t col) const;
        std::optional<timestamp> as_timestamp(std::string_view name) const;

        /**
         * \brief 按模板参数类型读取列值。
         * \details
         * 支持 int64_t / uint64_t / int / unsigned / short / unsigned short / double / float / bool /
         * std::string / std::string_view / std::span<const std::byte> / text / blob / date / datetime /
         * time / timestamp / boost::json::value。
         * \param col 列下标。
         * \returns 列值；NULL 返回 nullopt。
         */
        template <typename T>
        std::optional<T> get(size_t col) const;

        template <typename T>
        std::optional<T> get(std::string_view name) const;

      private:
        row(result const* parent, size_t idx) noexcept;

        result const* parent_ = nullptr;
        size_t idx_ = 0;

        friend class result;
    };

} // namespace httplib::db

namespace httplib::db
{

    namespace detail
    {
        /// 把 int64 窄化到更小的整数类型，越界抛异常。
        template <typename T>
        std::optional<T>
        narrow_int(std::optional<int64_t> v)
        {
            if (!v)
            {
                return std::nullopt;
            }
            if (*v < static_cast<int64_t>(std::numeric_limits<T>::min())
                || *v > static_cast<int64_t>(std::numeric_limits<T>::max()))
            {
                throw db_exception(make_error_code(error::type_mismatch), "db: value out of range for integer type");
            }
            return static_cast<T>(*v);
        }

        template <typename T>
        std::optional<T>
        narrow_uint(std::optional<uint64_t> v)
        {
            if (!v)
            {
                return std::nullopt;
            }
            if (*v > static_cast<uint64_t>(std::numeric_limits<T>::max()))
            {
                throw db_exception(make_error_code(error::type_mismatch), "db: value out of range for integer type");
            }
            return static_cast<T>(*v);
        }
    } // namespace detail

    template <typename T>
    std::optional<T>
    row::get(size_t col) const
    {
        if constexpr (std::is_same_v<T, int64_t>)
        {
            return as_int64(col);
        }
        else if constexpr (std::is_same_v<T, uint64_t>)
        {
            return as_uint64(col);
        }
        else if constexpr (std::is_same_v<T, int>)
        {
            return detail::narrow_int<int>(as_int64(col));
        }
        else if constexpr (std::is_same_v<T, unsigned>)
        {
            return detail::narrow_uint<unsigned>(as_uint64(col));
        }
        else if constexpr (std::is_same_v<T, short>)
        {
            return detail::narrow_int<short>(as_int64(col));
        }
        else if constexpr (std::is_same_v<T, unsigned short>)
        {
            return detail::narrow_uint<unsigned short>(as_uint64(col));
        }
        else if constexpr (std::is_same_v<T, double>)
        {
            return as_double(col);
        }
        else if constexpr (std::is_same_v<T, float>)
        {
            return as_float(col);
        }
        else if constexpr (std::is_same_v<T, bool>)
        {
            return as_bool(col);
        }
        else if constexpr (std::is_same_v<T, std::string_view>)
        {
            return as_string(col);
        }
        else if constexpr (std::is_same_v<T, std::string>)
        {
            auto sv = as_string(col);
            return sv ? std::optional<std::string>(std::string(*sv)) : std::nullopt;
        }
        else if constexpr (std::is_same_v<T, std::span<std::byte const>>)
        {
            return as_blob(col);
        }
        else if constexpr (std::is_same_v<T, text>)
        {
            return as_text(col);
        }
        else if constexpr (std::is_same_v<T, blob>)
        {
            return as_blob_value(col);
        }
        else if constexpr (std::is_same_v<T, date>)
        {
            return as_date(col);
        }
        else if constexpr (std::is_same_v<T, datetime>)
        {
            return as_datetime(col);
        }
        else if constexpr (std::is_same_v<T, time>)
        {
            return as_time(col);
        }
        else if constexpr (std::is_same_v<T, timestamp>)
        {
            return as_timestamp(col);
        }
        else if constexpr (std::is_same_v<T, boost::json::value>)
        {
            return as_json(col);
        }
        else
        {
            static_assert(sizeof(T) == 0, "db: unsupported get<T> type");
        }
    }

    template <typename T>
    std::optional<T>
    row::get(std::string_view name) const
    {
        return get<T>(column(name));
    }

} // namespace httplib::db
