#pragma once

#include "httplib/db/conversion.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/db/value/field.hpp"
#include "httplib/db/value/mapping.hpp"
#include "httplib/dto/enum.hpp"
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
#include <tuple>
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
         * 枚举（需用 `HTTPLIB_ENUM` / `BOOST_DESCRIBE_ENUM` 描述，按枚举名文本读取）/
         * std::string / std::string_view / std::span<const std::byte> / text / blob / date /
         * datetime / time / timestamp / boost::json::value。
         * \param col 列下标。
         * \returns 列值；NULL 返回 nullopt。
         */
        template <typename T>
        std::optional<T> get(size_t col) const;

        template <typename T>
        std::optional<T> get(std::string_view name) const;

        /**
         * \brief 按成员名把当前行读成 DTO（无需手写列映射）。
         * \details 要求 T 用 `BOOST_DESCRIBE_STRUCT` / `BOOST_DESCRIBE_CLASS` 描述了公有数据成员，
         *          并用 \ref HTTPLIB_DTO 登记过（否则编译期 `static_assert`，防止别名只在部分
         *          翻译单元可见的 ODR 问题）；
         *          继承来的公有成员也会纳入映射（隐藏成员不外露）。
         *          每个成员默认以其名字作为列名；需要别的列名时用 \ref HTTPLIB_DTO_ALIAS 给成员指定别名。
         *          声明了 `httplib::db::skip_select` 的成员（见 \ref HTTPLIB_DTO_COLUMN）不会读取，
         *          结果集无需包含该列，成员保留 `T{}` 的默认值；全部成员都被跳过时抛 `std::invalid_argument`。
         *          NULL 语义与 \ref to(std::tuple) 相同：
         *          - 成员为 `std::optional<U>`：NULL → `nullopt`；
         *          - 成员为普通 `U`：NULL → 保留 `T{}` 的默认值，不覆盖。
         *          \n
         *          成员类型必须是 \ref get 支持的标量 / 枚举（需 `HTTPLIB_ENUM` 描述）/ 文本 / 时间 /
         *          `boost::json::value`。
         *          JSON 列的内容如何解释（例如转成另一个结构体）由调用方用 Boost.JSON 自行处理，
         *          数据库层不做特殊解析。
         * \throws db_exception 列名不存在（\ref error::column_not_found）或类型不匹配。
         */
        template <typename T>
        T to() const;

        /**
         * \brief 按成员映射把当前行读成 DTO。
         * \details \c cols 是 \ref map_column 组成的 `std::tuple`（通常由 \ref map_columns 组合）。
         *          逐项按列名取列，NULL 语义按成员类型分流：
         *          - 成员为 `std::optional<U>`：NULL → `nullopt`；
         *          - 成员为普通 `U`：NULL → 保留 `T{}` 的默认值，不覆盖。
         * \throws db_exception 列名不存在（\ref error::column_not_found）或类型不匹配。
         */
        template <typename T, typename... Cols>
        T to(std::tuple<Cols...> const& cols) const;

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

        template <typename>
        inline constexpr bool is_optional_v = false;

        template <typename U>
        inline constexpr bool is_optional_v<std::optional<U>> = true;

        /// 读一列到 DTO 成员：optional 成员 NULL → nullopt；普通成员 NULL → 不覆盖已有默认值。
        template <typename T, auto Member>
        void
        read_member(T& obj, row const& r, std::string_view name)
        {
            using member_type = std::remove_cvref_t<decltype(obj.*Member)>;
            if constexpr (is_optional_v<member_type>)
            {
                obj.*Member = r.template get<typename member_type::value_type>(name);
            }
            else
            {
                if (auto v = r.template get<member_type>(name))
                {
                    obj.*Member = std::move(*v);
                }
            }
        }

        /// 按列号读一列到 DTO 成员（预解析列号后批量读取用）；NULL 语义同 \ref read_member。
        template <typename T, auto Member>
        void
        read_member_at(T& obj, row const& r, std::size_t col)
        {
            using member_type = std::remove_cvref_t<decltype(obj.*Member)>;
            if constexpr (is_optional_v<member_type>)
            {
                obj.*Member = r.template get<typename member_type::value_type>(col);
            }
            else
            {
                if (auto v = r.template get<member_type>(col))
                {
                    obj.*Member = std::move(*v);
                }
            }
        }

        /// 按映射表把一行读成 DTO（值初始化，未取到值的成员保留其默认值）。
        template <typename T, typename... Cols>
        T
        read_object(row const& r, std::tuple<Cols...> const& cols)
        {
            T obj {};
            std::apply([&obj, &r](auto const&... c) { (read_member<T, c.member>(obj, r, c.name), ...); }, cols);
            return obj;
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
        else if constexpr (std::is_enum_v<T>)
        {
            static_assert(::httplib::dto::detail::described_enum_v<T>,
                          "db: enum type in row::get<T>() must be described with HTTPLIB_ENUM / BOOST_DESCRIBE_ENUM");
            if constexpr (::httplib::dto::detail::described_enum_v<T>)
            {
                T out {};
                if constexpr (::httplib::dto::detail::enum_numeric_v<T, ::httplib::dto::alias_scope::db>)
                {
                    if constexpr (::httplib::dto::detail::enum_underlying_unsigned_v<T>)
                    {
                        auto raw = as_uint64(col);
                        if (!raw)
                        {
                            return std::nullopt;
                        }
                        if (!::httplib::dto::detail::enum_from_uint64<T, ::httplib::dto::alias_scope::db>(*raw,
                                                                                                             out))
                        {
                            throw db_exception(make_error_code(error::type_mismatch),
                                               "db: unknown enum value: " + std::to_string(*raw));
                        }
                    }
                    else
                    {
                        auto raw = as_int64(col);
                        if (!raw)
                        {
                            return std::nullopt;
                        }
                        if (!::httplib::dto::detail::enum_from_int64<T, ::httplib::dto::alias_scope::db>(*raw,
                                                                                                            out))
                        {
                            throw db_exception(make_error_code(error::type_mismatch),
                                               "db: unknown enum value: " + std::to_string(*raw));
                        }
                    }
                    return out;
                }
                else
                {
                    auto sv = as_string(col);
                    if (!sv)
                    {
                        return std::nullopt;
                    }
                    if (!::httplib::dto::detail::enum_from_text<T, ::httplib::dto::alias_scope::db>(*sv, out))
                    {
                        throw db_exception(make_error_code(error::type_mismatch),
                                           "db: unknown enum value: " + std::string(*sv));
                    }
                    return out;
                }
            }
            else
            {
                return std::nullopt;
            }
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

    template <typename T>
    T
    row::to() const
    {
        static_assert(dto_row<T>, "db: row::to<T>() requires BOOST_DESCRIBE_STRUCT/CLASS with public data members");
        T obj {};
        detail::for_each_member<T>(column_operation::select,
                                   [this, &obj](auto Md, std::string_view name)
                                   { detail::read_member<T, decltype(Md)::pointer>(obj, *this, name); });
        return obj;
    }

    template <typename T, typename... Cols>
    T
    row::to(std::tuple<Cols...> const& cols) const
    {
        static_assert(sizeof...(Cols) > 0, "db: row::to requires at least one column mapping");
        return detail::read_object<T>(*this, cols);
    }

} // namespace httplib::db
