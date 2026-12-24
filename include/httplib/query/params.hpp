#pragma once
/// \file
/// \brief 查询参数容器 `httplib::query::params`：URL 查询串与
///        `application/x-www-form-urlencoded` 表单体共用的有序键值表。
///
/// 模块门面是 `httplib/query.hpp`（连同 `httplib::query` 的 DTO 适配器一起带出）；只需要
/// 容器就包含本头，不会拉进 Boost.Describe。DTO 适配入口在 `httplib/query/conversion.hpp`。
///
/// 取值按类型分派（`at` / `at(key, fallback)` / `try_at` / `all` / `try_all`）：值无法转换
/// 报 `httplib::error::invalid_value`；缺 key 时 `at` / `try_at` 报 `not_found`，
/// `all` / `try_all` 返回空列表。
/// 类型放在 `httplib::query` 里（与目录、`client::http_client` / `server::http_server` 一致），
/// 根命名空间不再有 `httplib::query_params`。
#include "httplib/error.hpp"
#include "httplib/export.hpp"
#include "httplib/util/misc.hpp"
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <charconv>
#include <concepts>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::query
{
    /// \brief 能与参数字符串双向转换的标量类型（`bool` 属于整数，无需单列）。
    /// \details 「什么算 query 标量」只有这一处定义：`params` 的取值接口与
    ///          `httplib::query` 的 DTO 适配器共用；适配器额外把 `std::string_view` 排除在外
    ///          （视图指向容器内部存储，不适合放长生命周期的 DTO）。
    template <typename T>
    concept scalar = std::integral<T> || std::floating_point<T> || std::same_as<T, std::string>;

    /// \brief 标量，外加指向内部存储的只读 `std::string_view`。
    template <typename T>
    concept scalar_or_view = scalar<T> || std::same_as<T, std::string_view>;

    class HTTPLIB_API params
    {
      public:
        /// \brief 有序键值对列表：全部参数按出现顺序保存，同 key 的多值同样保持插入顺序。
        using container_type = std::vector<std::pair<std::string, std::string>>;

        /// \brief 取 key 对应的第一个值。
        /// \tparam T 返回类型，默认 \c std::string_view 。
        /// \param key 键。
        /// \return 转换后的第一个值。
        /// \throws std::runtime_error key 不存在时。
        /// \throws boost::system::system_error 值无法转换为 \c T 时（携带 \c invalid_value ）。
        /// \note 返回的 \c std::string_view 指向内部存储，对象被修改后失效。
        template <typename T = std::string_view>
            requires scalar_or_view<T>
        T
        at(std::string const& key) const
        {
            return value_or_throw(convert<T>(at_raw(key)));
        }

        /// \brief 同 at(key) ，但 key 不存在时返回 \p fallback 而不抛异常。
        /// \tparam T 返回类型，默认 \c std::string 。
        /// \param key 键。
        /// \param fallback key 不存在时的返回值。
        /// \return key 存在时的转换值，否则返回 \p fallback 。
        /// \throws boost::system::system_error key 存在但值无法转换为 \c T 时（携带 \c invalid_value ）。
        /// \note 非字符串类型必须显式指定 \c T （如 \c at<int64_t>("k", 0) ）。
        template <typename T = std::string>
            requires scalar<T>
        T
        at(std::string const& key, std::type_identity_t<T> const& fallback) const
        {
            auto value = find_raw(key);
            if (!value)
            {
                return fallback;
            }
            return value_or_throw(convert<T>(*value));
        }

        /// \brief 取 key 对应的第一个值，失败时返回错误码而不抛异常。
        /// \tparam T 返回类型，默认 \c std::string_view 。
        /// \param key 键。
        /// \return 成功时返回转换后的值；失败时返回 \ref httplib::error 中的
        ///         \c not_found 或 \c invalid_value 。
        /// \note 返回的 \c std::string_view 指向内部存储，对象被修改后失效。
        template <typename T = std::string_view>
            requires scalar_or_view<T>
        boost::system::result<T>
        try_at(std::string const& key) const
        {
            auto value = find_raw(key);
            if (!value)
            {
                return make_error_code(error::not_found);
            }
            return convert<T>(*value);
        }

        /// \brief 取 key 对应的全部值，按插入顺序。
        /// \tparam T 返回类型，默认 \c std::string_view 。
        /// \param key 键。
        /// \return 转换后的值列表；key 不存在时为空列表。
        /// \throws boost::system::system_error 任一值无法转换为 \c T 时（携带 \c invalid_value ）。
        /// \note 返回的视图指向内部存储，对象被修改后失效。
        template <typename T = std::string_view>
            requires scalar_or_view<T>
        std::vector<T>
        all(std::string const& key) const
        {
            return value_or_throw(try_all<T>(key));
        }

        /// \brief 取 key 对应的全部值，按插入顺序，失败时返回错误码而不抛异常。
        /// \tparam T 返回类型，默认 \c std::string_view 。
        /// \param key 键。
        /// \return 成功时返回转换后的值列表（key 不存在时为空列表，不是错误）；
        ///         失败时返回 \ref httplib::error 中的 \c invalid_value 。
        /// \note 返回的视图指向内部存储，对象被修改后失效。
        template <typename T = std::string_view>
            requires scalar_or_view<T>
        boost::system::result<std::vector<T>>
        try_all(std::string const& key) const
        {
            std::vector<T> result {};
            for (auto const& sv : all_raw(key))
            {
                auto value = convert<T>(sv);
                if (!value)
                {
                    return value.error();
                }
                result.push_back(*std::move(value));
            }
            return result;
        }

        /// \brief 追加一对 key/value，不影响同名 key 的已有值。
        /// \param key 键。
        /// \param val 值；\c bool 存为 \c "true" / \c "false" ，整数与浮点数走 \c std::to_string ，
        ///        其余可转换为 \c std::string_view 的类型按原文存入。
        template <typename T>
            requires scalar<T> || std::convertible_to<T, std::string_view>
        void
        add(std::string const& key, T const& val)
        {
            if constexpr (std::same_as<T, bool>)
            {
                add_raw(key, val ? "true" : "false");
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                add_raw(key, std::move(val));
            }
            else if constexpr (std::convertible_to<T, std::string_view>)
            {
                add_raw(key, std::string(std::string_view(val)));
            }
            else
            {
                add_raw(key, std::to_string(val));
            }
        }

        /// \brief 是否存在该 key。
        /// \param key 键。
        /// \return 存在返回 \c true ，否则 \c false 。
        bool has(std::string const& key) const;

        /// \brief 是否没有任何参数。
        /// \return 无参数时返回 \c true 。
        bool empty() const;

        /// \brief 底层有序键值对列表，全部参数及同 key 的多值均保持插入顺序。
        /// \return 内部存储的常量引用。
        container_type const& entries() const;

        /// \brief 解析 \c application/x-www-form-urlencoded 内容，覆盖现有参数。
        ///        `+` 还原为空格；非法 `%` 转义所在的 key/value 原样保留。
        /// \param content 形如 \c a=1&b=2 的已编码文本；空串表示清空。
        /// \return 解析是否成功（当前实现恒为 \c true ）。
        bool decode(std::string_view content);

        /// \brief 编码为 \c application/x-www-form-urlencoded 文本（空格为 `+`）。
        /// \return 形如 \c a=1&b=2 的字符串；同名 key 按插入顺序保留。
        std::string encoded() const;

      private:
        /// \brief 追加原始 key/value，不做类型转换。
        void add_raw(std::string const& key, std::string const& val);

        /// \brief 取 key 的第一个原始值；未命中返回空。
        std::optional<std::string_view> find_raw(std::string const& key) const;

        /// \brief 取 key 的第一个原始值。
        /// \throws std::runtime_error key 不存在时。
        std::string_view at_raw(std::string const& key) const;

        /// \brief 取 key 的全部原始值，按插入顺序。
        std::vector<std::string_view> all_raw(std::string const& key) const;

        /// \brief 取 result 中的值，失败时抛出带错误码的异常。
        /// \throws boost::system::system_error result 持有错误时。
        template <typename T>
        static T
        value_or_throw(boost::system::result<T> result)
        {
            if (!result)
            {
                throw boost::system::system_error(result.error());
            }
            return *std::move(result);
        }

        /// \brief 把原始字符串转换为 \c T 。
        /// \return 成功时返回值；失败时返回 \c error::invalid_value 。
        template <typename T>
            requires scalar_or_view<T>
        static boost::system::result<T>
        convert(std::string_view sv)
        {
            if constexpr (std::same_as<T, std::string_view>)
            {
                return sv;
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                return std::string(sv);
            }
            else if constexpr (std::same_as<T, bool>)
            {
                if (sv == "1" || sv == "true")
                {
                    return true;
                }
                if (sv == "0" || sv == "false")
                {
                    return false;
                }
                return make_error_code(error::invalid_value);
            }
            else
            {
                T val {};
                auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
                if (ec != std::errc {} || p != sv.data() + sv.size())
                {
                    return make_error_code(error::invalid_value);
                }
                return val;
            }
        }

        /// \brief 底层存储：全部参数按出现顺序保存，同 key 的多值按插入顺序。
        container_type params_;
    };
} // namespace httplib::query
