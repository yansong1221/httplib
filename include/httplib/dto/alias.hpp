#pragma once
/// \brief 字段别名（数据库列名 / JSON 字段名 / query key）与 DTO 成员名检查。
///
/// `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME)` 给成员绑定一个名字，三个适配器（数据库整行
/// 映射、`httplib::json`、`httplib::query`）都用它。同一成员还可以按**作用域**分别绑定：
/// `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME, SCOPE)` 只覆盖 `SCOPE`（`httplib::dto::db` /
/// `httplib::dto::json` / `httplib::dto::query`），其它作用域继续看通用别名。取名顺序固定为
///
///     该作用域的别名 > 通用别名（不写 SCOPE）> 成员名
///
/// 宏展开为 `constexpr` 的 `httplib_dto_alias(...)` 重载，靠 ADL 与成员指针绑定，
/// **写在 TYPE 所在命名空间、紧跟类型定义**（与 `HTTPLIB_DTO` 同一位置）；写错位置由
/// 宏里的 `static_assert` 拦下。类型须先登记。
///
/// \code
///     namespace app
///     {
///         struct user { int64_t id = 0; std::string name; };
///         HTTPLIB_DTO(user, (), (id, name))
///         HTTPLIB_DTO_ALIAS(user, id, "user_id")                    // 三个作用域的默认名
///         HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)  // JSON 另叫 userId
///     }
/// \endcode

