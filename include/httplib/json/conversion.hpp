#pragma once
/// \brief JSON 适配器：按 \ref HTTPLIB_DTO_ALIAS 别名与 \ref HTTPLIB_DTO_COLUMN 参与标志
///        在 DTO 与 `boost::json::value` 之间转换。
///
/// `value_from(obj)` 直接按成员组装 JSON：跳过声明了 `httplib::json::skip_write` 的成员，
/// 并直接把带别名成员的键写成别名（递归到嵌套类型，被跳过的成员不会先被序列化再丢弃）；
/// `value_to<T>(jv)` 先还原别名、忽略声明了 `httplib::json::skip_read` 的字段并补上默认值，
/// 再交给 `boost::json::value_to`。
/// 这里只看 `httplib::dto::json` 作用域的别名（该成员没绑就回退通用别名，再没有就用成员名），
/// 别名在 `httplib/dto/alias.hpp`，参与标志的声明机制在 `httplib/dto/column.hpp`，
/// JSON 侧标志与跳过判定在 `httplib/json/column.hpp`，与数据库整行映射共用同一套元数据。
///
/// 类型树里在某个方向上没有别名也没有参与标志时，该方向的适配器直接透传，不做复制也不遍历。

#include "httplib/dto/enum.hpp"
#include "httplib/json/column.hpp"
#include "httplib/util/throw.hpp"

