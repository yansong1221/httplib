#pragma once
/// \brief 查询参数 ↔ 结构体：按成员名（或 `HTTPLIB_DTO_ALIAS` 别名）把 \ref params 读成
///        DTO，以及把 DTO 写成 \ref params。
///
/// 与数据库整行映射、JSON 适配器共用同一份 DTO 描述、登记、字段别名与参与标志：`HTTPLIB_DTO`
/// 描述并登记类型，`HTTPLIB_DTO_ALIAS` 给成员绑定名字，`HTTPLIB_DTO_COLUMN` 声明
/// `httplib::query::column` 的 `skip_read` / `skip_write`（读入时忽略该 key、保留默认值，
/// 写出时省略该 key；全部跳过时返回默认 DTO / 空 params，不抛错）。这里只看
/// `httplib::dto::query` 作用域的别名（没绑就回退通用别名，再没有就用成员名），所以 DB 列名、
/// JSON 字段名与 query key 可以各叫各的。这里只负责类型转换。
///
/// 键按**名字**匹配：多出来的 key 一律忽略；缺 key 不是错误——`std::optional` 成员得到
/// `nullopt`，其它成员保留结构体默认值。值无法转换时返回 / 抛出 `httplib::error::invalid_value`。
///
/// 成员形状只支持三种，其余在编译期 `static_assert` 拒绝：
/// - 标量：整数、浮点、`bool`、`std::string`——同名多值时取第一个；
/// - `std::optional<标量>`——缺 key 得到 `nullopt`；
/// - `std::vector<标量>`——收同名多值，缺 key 得到空列表。
///
/// 不支持的形状：嵌套 described 结构体（query 是扁平键值表，没有 `a.b` 这种语法）、
/// `std::string_view`（指向 `params` 的内部存储，DTO 活得比请求长就是悬垂）。
///
/// `req.query_params()`（URL 查询串）与 `req.as_form_urlencoded()`（表单体）返回同一个类型，
/// 所以同一套映射对两者都适用。
///
/// \code
///     struct page_query
///     {
///         int64_t index = 0;
///         std::optional<int64_t> size;
///         std::vector<std::string> tags;
///     };
///     HTTPLIB_DTO(page_query, (), (index, size, tags))
///     HTTPLIB_DTO_ALIAS(page_query, index, "page", httplib::dto::query)   // 只改 query key
///
///     auto q = httplib::query::from<page_query>(req.query_params());   // ?page=2&size=20&tags=a&tags=b
///     httplib::query::params p = httplib::query::to(q);                // 反向：客户端拼查询串
/// \endcode

