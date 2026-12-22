#pragma once
/// \brief 数据库侧 DTO 表名元数据声明：ADL 查找 `httplib_dto_table` 与可选别名
///        `HTTPLIB_DTO_TABLE(TYPE, NAME)`。
///
/// 默认表名就是 DTO 的类名（由 \ref HTTPLIB_DTO / \ref HTTPLIB_DTO_REGISTER 在登记时记录，
/// 去掉命名空间前缀；登记是 ADL 可见性保护，跨翻译单元一致）。只有类名不是想要的表名时
/// （复数表名、schema 限定名等）才需要写可选的 `HTTPLIB_DTO_TABLE(TYPE, NAME)` 覆盖：
/// 与 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_KEY` 一样，宏展开为 `constexpr` 的
/// `httplib_dto_table(...)` 重载，靠 ADL 与类型绑定，**写在 TYPE 所在命名空间、紧跟类型定义**；
/// 写错位置由宏里的 `static_assert` 拦下。
///
/// 本头只声明元数据与 ADL 查找；表名解析（别名优先，否则取登记时记录的类名）在
/// \c httplib/db/conversion.hpp 的 \ref httplib::db::detail::table_name_of，
/// 公共入口是 `sql::table_name<T>()`，供 `select_builder::from<T>()` /
/// `sql::insert_into<T>()` / `sql::update<T>()` / `sql::delete_from<T>()` 共用。
///
/// \code
///     struct user
///     {
///         int64_t id = 0;
///         std::string name;
///     };
///     HTTPLIB_DTO(user, (), (id, name))
///     // 默认表名就是 "user"；需要时再用别名覆盖：
///     // HTTPLIB_DTO_TABLE(user, "app.users")
/// \endcode

#include "httplib/dto/registration.hpp"

#include <string_view>
#include <type_traits>

namespace httplib::db
{
    namespace detail
    {
        /// 表名别名的 ADL 标签：`T` 是类型实参（ADL 靠它进入用户命名空间）。
        template <class T>
        struct table_tag
        {
        };

        /// 兜底：没有写 `HTTPLIB_DTO_TABLE` 时返回空。由该宏生成的重载覆盖它。
        template <class T>
        constexpr std::string_view
        httplib_dto_table(table_tag<T>) noexcept
        {
            return {};
        }

        /// 显式声明的表名别名（未声明为空）；未限定调用，靠 ADL 找用户命名空间里的重载。
        template <class T>
        constexpr std::string_view
        table_alias_of() noexcept
        {
            return httplib_dto_table(table_tag<std::remove_cvref_t<T>> {});
        }

        /// 自检：\ref HTTPLIB_DTO_TABLE 写错位置时对 ADL 不可见，宏里的 `static_assert` 用它拦下。
        template <class T>
        constexpr bool
        table_visible(std::string_view name) noexcept
        {
            return !name.empty() && table_alias_of<T>() == name;
        }
    } // namespace detail
} // namespace httplib::db

/**
 * \brief 可选：用别名覆盖 DTO 类型的默认表名（默认就是类名）。
 * \param TYPE 结构体类型；在命名空间里时写限定名（如 `app::user`）。
 * \param NAME 表名，必须是字符串字面量（可含点号表示 schema 限定名）。
 * \note 不写本宏时表名取类名（去掉命名空间）；只有类名不是想要的表名时才写。
 * \note 宏展开为一个 `constexpr` 的 `httplib_dto_table(...)` 重载，靠 ADL 与类型绑定，
 *       **写在 TYPE 所在命名空间、紧跟类型定义**；写错位置时宏里的 `static_assert`
 *       会直接拦下，不会静默退回类名。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型，否则编译期 `static_assert` 报错。
 * \note 同一类型写两次是重复定义，编译错误。
 */
#define HTTPLIB_DTO_TABLE(TYPE, NAME)                                                              \
    static_assert(::httplib::dto::registered<TYPE>::value,                                         \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE               \
                  " before HTTPLIB_DTO_TABLE");                                                    \
    [[maybe_unused]] constexpr ::std::string_view                                                  \
        httplib_dto_table(::httplib::db::detail::table_tag<TYPE>) noexcept                         \
    {                                                                                              \
        return NAME;                                                                               \
    }                                                                                              \
    static_assert(::httplib::db::detail::table_visible<TYPE>(NAME),                                \
                  "httplib: HTTPLIB_DTO_TABLE must be written in the namespace that declares "    \
                  #TYPE " (right below the type definition), otherwise it is invisible to ADL "   \
                  "and the table name override is ignored");
