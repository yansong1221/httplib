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
/// 键按**名字**匹配：多出来的 key 一律忽略。没写 `std::optional` 的成员是**必填**的，
/// 缺 key 返回 / 抛出 `httplib::error::not_found`；`std::optional` 成员缺 key 得到 `nullopt`；
/// 值无法转换时返回 / 抛出 `httplib::error::invalid_value`。`skip_read` 成员不参与读取，
/// 保留默认值。
///
/// 成员形状只支持四种，其余在编译期 `static_assert` 拒绝：
/// - 标量：整数、浮点、`bool`、`std::string`，或用 `HTTPLIB_ENUM` / `HTTPLIB_NESTED_ENUM`
///   描述的枚举（按枚举名文本读写）——必填，同名多值时取第一个；
/// - `std::optional<标量>`——缺 key 得到 `nullopt`；
/// - `std::vector<标量>`——必填，收同名多值（空列表只在写出方向出现）；
/// - `std::optional<std::vector<标量>>`——缺 key 得到 `nullopt`，有 key 收同名多值
///   （`?k=` 是一个空字符串值，不是空列表），用于区分「没传」与「传了」。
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

#include "httplib/dto/enum.hpp"
#include "httplib/query/column.hpp"
#include "httplib/query/params.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <charconv>
#include <concepts>
#include <cstdint>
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
        // ---- query 作用域辅助（本头唯一读取 `httplib::dto::alias_scope::query` 的位置） ----

        /// 成员在 query 侧的键名：`dto::query` 别名 > 通用别名 > 成员名。
        template <typename Md>
        constexpr std::string_view
        member_name() noexcept
        {
            return ::httplib::dto::detail::field_name_of<Md, ::httplib::dto::alias_scope::query>();
        }

        /// 同层成员的 query 键名是否两两不冲突（诊断详见 `httplib::dto::detail::require_unique_names_v`）。
        template <typename T>
        inline constexpr bool require_unique_names_v
            = ::httplib::dto::detail::require_unique_names_v<T, ::httplib::dto::alias_scope::query>;

        /// 枚举在 query 作用域下是否按底层整数读写（数字模式）。
        template <typename E>
        inline constexpr bool enum_numeric_v
            = ::httplib::dto::detail::enum_numeric_v<E, ::httplib::dto::alias_scope::query>;

        /// 枚举值 → query 作用域下的文本名（别名优先）；未匹配返回空。
        template <typename E>
        constexpr std::string_view
        enum_name_of(E v) noexcept
        {
            return ::httplib::dto::detail::enum_name_of<E, ::httplib::dto::alias_scope::query>(v);
        }

        /// query 作用域下的文本名 → 枚举值（接受别名与原枚举名）。
        template <typename E>
        bool
        enum_from_text(std::string_view name, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_text<E, ::httplib::dto::alias_scope::query>(name, out);
        }

        /// 数字 → 枚举值（有符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_int64(int64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_int64<E, ::httplib::dto::alias_scope::query>(raw, out);
        }

        /// 数字 → 枚举值（无符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_uint64(uint64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_uint64<E, ::httplib::dto::alias_scope::query>(raw, out);
        }

        template <typename>
        inline constexpr bool is_list_v = false;

        template <typename U>
        inline constexpr bool is_list_v<std::vector<U>> = true;

        /// 标量成员可用的类型：\ref httplib::query::scalar，或已用 `HTTPLIB_ENUM` /
        /// `HTTPLIB_NESTED_ENUM` 描述的枚举。
        template <typename T>
        concept dto_scalar = scalar<T> || ::httplib::dto::detail::described_enum_v<T>;

        /// 成员形状里是否包含只用 `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM` 描述、
        /// 没有用 `HTTPLIB_*` 宏登记的枚举（用于给出针对性诊断）。
        template <typename T>
        inline constexpr bool has_unregistered_enum_v = ::httplib::dto::detail::unregistered_enum_v<T>;

        template <typename U>
        inline constexpr bool has_unregistered_enum_v<std::optional<U>> = has_unregistered_enum_v<U>;

        template <typename U>
        inline constexpr bool has_unregistered_enum_v<std::vector<U>> = has_unregistered_enum_v<U>;

        /// 把 optional / vector 逐层解包到最内层类型：诊断里指向真正未登记的枚举，
        /// 而不是 `std::optional<枚举>` / `std::vector<枚举>` 这类包装类型。
        template <typename T>
        struct unwrap_member_type
        {
            using type = T;
        };

        template <typename U>
        struct unwrap_member_type<std::optional<U>>
        {
            using type = typename unwrap_member_type<U>::type;
        };

        template <typename U>
        struct unwrap_member_type<std::vector<U>>
        {
            using type = typename unwrap_member_type<U>::type;
        };

        template <typename T>
        using unwrap_member_type_t = typename unwrap_member_type<std::remove_cvref_t<T>>::type;

        /// 成员形状是否为受支持的四种之一（标量 / optional<标量> / vector<标量> /
        /// optional<vector<标量>>）。「标量」就是 \ref dto_scalar（`std::string_view`
        /// 因此被排除在外）。
        template <typename T>
        struct member_value : std::false_type
        {
        };

        template <typename T>
            requires dto_scalar<T>
        struct member_value<T> : std::true_type
        {
        };

        template <typename U>
            requires dto_scalar<U>
        struct member_value<std::optional<U>> : std::true_type
        {
        };

        template <typename U>
            requires dto_scalar<U>
        struct member_value<std::vector<U>> : std::true_type
        {
        };

        template <typename U>
            requires dto_scalar<U>
        struct member_value<std::optional<std::vector<U>>> : std::true_type
        {
        };

        template <typename T>
        inline constexpr bool member_value_v = member_value<std::remove_cvref_t<T>>::value;

        /// 成员形状不受支持时的统一诊断（`from` 与 `to` 共用这一份文案）。
        template <typename U>
        constexpr void
        require_member_value()
        {
            if constexpr (has_unregistered_enum_v<U>)
            {
                HTTPLIB_ENUM_DETAIL_REQUIRE_DESCRIBED(unwrap_member_type_t<U>);
            }
            else
            {
                static_assert(member_value_v<U>,
                              "httplib: query::from<T>() / query::to(obj) support integral, floating-point, bool, "
                              "std::string and described enum (HTTPLIB_ENUM / HTTPLIB_NESTED_ENUM) members, wrapped "
                              "in std::optional or std::vector (including std::optional<std::vector<...>>); nested "
                              "described types and std::string_view members are not supported");
            }
        }

        /// 数字模式枚举：把十进制文本解析成底层整数，再映射到描述过的枚举值。
        template <typename U>
        bool
        parse_enum_number(std::string_view text, U& out) noexcept
        {
            if constexpr (::httplib::dto::detail::enum_underlying_unsigned_v<U>)
            {
                uint64_t raw = 0;
                auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), raw);
                if (ec != std::errc {} || ptr != text.data() + text.size())
                {
                    return false;
                }
                return enum_from_uint64<U>(raw, out);
            }
            else
            {
                int64_t raw = 0;
                auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), raw);
                if (ec != std::errc {} || ptr != text.data() + text.size())
                {
                    return false;
                }
                return enum_from_int64<U>(raw, out);
            }
        }

        /// 读取一个标量 key；文本模式枚举按枚举名 / 别名解析，数字模式枚举按底层整数解析。
        template <typename U>
        boost::system::result<U>
        parse_scalar(params const& in, std::string const& key)
        {
            if constexpr (::httplib::dto::detail::described_enum_v<U>)
            {
                auto sv = in.try_at<std::string_view>(key);
                if (!sv)
                {
                    return sv.error();
                }
                U val {};
                if constexpr (enum_numeric_v<U>)
                {
                    if (!parse_enum_number<U>(*sv, val))
                    {
                        return make_error_code(error::invalid_value);
                    }
                }
                else
                {
                    if (!enum_from_text<U>(*sv, val))
                    {
                        return make_error_code(error::invalid_value);
                    }
                }
                return val;
            }
            else
            {
                return in.try_at<U>(key);
            }
        }

        /// 读取某个 key 的全部同名值；枚举按该作用域的文本 / 数字模式逐个解析。
        template <typename U>
        boost::system::result<std::vector<U>>
        parse_list(params const& in, std::string const& key)
        {
            if constexpr (::httplib::dto::detail::described_enum_v<U>)
            {
                auto raws = in.try_all<std::string_view>(key);
                if (!raws)
                {
                    return raws.error();
                }
                std::vector<U> out;
                out.reserve(raws->size());
                for (auto sv : *raws)
                {
                    U val {};
                    if constexpr (enum_numeric_v<U>)
                    {
                        if (!parse_enum_number<U>(sv, val))
                        {
                            return make_error_code(error::invalid_value);
                        }
                    }
                    else
                    {
                        if (!enum_from_text<U>(sv, val))
                        {
                            return make_error_code(error::invalid_value);
                        }
                    }
                    out.push_back(val);
                }
                return out;
            }
            else
            {
                return in.try_all<U>(key);
            }
        }

        /// 取一个必填原子值；缺 key 返回 `not_found`。
        template <typename U>
        boost::system::error_code
        fetch_scalar(U& out, params const& in, std::string const& key)
        {
            auto value = parse_scalar<U>(in, key);
            if (!value)
            {
                return value.error();
            }
            out = *std::move(value);
            return {};
        }

        /// 取一个可选原子值；缺 key 时 `out` 保持空（`nullopt`）且不算错误。
        template <typename U>
        boost::system::error_code
        fetch_optional_scalar(std::optional<U>& out, params const& in, std::string const& key)
        {
            out.reset();
            auto value = parse_scalar<U>(in, key);
            if (!value)
            {
                return value.error() == make_error_code(error::not_found) ? boost::system::error_code {}
                                                                          : value.error();
            }
            out = *std::move(value);
            return {};
        }

        /// 取必填的同名多值；缺 key 返回 `not_found`。
        template <typename U>
        boost::system::error_code
        fetch_list(std::vector<U>& out, params const& in, std::string const& key)
        {
            if (!in.has(key))
            {
                return make_error_code(error::not_found);
            }
            auto values = parse_list<U>(in, key);
            if (!values)
            {
                return values.error();
            }
            out = *std::move(values);
            return {};
        }

        /// 取同名多值；缺 key 时 `out` 保持空（`nullopt`）且不算错误。
        template <typename U>
        boost::system::error_code
        fetch_optional_list(std::optional<std::vector<U>>& out, params const& in, std::string const& key)
        {
            if (!in.has(key))
            {
                out.reset();
                return {};
            }
            auto values = parse_list<U>(in, key);
            if (!values)
            {
                return values.error();
            }
            out = *std::move(values);
            return {};
        }

        /**
         * \brief 把一个成员从参数读出来。
         * \return 成功为空 `error_code`；缺必填 key 为 `not_found`，值无法转换为 `invalid_value`。
         */
        template <typename MT>
        boost::system::error_code
        read_member(MT& out, params const& in, std::string const& key)
        {
            using U = std::remove_cvref_t<MT>;
            require_member_value<U>();

            if constexpr (is_list_v<U>)
            {
                return fetch_list(out, in, key); // 缺 key → not_found
            }
            else if constexpr (::httplib::dto::detail::is_optional_v<U>)
            {
                using V = typename U::value_type;
                if constexpr (dto_scalar<V>)
                {
                    return fetch_optional_scalar(out, in, key); // 缺 key → nullopt
                }
                else if constexpr (is_list_v<V>)
                {
                    using E = typename V::value_type;
                    if constexpr (dto_scalar<E>)
                    {
                        return fetch_optional_list(out, in, key); // 缺 key → nullopt
                    }
                    else
                    {
                        require_member_value<V>();
                    }
                }
                else
                {
                    require_member_value<V>(); // optional 里只允许标量或 vector<标量>
                }
            }
            else if constexpr (dto_scalar<U>)
            {
                return fetch_scalar(out, in, key); // 缺 key → not_found，成功才写入
            }
            // 其余形状：上面的 static_assert 已经报错，这里不再实例化任何转换。
        }

        /// 写一个标量值：文本模式枚举写别名 / 枚举名（未匹配值退回底层整数文本）；
        /// 数字模式枚举写底层整数的十进制文本。
        template <typename U>
        void
        write_value(params& out, std::string const& key, U const& value)
        {
            if constexpr (::httplib::dto::detail::described_enum_v<U>)
            {
                if constexpr (enum_numeric_v<U>)
                {
                    using underlying = std::underlying_type_t<U>;
                    if constexpr (std::is_same_v<underlying, bool>)
                    {
                        out.add(key, std::string(static_cast<bool>(value) ? "1" : "0"));
                    }
                    else
                    {
                        out.add(key, std::to_string(static_cast<underlying>(value)));
                    }
                }
                else if (auto name = enum_name_of<U>(value); !name.empty())
                {
                    out.add(key, name);
                }
                else
                {
                    using underlying = std::underlying_type_t<U>;
                    out.add(key, std::to_string(static_cast<underlying>(value)));
                }
            }
            else
            {
                out.add(key, value);
            }
        }

        /// 把一个同名多值列表写进参数：每个元素一条；空列表不写 key。
        template <typename U>
        void
        write_list(params& out, std::string const& key, std::vector<U> const& values)
        {
            for (auto const& item : values)
            {
                write_value(out, key, item);
            }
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
                write_list(out, key, value);
            }
            else if constexpr (::httplib::dto::detail::is_optional_v<U>)
            {
                using V = typename U::value_type;
                if constexpr (dto_scalar<V>)
                {
                    if (value)
                    {
                        write_value(out, key, *value);
                    }
                }
                else if constexpr (is_list_v<V>)
                {
                    using E = typename V::value_type;
                    if constexpr (dto_scalar<E>)
                    {
                        if (value)
                        {
                            write_list(out, key, *value);
                        }
                    }
                    else
                    {
                        require_member_value<V>();
                    }
                }
                else
                {
                    require_member_value<V>(); // optional 里只允许标量或 vector<标量>
                }
            }
            else if constexpr (dto_scalar<U>)
            {
                write_value(out, key, value);
            }
        }

    } // namespace detail

    /**
     * \brief 把查询参数读成 DTO；值无法转换时返回错误码，不抛异常。
     * \details 键名取 \ref HTTPLIB_DTO_ALIAS 别名，没有别名时用成员名；多出来的 key 忽略。
     *          `optional` 与 `optional<vector>` 缺 key 得到 `nullopt`；其余成员是必填的，
     *          缺 key 返回 `error::not_found`。
     *          T 必须先用 \ref HTTPLIB_DTO 描述并登记（漏写是编译期 `static_assert`，
     *          这条 ODR 保护防止别名只在部分翻译单元可见）。
     * \return 成功时返回填好的 T；失败时为 `error::not_found`（缺必填 key）或
     *         `error::invalid_value`（值无法转换）。
     */
    template <typename T>
    boost::system::result<T>
    try_from(params const& in)
    {
        static_assert(::httplib::dto::detail::has_described_members_v<T>,
                      "httplib: query::from<T>() requires BOOST_DESCRIBE_STRUCT/CLASS with public data members");
        HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
        static_assert(detail::require_unique_names_v<T>,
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
                std::string const key(detail::member_name<M>());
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
     * \throws boost::system::system_error 缺必填 key（`error::not_found`）或值无法转换为成员类型
     *         （`error::invalid_value`）。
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
     * \details 键名同样取别名 / 成员名；`optional` 为空、`vector` 为空（含
     *          `optional<vector>` 内的空列表）时**不写键**，`bool` 写成 `true` / `false`，
     *          整数与浮点交给 `std::to_string`，枚举写枚举名（未匹配的值退回底层整数文本）。
     *          不做百分号编码——编码发生在 \ref params::encoded。
     * \note T 的成员形状限制与 \ref try_from 相同；同样要求已用 \ref HTTPLIB_DTO 登记。
     */
    template <typename T>
    params
    to(T const& obj)
    {
        static_assert(::httplib::dto::detail::has_described_members_v<T>,
                      "httplib: query::to(obj) requires BOOST_DESCRIBE_STRUCT/CLASS with public data members");
        HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
        static_assert(detail::require_unique_names_v<T>,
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
                std::string const key(detail::member_name<M>());
                detail::write_member(out, key, obj.*M::pointer);
            });
        return out;
    }

} // namespace httplib::query