#include "httplib/query/column.hpp"
#include "httplib/query/params.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <concepts>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::query
{
    namespace detail
    {
        template <typename>
        inline constexpr bool is_optional_v = false;

        template <typename U>
        inline constexpr bool is_optional_v<std::optional<U>> = true;

        template <typename>
        inline constexpr bool is_list_v = false;

        template <typename U>
        inline constexpr bool is_list_v<std::vector<U>> = true;

        /// 成员形状是否为受支持的三种之一（标量 / optional<标量> / vector<标量>）。
        /// 「标量」就是 \ref httplib::query::scalar，`std::string_view` 因此被排除在外。
        template <typename T>
        struct member_value : std::false_type
        {
        };

        template <typename T>
            requires scalar<T>
        struct member_value<T> : std::true_type
        {
        };

        template <typename U>
            requires scalar<U>
        struct member_value<std::optional<U>> : std::true_type
        {
        };

        template <typename U>
            requires scalar<U>
        struct member_value<std::vector<U>> : std::true_type
        {
        };

        template <typename T>
        inline constexpr bool member_value_v = member_value<std::remove_cvref_t<T>>::value;

        /// 成员形状不受支持时的统一诊断（`from` 与 `to` 共用这一份文案）。
        template <typename U>
        constexpr void
        require_member_value()
        {
            static_assert(member_value_v<U>,
                          "httplib: query::from<T>() / query::to(obj) support integral, floating-point, bool and "
                          "std::string members, optionally wrapped in std::optional or std::vector; nested "
                          "described types and std::string_view members are not supported");
        }

        /// 取一个原子值；缺 key 时 `out` 保持空且不算错误。
        template <typename U>
        boost::system::error_code
        fetch_scalar(std::optional<U>& out, params const& in, std::string const& key)
        {
            out.reset();
            auto value = in.try_at<U>(key);
            if (!value)
            {
                return value.error() == make_error_code(error::not_found) ? boost::system::error_code {}
                                                                          : value.error();
            }
            out = std::move(*value);
            return {};
        }

        /// 取同名多值；缺 key 得到空列表。
        template <typename U>
        boost::system::error_code
        fetch_list(std::vector<U>& out, params const& in, std::string const& key)
        {
            auto values = in.try_all<U>(key);
            if (!values)
            {
                return values.error();
            }
            out = *std::move(values);
            return {};
        }

        /**
         * \brief 把一个成员从参数读出来。
         * \return 成功（含「缺 key」）为空 `error_code`，否则原样带出值转换错误。
         */
        template <typename MT>
        boost::system::error_code
        read_member(MT& out, params const& in, std::string const& key)
        {
            using U = std::remove_cvref_t<MT>;
            require_member_value<U>();

            if constexpr (is_list_v<U>)
            {
                return fetch_list(out, in, key); // 缺 key → 空列表
            }
            else if constexpr (is_optional_v<U>)
            {
                using V = typename U::value_type;
                if constexpr (scalar<V>)
                {
                    return fetch_scalar(out, in, key); // 缺 key → nullopt
                }
                else
                {
                    require_member_value<V>(); // optional 里只允许标量
                }
            }
            else if constexpr (scalar<U>)
            {
                std::optional<U> value;
                if (auto ec = fetch_scalar(value, in, key))
                {
                    return ec;
                }
                if (value)
                {
                    out = std::move(*value); // 缺 key → 保留默认值
                }
                return {};
            }
            // 其余形状：上面的 static_assert 已经报错，这里不再实例化任何转换。
        }

        /// 把一个成员写进参数：`optional` 为空、`vector` 为空时不写键。
        template <typename MT>
        void
        write_member(params& out, std::string const& key, MT const& value)
        {
            using U = std::remove_cvref_t<MT>;
            require_member_value<U>();

            if constexpr (is_list_v<U>)
            {
                for (auto const& item : value)
                {
                    out.add(key, item);
                }
            }
            else if constexpr (is_optional_v<U>)
            {
                using V = typename U::value_type;
                if constexpr (scalar<V>)
                {
                    if (value)
                    {
                        out.add(key, *value);
                    }
                }
                else
                {
                    require_member_value<V>(); // optional 里只允许标量
                }
            }
            else if constexpr (scalar<U>)
            {
                out.add(key, value);
            }
        }

        /// T 是否是可整行映射的 DTO（described 且至少一个公有数据成员）。
        template <typename T, bool = boost::describe::has_describe_members<T>::value>
        inline constexpr bool is_mappable_v = false;

        template <typename T>
        inline constexpr bool is_mappable_v<T, true>
            = (boost::mp11::mp_size<boost::describe::describe_members<T, ::httplib::dto::detail::member_mods>>::value
               > 0);
    } // namespace detail

    /**
     * \brief 把查询参数读成 DTO；值无法转换时返回错误码，不抛异常。
     * \details 键名取 \ref HTTPLIB_DTO_ALIAS 别名，没有别名时用成员名；多出来的 key 忽略，
     *          缺 key 不算错误（`optional` → `nullopt`，其它成员保留默认值）。
     *          T 必须先用 \ref HTTPLIB_DTO 描述并登记（漏写是编译期 `static_assert`，
     *          这条 ODR 保护防止别名只在部分翻译单元可见）。
     * \return 成功时返回填好的 T；失败时为值转换错误（`error::invalid_value`）。
     */
    template <typename T>
    boost::system::result<T>
    try_from(params const& in)
    {
        static_assert(detail::is_mappable_v<T>,
                      "httplib: query::from<T>() requires BOOST_DESCRIBE_STRUCT/CLASS with public data members");
        HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
        static_assert(::httplib::dto::detail::require_unique_names_v<T, ::httplib::dto::alias_scope::query>,
                      "httplib: an HTTPLIB_DTO_ALIAS alias collides with another member name/alias of the same type");

        T obj {};
        boost::system::error_code ec;
        boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::dto::detail::member_mods>>(
            [&in, &obj, &ec](auto Md)
            {
                if (ec)
                {
                    return;
                }
                using M = std::remove_cvref_t<decltype(Md)>;
                if constexpr (::httplib::query::detail::dto_query_skips_read<M::pointer>())
                {
                    return;
                }
                std::string const key(::httplib::dto::detail::field_name_of<M, ::httplib::dto::alias_scope::query>());
                ec = detail::read_member(obj.*M::pointer, in, key);
            });
        if (ec)
        {
            return ec;
        }
        return obj;
    }

    /**
     * \brief 把查询参数读成 DTO；值无法转换时抛 `boost::system::system_error`。
     * \details 语义与 \ref try_from 相同，只是把错误码换成异常（与 \ref params::at 一致）。
     * \throws boost::system::system_error 值存在但无法转换为成员类型（`error::invalid_value`）。
     */
    template <typename T>
    T
    from(params const& in)
    {
        auto result = try_from<T>(in);
        if (!result)
        {
            throw boost::system::system_error(result.error());
        }
        return *std::move(result);
    }

    /**
     * \brief 把 DTO 写成查询参数（反向）。
     * \details 键名同样取别名 / 成员名；`optional` 为空与 `vector` 为空时**不写键**，
     *          `bool` 写成 `true` / `false`，整数与浮点交给 `std::to_string`。
     *          不做百分号编码——编码发生在 \ref params::encoded。
     * \note T 的成员形状限制与 \ref try_from 相同；同样要求已用 \ref HTTPLIB_DTO 登记。
     */
    template <typename T>
    params
    to(T const& obj)
    {
        static_assert(detail::is_mappable_v<T>,
                      "httplib: query::to(obj) requires BOOST_DESCRIBE_STRUCT/CLASS with public data members");
        HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
        static_assert(::httplib::dto::detail::require_unique_names_v<T, ::httplib::dto::alias_scope::query>,
                      "httplib: an HTTPLIB_DTO_ALIAS alias collides with another member name/alias of the same type");

        params out;
        boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::dto::detail::member_mods>>(
            [&obj, &out](auto Md)
            {
                using M = std::remove_cvref_t<decltype(Md)>;
                if constexpr (::httplib::query::detail::dto_query_skips_write<M::pointer>())
                {
                    return;
                }
                std::string const key(::httplib::dto::detail::field_name_of<M, ::httplib::dto::alias_scope::query>());
                detail::write_member(out, key, obj.*M::pointer);
            });
        return out;
    }

} // namespace httplib::query
