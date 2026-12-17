#pragma once
/// \file
/// \brief 枚举描述 / 枚举值文本别名宏与 DTO 适配器共用的枚举辅助。
///
/// `HTTPLIB_ENUM(TYPE, ENUMERATORS)` 等价于 `BOOST_DESCRIBE_ENUM(TYPE, ENUMERATORS)`，
/// 和 `HTTPLIB_DTO` 一样写在枚举所在命名空间（类内嵌套枚举在类定义里用
/// `HTTPLIB_NESTED_ENUM`）。数据库整行映射、query DTO 适配器与 JSON 适配器都只接受用
/// `HTTPLIB_ENUM` 描述过的枚举：枚举值按枚举名文本读写（与 Boost.JSON 的原生规则一致）。
///
/// `HTTPLIB_ENUM_ALIAS(TYPE, ENUMERATOR, NAME[, SCOPE])` 给某个枚举值绑定一个可选的
/// 文本别名（数据库存 `"active"` 而 C++ 枚举名是 `Active` 这类场景）：写出固定用别名，
/// 读取同时接受别名与原枚举名（别名优先）。省略作用域时三个适配器共用，写
/// `httplib::dto::db` / `httplib::dto::json` / `httplib::dto::query` 只覆盖该场景；
/// 取名顺序与 `HTTPLIB_DTO_ALIAS` 相同：该作用域别名 > 通用别名 > 枚举名。

#include "httplib/dto/scope.hpp"

#include <boost/describe/enum.hpp>
#include <boost/describe/enum_from_string.hpp>
#include <boost/describe/enum_to_string.hpp>
#include <boost/describe/enumerators.hpp>
#include <boost/mp11/algorithm.hpp>
#include <string_view>
#include <type_traits>

/**
 * \brief 描述一个枚举类型（三个 DTO 适配器共用）。
 * \param TYPE       枚举类型；宏要写在类型所在命名空间。
 * \param ...        枚举值列表，照抄 `BOOST_DESCRIBE_ENUM` 的写法，
 *                   如 `HTTPLIB_ENUM(color, red, green, blue)`。
 * \note 等价于 `BOOST_DESCRIBE_ENUM(TYPE, ENUMERATORS)`。
 */
#define HTTPLIB_ENUM(TYPE, ...) BOOST_DESCRIBE_ENUM(TYPE, __VA_ARGS__)

/**
 * \brief 描述类内嵌套枚举，等价于 `BOOST_DESCRIBE_NESTED_ENUM`（用于类定义内部）。
 */
#define HTTPLIB_NESTED_ENUM(TYPE, ...) BOOST_DESCRIBE_NESTED_ENUM(TYPE, __VA_ARGS__)

/**
 * \brief 给枚举值绑定文本别名（显式写出 / 读入时使用的名字）。
 * \param TYPE       枚举类型；宏要写在枚举所在命名空间（嵌套枚举写在类外）。
 * \param ENUMERATOR 枚举值名，如 `HTTPLIB_ENUM_ALIAS(color, red, "R")`。
 * \param NAME       文本别名，必须是字符串字面量。
 * \param SCOPE      可选作用域：`httplib::dto::db` / `httplib::dto::json` /
 *                   `httplib::dto::query`；省略时为通用别名，三个场景共用。
 * \note 写出固定使用别名（未匹配的枚举值仍回退底层整数文本）；读入同时接受别名和原
 *       枚举名。别名（按作用域）不能与同枚举其它枚举值的名字或别名冲突。
 * \note 枚举必须先用 `HTTPLIB_ENUM` / `HTTPLIB_NESTED_ENUM` 描述，且别名声明要对所有
 *       使用该枚举的翻译单元可见（写在头文件里）；写错命名空间会由宏里的 `static_assert`
 *       拦下，不会静默失效。
 */
