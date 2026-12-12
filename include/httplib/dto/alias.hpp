#pragma once
/// \brief 字段别名（数据库列名与 JSON 字段名共用）与 DTO 成员名检查。
///
/// `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME)` 给成员绑定一个名字：数据库整行映射用它作列名，
/// `httplib::json::value_from` / `value_to` 用它作 JSON 字段名。两者共用同一个字符串
/// （只保留这一套别名机制）。没有绑定的成员仍用成员名。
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
///         HTTPLIB_DTO_ALIAS(user, id, "user_id")     // 列名与 JSON 字段名都是 user_id
///     }
/// \endcode

#include "httplib/dto/registration.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib
{
    namespace detail
    {
        /**
         * \brief 别名的 ADL 标签：`Owner` 是类型实参，成员指针是非类型实参。
         * \details 必须带 `Owner`：ADL 只从**类型**模板实参取关联命名空间，成员指针
         *          （非类型实参）带不进用户命名空间，别名就会找不到。
         *          `Owner` 固定为声明该成员的类（见 \ref dto_alias_key），因此基类别名
         *          在派生类型上同样可见。
         */
        template <class Owner, auto Member>
        struct dto_alias_tag
        {
        };

        /// 成员指针的「声明类」：`&derived::id` 的类型是 `int base::*`，这里得到 `base`。
        template <class Member>
        struct dto_member_owner;

        template <class Owner, class Member>
        struct dto_member_owner<Member Owner::*>
        {
            using type = Owner;
        };

        /// 别名的实际键：以**声明该成员的类**为 Owner，于是基类的别名自动作用于派生类型。
        template <auto Member>
        using dto_alias_key = dto_alias_tag<typename dto_member_owner<decltype(Member)>::type, Member>;

        /// 兜底：没有别名时返回空，调用方回退成员名。由 \ref HTTPLIB_DTO_ALIAS 生成的重载覆盖它。
        template <class Owner, auto Member>
        constexpr std::string_view
        httplib_dto_alias(dto_alias_tag<Owner, Member>) noexcept
        {
            return {};
        }

        /// 成员指针 → 别名；没有绑定时为空。未限定调用，靠 ADL 找用户命名空间里的重载。
        template <auto Member>
        constexpr std::string_view
        dto_alias_of() noexcept
        {
            return httplib_dto_alias(dto_alias_key<Member> {});
        }

        /// 成员在映射里的实际名字：有别名用别名，否则用成员名。
        template <class Md>
        constexpr std::string_view
        dto_field_name_of() noexcept
        {
            constexpr std::string_view alias = dto_alias_of<Md::pointer>();
            return alias.empty() ? std::string_view(Md::name) : alias;
        }

        /// DTO 映射纳入的成员范围：公有成员 + 继承来的公有成员（隐藏成员由 Describe 过滤）。
        inline constexpr unsigned dto_member_mods = boost::describe::mod_public | boost::describe::mod_inherited;

        /// 自检：别名必须能经 ADL 找到。写错作用域时别名对 ADL 不可见，会静默回退成员名，
        /// 所以 \ref HTTPLIB_DTO_ALIAS 用它把这种情况变成编译错误。
        template <auto Member>
        constexpr bool
        dto_alias_visible(std::string_view name) noexcept
        {
            return dto_alias_of<Member>() == name;
        }

        /// 同层两个成员的实际名字是否冲突；只有涉及别名时才判错（纯成员名重复维持 Describe 原行为）。
        template <class L, std::size_t I, std::size_t J>
        constexpr bool
        dto_pair_collides() noexcept
        {
            using M1 = boost::mp11::mp_at_c<L, I>;
            using M2 = boost::mp11::mp_at_c<L, J>;
            constexpr bool has_alias
                = !dto_alias_of<M1::pointer>().empty() || !dto_alias_of<M2::pointer>().empty();
            return has_alias && dto_field_name_of<M1>() == dto_field_name_of<M2>();
        }

        /// 「没有找到冲突」的哨兵下标。
        inline constexpr std::size_t dto_no_collision = static_cast<std::size_t>(-1);

        /// 第 I 个成员是否与同层其它成员重名；重名时返回 I。
        template <class L, std::size_t I, std::size_t... J>
        constexpr std::size_t
        dto_row_collision(std::index_sequence<J...>) noexcept
        {
            std::size_t found = dto_no_collision;
            auto probe = [&found]<std::size_t K>()
            {
                if (found == dto_no_collision && K != I && dto_pair_collides<L, I, K>())
                {
                    found = I;
                }
            };
            (probe.template operator()<J>(), ...);
            return found;
        }

        /// 首个重名成员的下标；没有冲突时返回 \ref dto_no_collision。
        template <class L, std::size_t... I>
        constexpr std::size_t
        dto_first_collision(std::index_sequence<I...>) noexcept
        {
            std::size_t found = dto_no_collision;
            auto probe = [&found]<std::size_t K>()
            {
                if (found == dto_no_collision)
                {
                    found = dto_row_collision<L, K>(std::make_index_sequence<sizeof...(I)> {});
                }
            };
            (probe.template operator()<I>(), ...);
            return found;
        }

        /// 类型 T 里首个重名成员的下标；下标同时用于生成带成员名的编译期诊断。
        template <typename T>
        inline constexpr std::size_t dto_first_collision_index_v
            = dto_first_collision<boost::describe::describe_members<T, dto_member_mods>>(
                std::make_index_sequence<
                    boost::mp11::mp_size<boost::describe::describe_members<T, dto_member_mods>>::value> {});

        /// 有意**不定义**：实例化它就会把冲突成员的限定名带进编译器诊断
        /// （如 `dto_alias_conflicts_with_another_field<&app::user::id>`），比单纯一句
        /// 「有重名」更容易定位。
        template <auto Member>
        struct dto_alias_conflicts_with_another_field;

        /**
         * \brief 供 `static_assert` 使用：无重名时为 true，有重名时以带成员名的方式实例化失败。
         * \details 只用于 `static_assert` 的第一个实参；需要单纯的布尔查询（不触发诊断）时
         *          用 \ref dto_names_unique_v。
         */
        template <typename T>
        constexpr bool
        dto_require_unique_names() noexcept
        {
            if constexpr (dto_first_collision_index_v<T> == dto_no_collision)
            {
                return true;
            }
            else
            {
                return sizeof(dto_alias_conflicts_with_another_field<
                           boost::mp11::mp_at_c<boost::describe::describe_members<T, dto_member_mods>,
                                                dto_first_collision_index_v<T>>::pointer>) != 0;
            }
        }

        template <typename T>
        inline constexpr bool dto_require_unique_names_v = dto_require_unique_names<T>();
    } // namespace detail

    /**
     * \brief 同一类型里是否有「别名与其它成员名/别名重名」。
     * \details 有则在编译期拒绝：数据库侧两个成员会解析到同一列，JSON 侧序列化会静默覆盖。
     *          数据库整行映射与 JSON 递归改写共用这一份检查（断言用
     *          \ref httplib::detail::dto_require_unique_names_v，诊断里会带出冲突成员）。
     */
    template <typename T>
    inline constexpr bool dto_names_unique_v = detail::dto_first_collision_index_v<T> == detail::dto_no_collision;

} // namespace httplib