#include "httplib/dto/registration.hpp"
#include "httplib/dto/scope.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <cstddef>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::dto
{
    namespace detail
    {
        /**
         * \brief 别名的 ADL 标签：`Owner` 是类型实参，成员指针与作用域是非类型实参。
         * \details 必须带 `Owner`：ADL 只从**类型**模板实参取关联命名空间，成员指针
         *          （非类型实参）带不进用户命名空间，别名就会找不到。
         *          `Owner` 固定为声明该成员的类（见 \ref alias_key），因此基类别名
         *          在派生类型上同样可见。
         */
        template <class Owner, auto Member, alias_scope Scope = alias_scope::all>
        struct alias_tag
        {
        };

        /// 成员指针的「声明类」：`&derived::id` 的类型是 `int base::*`，这里得到 `base`。
        template <class Member>
        struct member_owner;

        template <class Owner, class Member>
        struct member_owner<Member Owner::*>
        {
            using type = Owner;
        };

        /// 别名的实际键：以**声明该成员的类**为 Owner，于是基类的别名自动作用于派生类型。
        template <auto Member, alias_scope Scope = alias_scope::all>
        using alias_key = alias_tag<typename member_owner<decltype(Member)>::type, Member, Scope>;

        /// 兜底：没有别名时返回空，调用方回退成员名。由 \ref HTTPLIB_DTO_ALIAS 生成的重载覆盖它。
        template <class Owner, auto Member, alias_scope Scope>
        constexpr std::string_view
        httplib_dto_alias(alias_tag<Owner, Member, Scope>) noexcept
        {
            return {};
        }

        /**
         * \brief 成员指针 → 别名；没有绑定时为空。未限定调用，靠 ADL 找用户命名空间里的重载。
         * \details 指定了作用域时先找该作用域的别名，没有再回退通用别名（`all`）。
         */
        template <auto Member, alias_scope Scope = alias_scope::all>
        constexpr std::string_view
        alias_of() noexcept
        {
            constexpr std::string_view scoped = httplib_dto_alias(alias_key<Member, Scope> {});
            if constexpr (Scope == alias_scope::all)
            {
                return scoped;
            }
            else
            {
                return scoped.empty() ? alias_of<Member>() : scoped;
            }
        }

        /// 成员在映射里的实际名字：有别名用别名，否则用成员名。`Scope` 决定取哪个作用域。
        template <class Md, alias_scope Scope = alias_scope::all>
        constexpr std::string_view
        field_name_of() noexcept
        {
            constexpr std::string_view alias = alias_of<Md::pointer, Scope>();
            return alias.empty() ? std::string_view(Md::name) : alias;
        }

        /// DTO 映射纳入的成员范围：公有成员 + 继承来的公有成员（隐藏成员由 Describe 过滤）。
        inline constexpr unsigned member_mods = boost::describe::mod_public | boost::describe::mod_inherited;

        /// 类型是否描述了至少一个公共数据成员（含继承来的）；供各适配器的 DTO 重载约束共用。
        template <typename T, bool = boost::describe::has_describe_members<std::remove_cvref_t<T>>::value>
        inline constexpr bool has_described_members_v = false;

        template <typename T>
        inline constexpr bool has_described_members_v<T, true>
            = (boost::mp11::mp_size<boost::describe::describe_members<std::remove_cvref_t<T>, member_mods>>::value
               > 0);

        /// `std::optional<U>` 判定与内部值类型；供各适配器共用的空值 / 缺省语义使用。
        template <typename T>
        struct is_optional : std::false_type
        {
        };

        template <typename U>
        struct is_optional<std::optional<U>> : std::true_type
        {
            using value_type = U;
        };

        template <typename T>
        inline constexpr bool is_optional_v = is_optional<std::remove_cvref_t<T>>::value;

        /**
         * \brief 单个成员指针在映射里的实际名字：`Scope` 别名 > 通用别名 > 成员名。
         * \details 供按 `&T::member` 取字段名的各适配器入口共用；在成员声明类
         *          （`member_owner<decltype(Member)>::type`）的公共描述成员里查找描述符。
         *          传非公有数据成员指针或未被 `BOOST_DESCRIBE` 描述的成员时返回空，
         *          由调用方以编译期诊断报错。
         */
        template <auto Member, alias_scope Scope = alias_scope::all>
        constexpr std::string_view
        field_name_of_member() noexcept
        {
            if constexpr (!std::is_member_object_pointer_v<decltype(Member)>)
            {
                return {};
            }
            else
            {
                using owner = typename member_owner<decltype(Member)>::type;
                std::string_view found{};
                boost::mp11::mp_for_each<boost::describe::describe_members<owner, member_mods>>(
                    [&found](auto Md)
                    {
                        using md_type = std::remove_cvref_t<decltype(Md)>;
                        using pointer_type = std::remove_cv_t<decltype(md_type::pointer)>;
                        if constexpr (std::is_same_v<pointer_type, decltype(Member)>)
                        {
                            if (md_type::pointer == Member)
                            {
                                found = field_name_of<md_type, Scope>();
                            }
                        }
                    });
                return found;
            }
        }

        /// 自检：别名必须能经 ADL 找到。写错作用域时别名对 ADL 不可见，会静默回退成员名，
        /// 所以 \ref HTTPLIB_DTO_ALIAS 用它把这种情况变成编译错误。
        template <auto Member, alias_scope Scope = alias_scope::all>
        constexpr bool
        alias_visible(std::string_view name) noexcept
        {
            return alias_of<Member, Scope>() == name;
        }

        /// 同一作用域下两个成员的实际名字是否冲突；只有涉及别名时才判错
        /// （纯成员名重复维持 Describe 原行为）。
        template <class L, std::size_t I, std::size_t J, alias_scope Scope>
        constexpr bool
        pair_collides() noexcept
        {
            using M1 = boost::mp11::mp_at_c<L, I>;
            using M2 = boost::mp11::mp_at_c<L, J>;
            constexpr bool has_alias
                = !alias_of<M1::pointer, Scope>().empty() || !alias_of<M2::pointer, Scope>().empty();
            return has_alias && field_name_of<M1, Scope>() == field_name_of<M2, Scope>();
        }

        /// 「没有找到冲突」的哨兵下标。
        inline constexpr std::size_t no_collision = static_cast<std::size_t>(-1);

        /// 第 I 个成员是否与同层其它成员重名；重名时返回 I。
        template <class L, std::size_t I, alias_scope Scope, std::size_t... J>
        constexpr std::size_t
        row_collision(std::index_sequence<J...>) noexcept
        {
            std::size_t found = no_collision;
            auto probe = [&found]<std::size_t K>()
            {
                if (found == no_collision && K != I && pair_collides<L, I, K, Scope>())
                {
                    found = I;
                }
            };
            (probe.template operator()<J>(), ...);
            return found;
        }

        /// 首个重名成员的下标；没有冲突时返回 \ref no_collision。
        template <class L, alias_scope Scope, std::size_t... I>
        constexpr std::size_t
        first_collision(std::index_sequence<I...>) noexcept
        {
            std::size_t found = no_collision;
            auto probe = [&found]<std::size_t K>()
            {
                if (found == no_collision)
                {
                    found = row_collision<L, K, Scope>(std::make_index_sequence<sizeof...(I)> {});
                }
            };
            (probe.template operator()<I>(), ...);
            return found;
        }

        /// 类型 T 在给定作用域下首个重名成员的下标；下标同时用于生成带成员名的编译期诊断。
        template <typename T, alias_scope Scope = alias_scope::all>
        inline constexpr std::size_t first_collision_index_v
            = first_collision<boost::describe::describe_members<T, member_mods>, Scope>(
                std::make_index_sequence<
                    boost::mp11::mp_size<boost::describe::describe_members<T, member_mods>>::value> {});

        /// 有意**不定义**：实例化它就会把冲突成员的限定名带进编译器诊断
        /// （如 `alias_conflicts_with_another_field<&app::user::id>`），比单纯一句
        /// 「有重名」更容易定位。
        template <auto Member>
        struct alias_conflicts_with_another_field;

        /**
         * \brief 供 `static_assert` 使用：无重名时为 true，有重名时以带成员名的方式实例化失败。
         * \details 只用于 `static_assert` 的第一个实参；需要单纯的布尔查询（不触发诊断）时
         *          用 \ref names_unique_v。
         */
        template <typename T, alias_scope Scope = alias_scope::all>
        constexpr bool
        require_unique_names() noexcept
        {
            if constexpr (first_collision_index_v<T, Scope> == no_collision)
            {
                return true;
            }
            else
            {
                return sizeof(alias_conflicts_with_another_field<
                           boost::mp11::mp_at_c<boost::describe::describe_members<T, member_mods>,
                                                first_collision_index_v<T, Scope>>::pointer>) != 0;
            }
        }

        template <typename T, alias_scope Scope = alias_scope::all>
        inline constexpr bool require_unique_names_v = require_unique_names<T, Scope>();
    } // namespace detail

    /**
     * \brief 同一类型在给定作用域下是否有「别名与其它成员名/别名重名」。
     * \details 有则在编译期拒绝：数据库侧两个成员会解析到同一列，JSON 侧序列化会静默覆盖。
     *          检查按作用域分开——`Scope == all` 只看通用别名（等价于旧行为），
     *          `db` / `json` / `query` 各看自己解析出来的名字。数据库整行映射、JSON 递归改写
     *          与 query 适配器各用自己的作用域（断言用
     *          \ref httplib::dto::detail::require_unique_names_v，诊断里会带出冲突成员）。
     */
    template <typename T, alias_scope Scope = alias_scope::all>
    inline constexpr bool names_unique_v = detail::first_collision_index_v<T, Scope> == detail::no_collision;

} // namespace httplib::dto