#define HTTPLIB_ENUM_ALIAS(TYPE, ENUMERATOR, NAME, ...)                                               \
    static_assert(::std::is_enum_v<TYPE>, "httplib: HTTPLIB_ENUM_ALIAS requires an enum type");       \
    static_assert(::httplib::dto::detail::described_enum_v<TYPE>,                                     \
                  "httplib: call HTTPLIB_ENUM(" #TYPE ", ...) in the namespace of " #TYPE           \
                  " before HTTPLIB_ENUM_ALIAS");                                                      \
    static_assert(::httplib::dto::detail::enum_value_is_described_v<TYPE, TYPE::ENUMERATOR>,          \
                  "httplib: HTTPLIB_ENUM_ALIAS enumerator is not listed in HTTPLIB_ENUM");           \
    constexpr ::std::string_view                                                                      \
    httplib_enum_alias(::httplib::dto::detail::enum_alias_tag<TYPE, TYPE::ENUMERATOR, ##__VA_ARGS__>) \
        noexcept                                                                                      \
    {                                                                                                 \
        return NAME;                                                                                  \
    }                                                                                                 \
    static_assert(                                                                                    \
        ::httplib::dto::detail::enum_alias_visible<TYPE, TYPE::ENUMERATOR, ##__VA_ARGS__>(NAME),      \
        "httplib: HTTPLIB_ENUM_ALIAS must be written in the namespace that declares " #TYPE           \
        " (right below the enum definition), otherwise the alias is invisible to ADL and the "       \
        "enumerator name is used silently");

namespace httplib::dto
{
    namespace detail
    {
        /// 是否是已用 `HTTPLIB_ENUM` / `BOOST_DESCRIBE_ENUM` 描述的枚举类型。
        template <typename T>
        inline constexpr bool described_enum_v
            = std::is_enum_v<std::remove_cvref_t<T>>
              && ::boost::describe::has_describe_enumerators<std::remove_cvref_t<T>>::value;

        /**
         * \brief 枚举值别名的 ADL 标签：以枚举类型作为类型实参，ADL 才能看到用户命名空间
         *        里的 `httplib_enum_alias` 重载；枚举值与作用域是非类型实参。
         */
        template <typename E, E Value, alias_scope Scope = alias_scope::all>
        struct enum_alias_tag
        {
        };

        /// 兜底：没有别名时返回空。由 \ref HTTPLIB_ENUM_ALIAS 生成的重载覆盖它。
        template <typename E, E Value, alias_scope Scope>
        constexpr std::string_view
        httplib_enum_alias(enum_alias_tag<E, Value, Scope>) noexcept
        {
            return {};
        }

        /**
         * \brief 某个枚举值的别名；没有绑定时为空。
         * \details 指定作用域时先找该作用域的别名，没有再回退通用别名（`all`）。
         */
        template <typename E, E Value, alias_scope Scope = alias_scope::all>
        constexpr std::string_view
        enum_alias_of() noexcept
        {
            constexpr std::string_view scoped = httplib_enum_alias(enum_alias_tag<E, Value, Scope> {});
            if constexpr (Scope == alias_scope::all)
            {
                return scoped;
            }
            else
            {
                return scoped.empty() ? enum_alias_of<E, Value>() : scoped;
            }
        }

        /// 自检：别名必须能经 ADL 找到（由 \ref HTTPLIB_ENUM_ALIAS 的 `static_assert` 使用）。
        template <typename E, E Value, alias_scope Scope = alias_scope::all>
        constexpr bool
        enum_alias_visible(std::string_view name) noexcept
        {
            return enum_alias_of<E, Value, Scope>() == name;
        }

        /// 该枚举值是否在 `HTTPLIB_ENUM` 的描述列表里。
        template <typename E, E Value>
        constexpr bool
        enum_value_is_described() noexcept
        {
            if constexpr (!described_enum_v<E>)
            {
                return false;
            }
            else
            {
                bool found = false;
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&found](auto D)
                    {
                        if (D.value == Value)
                        {
                            found = true;
                        }
                    });
                return found;
            }
        }

        template <typename E, E Value>
        inline constexpr bool enum_value_is_described_v = enum_value_is_described<E, Value>();

        /// 同一作用域下两个枚举值（不同枚举值）的可用文本名是否冲突。
        /// 可用文本名 = 原枚举名 + 该作用域的别名（别名与原枚举名同时可读）。
        template <typename E, alias_scope Scope>
        constexpr bool
        enum_names_unique() noexcept
        {
            if constexpr (!described_enum_v<E>)
            {
                return true;
            }
            else
            {
                bool ok = true;
                auto collide = [](std::string_view a, std::string_view b)
                { return !a.empty() && !b.empty() && a == b; };
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&ok, &collide](auto A)
                    {
                        using DA = decltype(A);
                        constexpr std::string_view a_name = DA::name;
                        constexpr std::string_view a_alias = enum_alias_of<E, DA::value, Scope>();
                        ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                            [&ok, &collide, a_name, a_alias](auto B)
                            {
                                using DB = decltype(B);
                                if (!ok || DA::value == DB::value)
                                {
                                    return;
                                }
                                constexpr std::string_view b_name = DB::name;
                                constexpr std::string_view b_alias = enum_alias_of<E, DB::value, Scope>();
                                if (collide(a_name, b_name) || collide(a_name, b_alias)
                                    || collide(a_alias, b_name) || collide(a_alias, b_alias))
                                {
                                    ok = false;
                                }
                            });
                    });
                return ok;
            }
        }

        template <typename E, alias_scope Scope = alias_scope::all>
        inline constexpr bool enum_names_unique_v = enum_names_unique<E, Scope>();

        /// 诊断文案：别名与同枚举其它枚举值的名字或别名冲突。
        template <typename E>
        struct enum_alias_conflicts_with_another_enumerator;

        template <typename E, alias_scope Scope = alias_scope::all>
        constexpr bool
        require_unique_enum_names() noexcept
        {
            if constexpr (enum_names_unique_v<E, Scope>)
            {
                return true;
            }
            else
            {
                return sizeof(enum_alias_conflicts_with_another_enumerator<E>) != 0;
            }
        }

        /// 枚举值 → 文本名（别名优先，没有别名用描述里的枚举名）；未匹配的枚举值返回空。
        template <typename E, alias_scope Scope = alias_scope::all>
        constexpr std::string_view
        enum_name_of(E v) noexcept
        {
            static_assert(described_enum_v<E>,
                          "httplib: enum type must be described with HTTPLIB_ENUM / BOOST_DESCRIBE_ENUM");
            static_assert(require_unique_enum_names<E, Scope>(),
                          "httplib: HTTPLIB_ENUM_ALIAS alias collides with another enumerator name/alias of the "
                          "same enum in this scope");
            std::string_view result {};
            if constexpr (described_enum_v<E>)
            {
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&result, v](auto D)
                    {
                        using Dt = decltype(D);
                        if (v == Dt::value)
                        {
                            constexpr std::string_view alias = enum_alias_of<E, Dt::value, Scope>();
                            result = alias.empty() ? std::string_view(Dt::name) : alias;
                        }
                    });
            }
            return result;
        }

        /// 文本名 → 枚举值：接受该作用域别名与原枚举名（别名优先，冲突已由上面的检查禁止）。
        template <typename E, alias_scope Scope = alias_scope::all>
        bool
        enum_from_text(std::string_view text, E& out) noexcept
        {
            static_assert(described_enum_v<E>,
                          "httplib: enum type must be described with HTTPLIB_ENUM / BOOST_DESCRIBE_ENUM");
            static_assert(require_unique_enum_names<E, Scope>(),
                          "httplib: HTTPLIB_ENUM_ALIAS alias collides with another enumerator name/alias of the "
                          "same enum in this scope");
            bool found = false;
            if constexpr (described_enum_v<E>)
            {
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&found, &out, text](auto D)
                    {
                        using Dt = decltype(D);
                        constexpr std::string_view alias = enum_alias_of<E, Dt::value, Scope>();
                        if (!found && (text == Dt::name || (!alias.empty() && text == alias)))
                        {
                            out = Dt::value;
                            found = true;
                        }
                    });
            }
            return found;
        }

        /// 该枚举在给定作用域下是否有任何别名（JSON 适配器用于判断是否需要改写）。
        template <typename E, alias_scope Scope = alias_scope::all>
        constexpr bool
        enum_has_alias() noexcept
        {
            if constexpr (!described_enum_v<E>)
            {
                return false;
            }
            else
            {
                bool any = false;
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&any](auto D)
                    {
                        using Dt = decltype(D);
                        if (!enum_alias_of<E, Dt::value, Scope>().empty())
                        {
                            any = true;
                        }
                    });
                return any;
            }
        }

        template <typename E, alias_scope Scope = alias_scope::all>
        inline constexpr bool enum_has_alias_v = enum_has_alias<E, Scope>();

        /**
         * \brief 写出方向：把 Boost.JSON 写出的原枚举名换成该作用域的别名；
         *        没有别名（或不是枚举名）返回空。
         */
        template <typename E, alias_scope Scope = alias_scope::all>
        std::string_view
        enum_alias_from_canonical(std::string_view canonical) noexcept
        {
            static_assert(described_enum_v<E>,
                          "httplib: enum type must be described with HTTPLIB_ENUM / BOOST_DESCRIBE_ENUM");
            static_assert(require_unique_enum_names<E, Scope>(),
                          "httplib: HTTPLIB_ENUM_ALIAS alias collides with another enumerator name/alias of the "
                          "same enum in this scope");
            std::string_view result {};
            if constexpr (described_enum_v<E>)
            {
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&result, canonical](auto D)
                    {
                        using Dt = decltype(D);
                        constexpr std::string_view alias = enum_alias_of<E, Dt::value, Scope>();
                        if (std::string_view(Dt::name) == canonical && !alias.empty() && alias != canonical)
                        {
                            result = alias;
                        }
                    });
            }
            return result;
        }

        /**
         * \brief 读入方向：把输入里的别名还原成 Boost.JSON 认识的原枚举名；
         *        输入不是别名（包括已经是原枚举名）返回空，保持原样。
         */
        template <typename E, alias_scope Scope = alias_scope::all>
        std::string_view
        enum_canonical_from_alias(std::string_view text) noexcept
        {
            static_assert(described_enum_v<E>,
                          "httplib: enum type must be described with HTTPLIB_ENUM / BOOST_DESCRIBE_ENUM");
            static_assert(require_unique_enum_names<E, Scope>(),
                          "httplib: HTTPLIB_ENUM_ALIAS alias collides with another enumerator name/alias of the "
                          "same enum in this scope");
            std::string_view result {};
            if constexpr (described_enum_v<E>)
            {
                ::boost::mp11::mp_for_each<::boost::describe::describe_enumerators<E>>(
                    [&result, text](auto D)
                    {
                        using Dt = decltype(D);
                        constexpr std::string_view alias = enum_alias_of<E, Dt::value, Scope>();
                        if (!alias.empty() && alias == text && alias != std::string_view(Dt::name))
                        {
                            result = Dt::name;
                        }
                    });
            }
            return result;
        }

        /// 枚举值 → 枚举名（描述里的原名，不含别名）；未匹配的枚举值返回 `nullptr`。
        template <typename E>
        char const*
        enum_to_name(E v) noexcept
        {
            return ::boost::describe::enum_to_string(v, nullptr);
        }

        /// 原枚举名 → 枚举值；名字未知返回 `false`（不含别名）。
        template <typename E>
        bool
        enum_from_name(std::string_view name, E& out) noexcept
        {
            return ::boost::describe::enum_from_string(name, out);
        }
    } // namespace detail
} // namespace httplib::dto