/**
 * \brief 给 DTO 成员绑定字段名（数据库列名与 JSON 字段名共用）。
 * \param TYPE   结构体类型；在命名空间里时写限定名（如 `app::user`）。
 * \param MEMBER 数据成员名。
 * \param NAME   字段名，必须是字符串字面量。
 * \note 宏展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载，靠 ADL 与成员指针绑定，
 *       **写在 TYPE 所在命名空间、紧跟类型定义**（与 `HTTPLIB_DTO` 同一位置）。写在别的
 *       作用域（例如全局作用域）对 ADL 不可见，宏里的 `static_assert` 会直接拦下，不会
 *       静默回退成员名。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型，否则编译期 `static_assert` 报错。
 * \note 数据库列名与 JSON 字段名是**同一个名字**。若某个调用点需要不同的数据库列名，
 *       用显式的 `db::map_columns(...)` 覆盖该次查询。
 * \note 别名不能与同层其它成员名或别名重名，否则编译期报错并指出冲突的成员；同一成员
 *       写两次别名是重复定义，同样是编译错误。
 * \note 别名以「声明该成员的类 + 成员指针」为键：基类的别名自动作用于派生类型；派生类型
 *       **不能**给继承来的成员换别名（那是同一个键，再写一次是重复定义）。
 * \note 别名只能逐个类型（模板类型则逐个实例化）写出。
 */
#define HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME)                                                      \
    static_assert(::httplib::dto_registered<TYPE>::value,                                          \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE                \
                  " before HTTPLIB_DTO_ALIAS");                                                    \
    constexpr ::std::string_view                                                                   \
    httplib_dto_alias(::httplib::detail::dto_alias_key<&TYPE::MEMBER>) noexcept                    \
    {                                                                                              \
        return NAME;                                                                               \
    }                                                                                              \
    static_assert(::httplib::detail::dto_alias_visible<&TYPE::MEMBER>(NAME),                       \
                  "httplib: HTTPLIB_DTO_ALIAS must be written in the namespace that declares "     \
                  #TYPE "::" #MEMBER " (right below the type definition), otherwise the alias is " \
                  "invisible to ADL and the member name is used silently");
