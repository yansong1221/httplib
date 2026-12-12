#pragma once
/// \brief 字段别名（数据库列名与 JSON 字段名共用）与 DTO 成员名检查。
///
/// `HTTPLIB_ALIAS(TYPE, MEMBER, NAME)` 给成员绑定一个名字：数据库整行映射用它作列名，
/// `httplib::json::value_from` / `value_to` 用它作 JSON 字段名。两者共用同一个字符串
/// （只保留这一套别名机制）。没有绑定的成员仍用成员名。
///
/// 宏展开为 `httplib::dto_name<&TYPE::MEMBER>` 特化，**只能写在全局作用域**；
/// 类型须先用 `HTTPLIB_DTO` 登记。
///
/// \code
///     struct user { int64_t id = 0; std::string name; };
///     HTTPLIB_DTO(user, (), (id, name))
///     HTTPLIB_ALIAS(user, id, "user_id")        // 列名与 JSON 字段名都是 user_id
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
    /**
     * \brief 成员指针 → 字段名（数据库列名与 JSON 字段名共用）。
     * \details 主模板的 \c value 为空，表示「使用成员名」。用 \ref HTTPLIB_ALIAS 特化后，
     *          数据库整行映射与 JSON 别名都改用这里给出的名字。
     */
    template <auto Member>
    struct dto_name
    {
        static constexpr std::string_view value {};
    };

    namespace detail
    {
        /// DTO 映射纳入的成员范围：公有成员 + 继承来的公有成员（隐藏成员由 Describe 过滤）。
        inline constexpr unsigned dto_member_mods = boost::describe::mod_public | boost::describe::mod_inherited;

        /// 成员在映射里的实际名字：有别名用别名，否则用成员名。
        template <class Md>
        constexpr std::string_view
        dto_field_name_of() noexcept
        {
            constexpr std::string_view alias = dto_name<Md::pointer>::value;
            return alias.empty() ? std::string_view(Md::name) : alias;
        }

        /// 同层两个成员的实际名字是否冲突；只有涉及别名时才判错（纯成员名重复维持 Describe 原行为）。
        template <class L, std::size_t I, std::size_t J>
        constexpr bool
        dto_pair_collides() noexcept
        {
            using M1 = boost::mp11::mp_at_c<L, I>;
            using M2 = boost::mp11::mp_at_c<L, J>;
            constexpr bool has_alias
                = !dto_name<M1::pointer>::value.empty() || !dto_name<M2::pointer>::value.empty();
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
 * \param TYPE   结构体类型；在命名空间里时要写限定名（如 `app::user`）。
 * \param MEMBER 数据成员名。
 * \param NAME   字段名，必须是字符串字面量。
 * \note 宏展开为 `httplib::dto_name<&TYPE::MEMBER>` 特化，**只能写在全局作用域**；
 *       写进用户命名空间会因特化不在主模板所在命名空间而编译失败。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型（登记写在类型所在命名空间），否则编译期
 *       `static_assert` 报错。
 * \note 数据库列名与 JSON 字段名是**同一个名字**。若某个调用点需要不同的数据库列名，
 *       用显式的 `db::columns(...)` 覆盖该次查询。
 * \note 别名不能与同层其它成员名或别名重名，否则编译期报错并指出冲突的成员。
 * \note 别名以「声明该成员的类」为键：基类的别名自动作用于派生类型，但派生类型**无法**
 *       给继承来的成员换一个别名（再写一次是重复特化，硬错误）。
 * \note 别名是显式模板特化，只能逐个类型（模板类型则逐个实例化）写出。
 */
#define HTTPLIB_ALIAS(TYPE, MEMBER, NAME)                                                       \
    static_assert(::httplib::dto_registered<TYPE>::value,                                       \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE            \
                  " before HTTPLIB_ALIAS");                                                     \
    namespace httplib                                                                           \
    {                                                                                           \
        template <>                                                                             \
        struct dto_name<&TYPE::MEMBER>                                                          \
        {                                                                                       \
            static constexpr ::std::string_view value = NAME;                                   \
        };                                                                                      \
    }