#include <boost/describe/class.hpp>
#include <boost/describe/members.hpp>
#include <boost/json/conversion.hpp>
#include <boost/json/value.hpp>
#include <boost/json/value_from.hpp>
#include <boost/json/value_to.hpp>
#include <boost/mp11/algorithm.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace httplib::json
{
    namespace detail
    {
        // ---- json 作用域辅助（本头唯一读取 `httplib::dto::alias_scope::json` 的位置） ----

        /// 成员在 JSON 侧的别名（`dto::json` 别名 > 通用别名；都没有时为空）。
        template <auto Member>
        constexpr std::string_view
        member_alias() noexcept
        {
            return ::httplib::dto::detail::alias_of<Member, ::httplib::dto::alias_scope::json>();
        }

        /// 同层成员的 JSON 键名是否两两不冲突（诊断详见 `httplib::dto::detail::require_unique_names_v`）。
        template <typename T>
        inline constexpr bool require_unique_names_v
            = ::httplib::dto::detail::require_unique_names_v<T, ::httplib::dto::alias_scope::json>;

        /// 枚举在 JSON 作用域下是否按底层整数读写（数字模式）。
        template <typename E>
        inline constexpr bool enum_numeric_v
            = ::httplib::dto::detail::enum_numeric_v<E, ::httplib::dto::alias_scope::json>;

        /// 枚举在 JSON 作用域下是否有文本别名。
        template <typename E>
        inline constexpr bool enum_has_alias_v
            = ::httplib::dto::detail::enum_has_alias_v<E, ::httplib::dto::alias_scope::json>;

        /// 枚举在 JSON 作用域下是否同时声明了数字模式与文本别名（编译期检查用）。
        template <typename E>
        inline constexpr bool enum_numeric_conflict_v
            = ::httplib::dto::detail::enum_numeric_conflict_v<E, ::httplib::dto::alias_scope::json>;

        /// 数字 → 枚举值（有符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_int64(int64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_int64<E, ::httplib::dto::alias_scope::json>(raw, out);
        }

        /// 数字 → 枚举值（无符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_uint64(uint64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_uint64<E, ::httplib::dto::alias_scope::json>(raw, out);
        }

        /// 原枚举名 → JSON 作用域下的别名；没有别名（或不是枚举名）返回空。
        template <typename E>
        std::string_view
        enum_alias_from_canonical(std::string_view canonical) noexcept
        {
            return ::httplib::dto::detail::enum_alias_from_canonical<E, ::httplib::dto::alias_scope::json>(canonical);
        }

        /// JSON 作用域下的别名 → 原枚举名；不是别名时返回空。
        template <typename E>
        std::string_view
        enum_canonical_from_alias(std::string_view text) noexcept
        {
            return ::httplib::dto::detail::enum_canonical_from_alias<E, ::httplib::dto::alias_scope::json>(text);
        }

        /// optional-like 的值类型（与 Boost.JSON 的 is_optional_like 同一判据：`.value()` / `.reset()`）。
        template <typename U>
        using optional_value_t = std::decay_t<decltype(std::declval<U&>().value())>;

        /// 序列容器 / 原始数组 / map 的元素类型：走迭代器，兼容不暴露 value_type 的自定义容器。
        template <typename U>
        using range_value_t
            = std::remove_cvref_t<typename std::iterator_traits<decltype(std::begin(std::declval<U&>()))>::value_type>;

        /// map-like 的 value 类型（元素是 pair<K, M>）。
        template <typename U>
        using mapped_value_t = std::tuple_element_t<1, range_value_t<U>>;

        /**
         * \brief 成员值在 Boost.JSON 转换模型里的形状。
         * \details 顺序与 Boost.JSON 的转换分派一致（string → variant → optional → map →
         *          sequence → tuple → 已描述枚举 / 已描述类）。别名的递归改写、可映射性判断、
         *          别名存在性判断三处共用这一份分类，新增一种容器类型只需要改这里。
         */
        enum class shape
        {
            scalar,      ///< 原子值、自定义 tag_invoke：别名不再下探
            variant,     ///< std::variant / boost::variant2::variant：可映射但别名不下探
            optional,    ///< optional-like（std::optional / boost::optional 等）
            map,         ///< 字符串键 map
            sequence,    ///< 序列容器 / 原始数组
            tuple,       ///< pair / tuple
            enumeration, ///< HTTPLIB_ENUM 描述过的枚举（枚举值文本别名的载体）
            described    ///< BOOST_DESCRIBE 过的类型（别名的载体）
        };

        template <typename U>
        constexpr shape
        shape_of() noexcept
        {
            using V = std::remove_cvref_t<U>;
            if constexpr (boost::json::is_string_like<V>::value)
            {
                return shape::scalar;
            }
            else if constexpr (boost::json::is_variant_like<V>::value)
            {
                return shape::variant;
            }
            else if constexpr (boost::json::is_optional_like<V>::value)
            {
                return shape::optional;
            }
            else if constexpr (boost::json::is_map_like<V>::value)
            {
                return shape::map;
            }
            else if constexpr (boost::json::is_sequence_like<V>::value)
            {
                return shape::sequence;
            }
            else if constexpr (boost::json::is_tuple_like<V>::value)
            {
                return shape::tuple;
            }
            else if constexpr (::httplib::dto::detail::described_enum_v<V>
                               && boost::json::is_described_enum<V>::value)
            {
                return shape::enumeration;
            }
            else if constexpr (boost::json::is_described_class<V>::value)
            {
                return shape::described;
            }
            else
            {
                return shape::scalar;
            }
        }

        template <typename U>
        inline constexpr shape shape_of_v = shape_of<U>();

        template <bool ToAlias, typename MT>
        void rename_member(boost::json::value& jv);

        /// 数字模式枚举的非法读入值：换成不可能成为枚举名的字符串，让 Boost.JSON 报 unknown_name。
        /// 不能置 null，否则 `std::optional<enum>` 会把它当成空值吞掉。
        inline void
        mark_invalid_enum_input(boost::json::value& jv)
        {
            static constexpr char bad[] = "\001httplib-invalid-enum\001";
            jv.emplace_string().assign(bad, sizeof(bad) - 1);
        }

        /**
         * \brief 把 described 类型 T 当前层与内层成员的键在「成员名 ↔ 别名」之间改写。
         * \details `ToAlias == true` 时成员名 → 别名（value_from），否则别名 → 成员名
         *          （value_to）；两个方向共用同一套递归，避免各自维护一份易漂移的实现。
         */
        template <bool ToAlias, typename T>
        void rename_object(boost::json::value& jv)
        {
            HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
            static_assert(require_unique_names_v<T>,
                          "httplib: HTTPLIB_DTO_ALIAS alias collides with another member name/alias of the same type");
            if (!jv.is_object())
            {
                return;
            }
            auto& o = jv.as_object();
            // 读侧跳过成员时，Boost.JSON 的 value_to 仍要求非 optional 字段存在；
            // 需要时序列化一份 T{} 作为被跳过成员的默认值来源。
            boost::json::value defaults;
            bool defaults_ready = false;
            boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::dto::detail::member_mods>>(
                [&o, &defaults, &defaults_ready](auto Md)
                {
                    using M = decltype(Md);
                    using MT = std::remove_cvref_t<decltype(std::declval<T&>().*M::pointer)>;
                    constexpr std::string_view alias = member_alias<M::pointer>();
                    if constexpr (ToAlias)
                    {
                        if constexpr (::httplib::json::detail::dto_json_skips_write<M::pointer>())
                        {
                            o.erase(M::name);
                            return;
                        }
                        auto it = o.find(M::name);
                        if (it == o.end())
                        {
                            return;
                        }
                        rename_member<true, MT>(it->value());
                        if constexpr (!alias.empty())
                        {
                            boost::json::value v = std::move(it->value());
                            o.erase(it);
                            o[alias] = std::move(v);
                        }
                    }
                    else
                    {
                        if constexpr (::httplib::json::detail::dto_json_skips_read<M::pointer>())
                        {
                            // 忽略输入中的该字段（别名与成员名都删除），补上默认值让 Boost.JSON 通过。
                            if constexpr (!alias.empty())
                            {
                                o.erase(alias);
                            }
                            o.erase(M::name);
                            if (!defaults_ready)
                            {
                                boost::json::value def = boost::json::value_from(T {});
                                if (def.is_object())
                                {
                                    defaults = std::move(def);
                                }
                                defaults_ready = true;
                            }
                            if (defaults.is_object())
                            {
                                auto const& dobj = defaults.as_object();
                                if (auto dit = dobj.find(M::name); dit != dobj.end())
                                {
                                    o[M::name] = dit->value();
                                }
                            }
                            return;
                        }
                        if constexpr (!alias.empty())
                        {
                            // 别名优先：输入里同时有别名与成员名时，用别名的值。
                            if (auto it = o.find(alias); it != o.end())
                            {
                                boost::json::value v = std::move(it->value());
                                o.erase(it);
                                o[M::name] = std::move(v);
                            }
                        }
                        if (auto it = o.find(M::name); it != o.end())
                        {
                            rename_member<false, MT>(it->value());
                        }
                    }
                });
        }

        /// tuple-like（pair / tuple）逐元素递归；元素个数与 JSON 数组长度不一致时不动。
        template <bool ToAlias, typename U, std::size_t... I>
        void rename_tuple(boost::json::value& jv, std::index_sequence<I...>)
        {
            if (!jv.is_array() || jv.as_array().size() != sizeof...(I))
            {
                return;
            }
            (rename_member<ToAlias, std::tuple_element_t<I, U>>(jv.as_array()[I]), ...);
        }

        /**
         * \brief 按成员类型把别名递归应用到成员值上（或反向还原）。
         * \details 形状判定见 \ref shape；variant-like 单独归入 variant，自定义 `tag_invoke`
         *          归入 scalar，两者都不会被别名下探（见模块文档）。
         */
        template <bool ToAlias, typename MT>
        void rename_member(boost::json::value& jv)
        {
            using U = std::remove_cvref_t<MT>;
            if constexpr (::httplib::dto::detail::unregistered_enum_v<U>)
            {
                HTTPLIB_ENUM_DETAIL_REQUIRE_DESCRIBED(U);
            }
            else if constexpr (shape_of_v<U> == shape::optional)
            {
                if (!jv.is_null())
                {
                    rename_member<ToAlias, optional_value_t<U>>(jv);
                }
            }
            else if constexpr (shape_of_v<U> == shape::map)
            {
                // map 的键是数据本身，不改写；只递归 value。
                if (jv.is_object())
                {
                    for (auto& kv : jv.as_object())
                    {
                        rename_member<ToAlias, mapped_value_t<U>>(kv.value());
                    }
                }
            }
            else if constexpr (shape_of_v<U> == shape::sequence)
            {
                if (jv.is_array())
                {
                    for (auto& e : jv.as_array())
                    {
                        rename_member<ToAlias, range_value_t<U>>(e);
                    }
                }
            }
            else if constexpr (shape_of_v<U> == shape::tuple)
            {
                rename_tuple<ToAlias, U>(jv, std::make_index_sequence<std::tuple_size<U>::value> {});
            }
            else if constexpr (shape_of_v<U> == shape::variant)
            {
                // JSON 不携带分支类型，无法判断当前 JSON 对应哪个备选类型；按 Boost.JSON 原行为透传。
            }
            else if constexpr (shape_of_v<U> == shape::enumeration)
            {
                if constexpr (enum_numeric_v<U>)
                {
                    static_assert(!enum_numeric_conflict_v<U>,
                                  "httplib: HTTPLIB_ENUM_NUMERIC conflicts with HTTPLIB_ENUM_ALIAS in the same scope");
                    if constexpr (ToAlias)
                    {
                        // Boost.JSON 把已知枚举值写成原枚举名；数字模式改写成底层整数。
                        if (jv.is_string())
                        {
                            auto const& str = jv.as_string();
                            std::string_view text(str.data(), str.size());
                            U val {};
                            if (::httplib::dto::detail::enum_from_name<U>(text, val))
                            {
                                using underlying = std::underlying_type_t<U>;
                                if constexpr (::httplib::dto::detail::enum_underlying_unsigned_v<U>)
                                {
                                    jv = static_cast<uint64_t>(static_cast<underlying>(val));
                                }
                                else
                                {
                                    jv = static_cast<int64_t>(static_cast<underlying>(val));
                                }
                            }
                        }
                    }
                    else
                    {
                        // 读入只接受已描述枚举值对应的整数：还原成原枚举名交给 Boost.JSON；
                        // 其余输入（字符串、小数、未知数字等）置 null，由 Boost.JSON 报错拒绝。
                        U val {};
                        bool ok = false;
                        if constexpr (::httplib::dto::detail::enum_underlying_unsigned_v<U>)
                        {
                            if (jv.is_int64())
                            {
                                auto raw = jv.as_int64();
                                if (raw >= 0)
                                {
                                    ok = enum_from_uint64<U>(static_cast<uint64_t>(raw), val);
                                }
                            }
                            else if (jv.is_uint64())
                            {
                                ok = enum_from_uint64<U>(jv.as_uint64(), val);
                            }
                        }
                        else
                        {
                            if (jv.is_int64())
                            {
                                ok = enum_from_int64<U>(jv.as_int64(), val);
                            }
                            else if (jv.is_uint64())
                            {
                                auto raw = jv.as_uint64();
                                if (raw <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                                {
                                    ok = enum_from_int64<U>(static_cast<int64_t>(raw), val);
                                }
                            }
                        }
                        if (ok)
                        {
                            if (auto name = ::httplib::dto::detail::enum_to_name<U>(val); name != nullptr)
                            {
                                jv.emplace_string().assign(name);
                            }
                            else
                            {
                                mark_invalid_enum_input(jv);
                            }
                        }
                        else
                        {
                            mark_invalid_enum_input(jv);
                        }
                    }
                }
                else
                {
                    // 文本模式：Boost.JSON 写出原枚举名、读入只认原枚举名，这里在别名与原枚举名之间改写。
                    if (jv.is_string())
                    {
                        auto const& str = jv.as_string();
                        std::string_view text(str.data(), str.size());
                        if constexpr (ToAlias)
                        {
                            if (auto alias = enum_alias_from_canonical<U>(text); !alias.empty())
                            {
                                jv.as_string().assign(alias.data(), alias.size());
                            }
                        }
                        else
                        {
                            if (auto canonical = enum_canonical_from_alias<U>(text); !canonical.empty())
                            {
                                jv.as_string().assign(canonical.data(), canonical.size());
                            }
                        }
                    }
                }
            }
            else if constexpr (shape_of_v<U> == shape::described)
            {
                rename_object<ToAlias, U>(jv);
            }
        }

        /// tuple-like 的元素里是否有可映射的类型（逐元素递归；空 tuple 视为不可映射）。
        template <typename T>
        constexpr bool mappable_deep() noexcept;

        template <typename U, std::size_t... I>
        constexpr bool mappable_tuple(std::index_sequence<I...>) noexcept
        {
            return sizeof...(I) > 0 && (mappable_deep<std::tuple_element_t<I, U>>() || ...);
        }

        /// 递归判定 T 是否可映射：described 类型或已描述枚举本身，或包裹它们的 optional / 容器 / map / tuple。
        template <typename T>
        constexpr bool mappable_deep() noexcept
        {
            using U = std::remove_cvref_t<T>;
            if constexpr (::httplib::dto::detail::unregistered_enum_v<U>)
            {
                HTTPLIB_ENUM_DETAIL_REQUIRE_DESCRIBED(U);
                return false;
            }
            else if constexpr (shape_of_v<U> == shape::described || shape_of_v<U> == shape::enumeration
                               || shape_of_v<U> == shape::variant)
            {
                // variant 的备选类型无法通用枚举（也没有别名改写），按 Boost.JSON 原行为放行。
                return true;
            }
            else if constexpr (shape_of_v<U> == shape::optional)
            {
                return mappable_deep<optional_value_t<U>>();
            }
            else if constexpr (shape_of_v<U> == shape::map)
            {
                return mappable_deep<mapped_value_t<U>>();
            }
            else if constexpr (shape_of_v<U> == shape::sequence)
            {
                return mappable_deep<range_value_t<U>>();
            }
            else if constexpr (shape_of_v<U> == shape::tuple)
            {
                return mappable_tuple<U>(std::make_index_sequence<std::tuple_size<U>::value> {});
            }
            else
            {
                return false;
            }
        }

        template <typename T>
        inline constexpr bool is_mappable_v = mappable_deep<T>();

        template <bool ForWrite, typename T, typename Seen>
        constexpr bool needs_rewrite_impl() noexcept;

        /**
         * \brief T 的类型树里在给定方向上是否有需要改写的成员。
         * \details 两个方向共用这一套递归：
         *          - `ForWrite == true`（value_from）：任何 JSON 侧别名，或声明了 `skip_write` 的成员；
         *          - `ForWrite == false`（value_to）：任何 JSON 侧别名，或声明了 `skip_read` 的成员。
         *          没有需要改写的成员时直接透传给 Boost.JSON，不做遍历/复制。
         *          `Seen` 记录已进入的 described 类型，用来切断 `struct node { std::vector<node>
         *          children; }` 这类递归类型（循环里的声明在进入循环时已经检查过）。
         */
        template <bool ForWrite, typename T, typename Seen = boost::mp11::mp_list<>>
        inline constexpr bool needs_rewrite_v = needs_rewrite_impl<ForWrite, T, Seen>();

        template <bool ForWrite, typename U, typename Seen, std::size_t... I>
        constexpr bool needs_rewrite_tuple(std::index_sequence<I...>) noexcept
        {
            return sizeof...(I) > 0 && (needs_rewrite_v<ForWrite, std::tuple_element_t<I, U>, Seen> || ...);
        }

        template <bool ForWrite, typename T, typename Seen>
        constexpr bool needs_rewrite_impl() noexcept
        {
            using V = std::remove_cvref_t<T>;
            if constexpr (boost::mp11::mp_contains<Seen, V>::value)
            {
                return false;
            }
            else if constexpr (::httplib::dto::detail::unregistered_enum_v<V>)
            {
                HTTPLIB_ENUM_DETAIL_REQUIRE_DESCRIBED(V);
                return false;
            }
            else if constexpr (shape_of_v<V> == shape::described)
            {
                // 无任何改写时两个适配器会直接透传，不再经过 rename_object，因此登记检查放在这里：
                // 「映射中每个 described 类型都必须登记」不因快路径而失效。
                HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(V);
                using next = boost::mp11::mp_push_front<Seen, V>;
                bool any = false;
                boost::mp11::mp_for_each<
                    boost::describe::describe_members<V, ::httplib::dto::detail::member_mods>>(
                    [&any](auto Md)
                    {
                        using M = decltype(Md);
                        using MT = std::remove_cvref_t<decltype(std::declval<V&>().*M::pointer)>;
                        constexpr bool skipped
                            = ForWrite ? ::httplib::json::detail::dto_json_skips_write<M::pointer>()
                                       : ::httplib::json::detail::dto_json_skips_read<M::pointer>();
                        if constexpr (!member_alias<M::pointer>().empty() || skipped)
                        {
                            any = true;
                        }
                        else if constexpr (needs_rewrite_v<ForWrite, MT, next>)
                        {
                            any = true;
                        }
                    });
                return any;
            }
            else if constexpr (shape_of_v<V> == shape::optional)
            {
                return needs_rewrite_v<ForWrite, optional_value_t<V>, Seen>;
            }
            else if constexpr (shape_of_v<V> == shape::map)
            {
                return needs_rewrite_v<ForWrite, mapped_value_t<V>, Seen>;
            }
            else if constexpr (shape_of_v<V> == shape::sequence)
            {
                return needs_rewrite_v<ForWrite, range_value_t<V>, Seen>;
            }
            else if constexpr (shape_of_v<V> == shape::tuple)
            {
                return needs_rewrite_tuple<ForWrite, V, Seen>(
                    std::make_index_sequence<std::tuple_size<V>::value> {});
            }
            else if constexpr (shape_of_v<V> == shape::variant)
            {
                return false; // 不深入 variant，避免因内部别名改变 Boost.JSON 的原行为
            }
            else if constexpr (shape_of_v<V> == shape::enumeration)
            {
                return enum_has_alias_v<V> || enum_numeric_v<V>;
            }
            else
            {
                return false;
            }
        }

        // ---- 写出侧直写：按结构化成员组装 JSON，跳过的成员不参与序列化 ----

        template <typename U>
        boost::json::value write_value(U const& value);

        template <typename T>
        boost::json::value write_object(T const& obj)
        {
            HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(T);
            static_assert(require_unique_names_v<T>,
                          "httplib: HTTPLIB_DTO_ALIAS alias collides with another member name/alias of the same type");
            boost::json::object out;
            boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::dto::detail::member_mods>>(
                [&obj, &out](auto Md)
                {
                    using M = decltype(Md);
                    using MT = std::remove_cvref_t<decltype(std::declval<T const&>().*M::pointer)>;
                    if constexpr (::httplib::json::detail::dto_json_skips_write<M::pointer>())
                    {
                        return;
                    }
                    else
                    {
                        constexpr std::string_view alias = member_alias<M::pointer>();
                        std::string_view key = alias.empty() ? std::string_view(M::name) : alias;
                        out.emplace(key, write_value<MT>(obj.*M::pointer));
                    }
                });
            return out;
        }

        template <typename U>
        boost::json::value write_optional(U const& value)
        {
            if (!value)
            {
                return nullptr;
            }
            return write_value<optional_value_t<U>>(value.value());
        }

        template <typename U>
        boost::json::value write_sequence(U const& value)
        {
            boost::json::array arr;
            for (auto const& e : value)
            {
                arr.push_back(write_value<range_value_t<U>>(e));
            }
            return arr;
        }

        template <typename U>
        boost::json::value write_map(U const& value)
        {
            boost::json::object out;
            for (auto const& kv : value)
            {
                boost::json::value key = boost::json::value_from(kv.first);
                auto const& str = key.as_string();
                out.emplace(std::string_view(str.data(), str.size()), write_value<mapped_value_t<U>>(kv.second));
            }
            return out;
        }

        template <typename U, std::size_t... I>
        boost::json::value write_tuple(U const& value, std::index_sequence<I...>)
        {
            boost::json::array arr;
            (arr.push_back(write_value<std::tuple_element_t<I, U>>(std::get<I>(value))), ...);
            return arr;
        }

        template <typename U>
        boost::json::value write_value(U const& value)
        {
            using V = std::remove_cvref_t<U>;
            if constexpr (!needs_rewrite_v<true, V>)
            {
                return boost::json::value_from(value);
            }
            else if constexpr (shape_of_v<V> == shape::described)
            {
                return write_object<V>(value);
            }
            else if constexpr (shape_of_v<V> == shape::optional)
            {
                return write_optional<V>(value);
            }
            else if constexpr (shape_of_v<V> == shape::sequence)
            {
                return write_sequence<V>(value);
            }
            else if constexpr (shape_of_v<V> == shape::map)
            {
                return write_map<V>(value);
            }
            else if constexpr (shape_of_v<V> == shape::tuple)
            {
                return write_tuple<V>(value, std::make_index_sequence<std::tuple_size<V>::value> {});
            }
            else if constexpr (shape_of_v<V> == shape::enumeration)
            {
                auto jv = boost::json::value_from(value);
                rename_member<true, V>(jv);
                return jv;
            }
            else
            {
                // variant 与自定义 tag_invoke 类型透传，保持 Boost.JSON 原行为。
                return boost::json::value_from(value);
            }
        }
    } // namespace detail

    /**
     * \brief 按 \ref HTTPLIB_DTO_ALIAS 别名与 `httplib::json::column` 参与标志把 DTO 转成 JSON。
     * \details 需要改写时直接按成员组装 JSON：`httplib::json::skip_write` 成员在转换前跳过，
     *          带别名成员的键直接写成别名（递归到嵌套类型），不会先完整序列化再删键。
     *          T 可以是 described 类型或已描述枚举，也可以是包裹它们的 `std::optional`、序列容器、
     *          字符串键 map 或 pair / tuple（含任意嵌套组合）。没有别名的成员保持成员名，
     *          行为与直接 `value_from` 一致；整棵类型树都没有别名与 `skip_write` 时直接交由
     *          `boost::json::value_from` 透传。
     * \note 参与映射的每个 described 类型都必须在其头文件里用 \ref HTTPLIB_DTO 登记，
     *       否则编译期 `static_assert` 失败（防止别名只在部分翻译单元可见）。
     */
    template <typename T>
    boost::json::value
    value_from(T const& obj)
    {
        static_assert(detail::is_mappable_v<T>,
                      "json: value_from<T> requires BOOST_DESCRIBE_STRUCT/CLASS with public data members "
                      "or an enum described with HTTPLIB_ENUM / HTTPLIB_NESTED_ENUM "
                      "(optionally wrapped in optional / sequence / map / tuple)");
        if constexpr (detail::needs_rewrite_v<true, T>)
        {
            return detail::write_value<T>(obj);
        }
        else
        {
            return boost::json::value_from(obj);
        }
    }

    /**
     * \brief 与 `boost::json::try_value_to` 对齐的非抛异常版本，按 \ref HTTPLIB_DTO_ALIAS
     *        别名与 `httplib::json::column` 参与标志把 JSON 转成 DTO，返回
     *        `boost::system::result<T>`。
     * \details 先把有别名成员的键递归改回成员名，忽略 `httplib::json::skip_read` 字段并补上 `T{}`
     *          默认值，再交给 `boost::json::try_value_to`。
     *          T 可以是 described 类型或已描述枚举，也可以是包裹它们的 `std::optional`、序列容器、
     *          字符串键 map 或 pair / tuple。输入里同时出现别名与成员名时**别名优先**；
     *          两者都没有的字段按 Boost.JSON 的规则处理（非 optional 成员缺失会报错，但
     *          `skip_read` 成员不要求字段存在）。
     *          失败时不抛异常，而是把错误码存进 `result`；异常到错误码的映射与
     *          `boost::json::try_value_to` 一致（`std::bad_alloc` 仍向外传播）。
     * \note 类型树里在该方向没有别名也没有 `skip_read` 时直接转交 `boost::json::try_value_to`，
     *       不做整树深拷贝。
     * \note 与 \ref value_from 一样，参与映射的每个 described 类型都必须用 \ref HTTPLIB_DTO 登记。
     */
    template <typename T>
    boost::system::result<T>
    try_value_to(boost::json::value const& jv)
    {
        static_assert(detail::is_mappable_v<T>,
                      "json: try_value_to<T> requires BOOST_DESCRIBE_STRUCT/CLASS with public data members "
                      "or an enum described with HTTPLIB_ENUM / HTTPLIB_NESTED_ENUM "
                      "(optionally wrapped in optional / sequence / map / tuple)");
        if constexpr (!detail::needs_rewrite_v<false, T>)
        {
            return boost::json::try_value_to<T>(jv);
        }
        else
        {
            boost::json::value copy = jv;
            detail::rename_member<false, T>(copy);
            return boost::json::try_value_to<T>(copy);
        }
    }

    /**
     * \brief 与 `try_value_to(value const&)` 等价，但直接就地改写传入的 value。
     * \details 查询由调用方持有、之后不再需要时用 `try_value_to<T>(std::move(jv))`，可省掉一次
     *          整棵 JSON 树的深拷贝（别名 / `skip_read` 改写需要可写副本）。
     */
    template <typename T>
    boost::system::result<T>
    try_value_to(boost::json::value&& jv)
    {
        static_assert(detail::is_mappable_v<T>,
                      "json: try_value_to<T> requires BOOST_DESCRIBE_STRUCT/CLASS with public data members "
                      "or an enum described with HTTPLIB_ENUM / HTTPLIB_NESTED_ENUM "
                      "(optionally wrapped in optional / sequence / map / tuple)");
        if constexpr (detail::needs_rewrite_v<false, T>)
        {
            detail::rename_member<false, T>(jv);
        }
        return boost::json::try_value_to<T>(jv);
    }

    /**
     * \brief 抛异常版本：直接调用 \ref try_value_to，失败时抛
     *        `boost::system::system_error`。
     */
    template <typename T>
    T
    value_to(boost::json::value const& jv)
    {
        auto r = httplib::json::try_value_to<T>(jv);
        util::throw_if_error(r.error());
        return *std::move(r);
    }

    /**
     * \brief 与 `value_to(value const&)` 等价，但直接就地改写传入的 value。
     * \details 查询由调用方持有、之后不再需要时用 `value_to<T>(std::move(jv))`，可省掉一次
     *          整棵 JSON 树的深拷贝（别名 / `skip_read` 改写需要可写副本）。该方向无需改写时
     *          同样直接透传。抛异常版本，失败时抛 `boost::system::system_error`。
     */
    template <typename T>
    T
    value_to(boost::json::value&& jv)
    {
        auto r = httplib::json::try_value_to<T>(std::move(jv));
        util::throw_if_error(r.error());
        return *std::move(r);
    }

} // namespace httplib::json