/**
 * \brief 给 DTO 成员绑定字段名（数据库列名 / JSON 字段名 / query key）。
 * \param ... 三个或四个参数：`(TYPE, MEMBER, NAME)` 或 `(TYPE, MEMBER, NAME, SCOPE)`。
 *            - `TYPE`   结构体类型；在命名空间里时写限定名（如 `app::user`）。
 *            - `MEMBER` 数据成员名。
 *            - `NAME`   字段名，必须是字符串字面量。
 *            - `SCOPE`  可选的作用域：`httplib::dto::db` / `httplib::dto::json` /
 *              `httplib::dto::query`。省略时是通用别名（三个场景共用），等同于
 *              `SCOPE = ` `httplib::dto::alias_scope::all`。
 * \note 宏展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载，靠 ADL 与成员指针绑定，
 *       **写在 TYPE 所在命名空间、紧跟类型定义**（与 `HTTPLIB_DTO` 同一位置）。写在别的
 *       作用域（例如全局作用域）对 ADL 不可见，宏里的 `static_assert` 会直接拦下，不会
 *       静默回退成员名。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型，否则编译期 `static_assert` 报错。
 * \note 同一成员可以写多条：通用别名一条，再为需要另叫名字的**作用域**各写一条。取名顺序
 *       是「该作用域的别名 > 通用别名 > 成员名」。同一作用域写两次是重复定义，编译错误。
 * \note 别名（按作用域分别）不能与同层其它成员在该作用域下的名字重名，否则编译期报错并指出
 *       冲突的成员。
 * \note 别名以「声明该成员的类 + 成员指针 + 作用域」为键：基类的别名自动作用于派生类型；
 *       派生类型**不能**在同一个作用域里给继承来的成员换别名（同一个键，再写一次是重复定义），
 *       但可以补一个基类没绑过的作用域别名。
 * \note 别名只能逐个类型（模板类型则逐个实例化）写出。
 * \note 第四个参数可选：宏用 `, ##__VA_ARGS__` 展开（GCC / Clang 与 MSVC 的传统预处理器都支持，
 *       不用 `__VA_OPT__`），省略作用域时靠 `alias_key` 的默认模板实参落到 `all`。
 */
#define HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME, ...)                                                     \
    static_assert(::httplib::dto::registered<TYPE>::value,                                             \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE                    \
                  " before HTTPLIB_DTO_ALIAS");                                                        \
    constexpr ::std::string_view                                                                       \
    httplib_dto_alias(::httplib::dto::detail::alias_key<&TYPE::MEMBER, ##__VA_ARGS__>) noexcept       \
    {                                                                                                  \
        return NAME;                                                                                   \
    }                                                                                                  \
    static_assert(::httplib::dto::detail::alias_visible<&TYPE::MEMBER, ##__VA_ARGS__>(NAME),            \
                  "httplib: HTTPLIB_DTO_ALIAS must be written in the namespace that declares "          \
                  #TYPE "::" #MEMBER " (right below the type definition), otherwise the alias is "      \
                  "invisible to ADL and the member name is used silently");
