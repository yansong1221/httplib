#pragma once
/// \brief 数据库侧 DTO 键成员声明：`HTTPLIB_DTO_KEY(TYPE, MEMBER)`。
///
/// 键成员用于 `where_key(dto)`（按主键 / 唯一键生成 WHERE 等值条件）与
/// `insert_builder::on_conflict_update(dto)`（默认冲突目标）。复合键按成员声明顺序
/// 书写多条 `HTTPLIB_DTO_KEY`。
///
/// 与 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_COLUMN` 一样，宏展开为 `constexpr` 的
/// `httplib_dto_key(...)` 重载，靠 ADL 与成员指针绑定，**写在 TYPE 所在命名空间、
/// 紧跟类型定义**；写错位置由宏里的 `static_assert` 拦下。类型必须先用 `HTTPLIB_DTO`
/// 登记。
///
/// \code
///     struct user
///     {
///         int64_t id = 0;
///         int64_t tenant_id = 0;
///         std::string name;
///     };
///     HTTPLIB_DTO(user, (), (id, tenant_id, name))
///     HTTPLIB_DTO_KEY(user, id)
///     HTTPLIB_DTO_KEY(user, tenant_id)
/// \endcode

#include "httplib/dto/alias.hpp"

#include <type_traits>

namespace httplib::db
{
    namespace detail
    {
        /**
         * \brief 键声明的 ADL 标签：`Owner` 是类型实参（ADL 靠它进入用户命名空间），
         *        成员指针为非类型实参。
         * \details `Owner` 固定为声明该成员的类，所以基类声明对派生类型也生效。
         */
        template <class Owner, auto Member>
        struct key_tag
        {
        };

        /// 键的键：以声明该成员的类为 Owner、成员指针为键。
        template <auto Member>
        using key_key = key_tag<typename ::httplib::dto::detail::member_owner<decltype(Member)>::type, Member>;

        /// 兜底：没有声明时为 false。由 \ref HTTPLIB_DTO_KEY 生成的重载覆盖它。
        template <class Owner, auto Member>
        constexpr bool
        httplib_dto_key(key_tag<Owner, Member>) noexcept
        {
            return false;
        }

        /// 成员指针是否是 DTO 的键成员；未限定调用，靠 ADL 找用户命名空间里的重载。
        template <auto Member>
        constexpr bool
        dto_has_key() noexcept
        {
            return httplib_dto_key(key_key<Member> {});
        }

        /// 自检：\ref HTTPLIB_DTO_KEY 写错位置时对 ADL 不可见，宏里的 `static_assert` 用它拦下。
        template <auto Member>
        constexpr bool
        key_visible() noexcept
        {
            return dto_has_key<Member>();
        }
    } // namespace detail
} // namespace httplib::db

/**
 * \brief 声明 DTO 的键成员（主键 / 唯一键列），供 `where_key` 与默认 upsert 冲突目标使用。
 * \param TYPE   结构体类型；在命名空间里时写限定名（如 `app::user`）。
 * \param MEMBER 数据成员名。
 * \note 宏展开为一个 `constexpr` 的 `httplib_dto_key(...)` 重载，靠 ADL 与成员指针绑定，
 *       **写在 TYPE 所在命名空间、紧跟类型定义**；写错位置时宏里的 `static_assert`
 *       会直接拦下，不会静默按无键处理。
 * \note 复合键写多条（按声明顺序作为 WHERE / 冲突目标的列顺序）；同一成员写两次是重复定义，
 *       编译错误。基类的键声明对派生类型生效。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型，否则编译期 `static_assert` 报错。
 */
#define HTTPLIB_DTO_KEY(TYPE, MEMBER)                                                              \
    static_assert(::httplib::dto::registered<TYPE>::value,                                         \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE               \
                  " before HTTPLIB_DTO_KEY");                                                      \
    constexpr bool httplib_dto_key(::httplib::db::detail::key_key<&TYPE::MEMBER>) noexcept         \
    {                                                                                              \
        return true;                                                                               \
    }                                                                                              \
    static_assert(::httplib::db::detail::key_visible<&TYPE::MEMBER>(),                             \
                  "httplib: HTTPLIB_DTO_KEY must be written in the namespace that declares "       \
                  #TYPE "::" #MEMBER " (right below the type definition), otherwise it is "        \
                  "invisible to ADL and the key is silently ignored");
