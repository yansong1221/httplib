#pragma once
/// \brief DTO 成员参与标志的公共声明机制：`HTTPLIB_DTO_COLUMN(TYPE, MEMBER, FLAGS)`。
///
/// 本头只提供与适配器无关的元数据存储与查找：宏给成员绑定参与标志，靠 ADL 与成员指针
/// 存储，**写在 TYPE 所在命名空间、紧跟类型定义**（与 `HTTPLIB_DTO` / `HTTPLIB_DTO_ALIAS`
/// 同一位置）。具体标志枚举、`|` 组合、常量与「某操作是否跳过」的判定属于各适配器，
/// 分别定义在模块自己的头里：
///
/// - 数据库：`httplib/db/column.hpp`（`httplib::db::column`，`httplib::db::skip_insert` / `skip_update` / `skip_select`）
/// - JSON：`httplib/json/column.hpp`（`httplib::json::column`，`httplib::json::skip_read` / `skip_write`）
/// - query：`httplib/query/column.hpp`（`httplib::query::column`，`httplib::query::skip_read` / `skip_write`）
///
/// `FLAGS` 的枚举类型既是标志作用域也是元数据键的一部分，同一成员可以分别为 db / json /
/// query 各写一条声明；混用不同适配器的标志无法通过 `operator|` 重载。未声明的成员参与
/// 全部操作；写错命名空间由宏里的 `static_assert` 拦下。类型必须先用 `HTTPLIB_DTO` 登记。
///
/// \code
///     struct user
///     {
///         int64_t id = 0;
///         std::string secret;
///     };
///     HTTPLIB_DTO(user, (), (id, secret))
///     HTTPLIB_DTO_COLUMN(user, secret, httplib::db::skip_select)
///     HTTPLIB_DTO_COLUMN(user, secret, httplib::json::skip_write)
///     HTTPLIB_DTO_COLUMN(user, secret, httplib::query::skip_read)
/// \endcode

#include "httplib/dto/alias.hpp"

#include <type_traits>

namespace httplib::dto
{
    namespace detail
    {
        /**
         * \brief 参与标志的 ADL 标签：`Owner` 是类型实参（ADL 靠它进入用户命名空间），
         *        成员指针为非类型实参，`Flags` 枚举类型区分作用域。
         * \details `Owner` 固定为声明该成员的类，所以基类声明对派生类型也生效。
         */
        template <class Owner, auto Member, typename Flags>
        struct column_tag
        {
        };

        /// 参与标志的键：以声明该成员的类为 Owner、成员指针与标志枚举类型为键。
        template <auto Member, typename Flags>
        using column_key = column_tag<typename member_owner<decltype(Member)>::type, Member, Flags>;

        /// 兜底：没有声明时返回 `Flags::none`（所有操作都参与）。由 \ref HTTPLIB_DTO_COLUMN 生成的重载覆盖它。
        template <class Owner, auto Member, typename Flags>
        constexpr Flags
        httplib_dto_column(column_tag<Owner, Member, Flags>) noexcept
        {
            return Flags::none;
        }

        /// 成员指针 → 参与标志；未限定调用，靠 ADL 找用户命名空间里的重载。
        template <auto Member, typename Flags>
        constexpr Flags
        column_flags_of() noexcept
        {
            return httplib_dto_column(column_key<Member, Flags> {});
        }

        /// 自检：\ref HTTPLIB_DTO_COLUMN 写错位置时对 ADL 不可见，宏里的 `static_assert` 用它拦下。
        template <auto Member, typename Flags>
        constexpr bool
        column_visible(Flags flags) noexcept
        {
            return column_flags_of<Member, Flags>() == flags;
        }

        /// 标志集合里是否包含某一位。
        template <typename Flags>
        constexpr bool
        column_has(Flags flags, Flags bit) noexcept
        {
            return (static_cast<unsigned>(flags) & static_cast<unsigned>(bit)) != 0;
        }
    } // namespace detail
} // namespace httplib::dto

/**
 * \brief 声明 DTO 成员在某个适配器下默认跳过哪些操作。
 * \param TYPE   结构体类型；在命名空间里时写限定名（如 `app::user`）。
 * \param MEMBER 数据成员名。
 * \param FLAGS  当前适配器的参与标志（各适配器的 `column.hpp` 定义，如
 *               `httplib::db::skip_insert`、`httplib::json::skip_read`、
 *               `httplib::query::skip_write`），可用 `|` 组合。
 * \note 宏展开为一个 `constexpr` 的 `httplib_dto_column(...)` 重载，靠 ADL 与成员指针绑定，
 *       **写在 TYPE 所在命名空间、紧跟类型定义**（与 `HTTPLIB_DTO` / `HTTPLIB_DTO_ALIAS`
 *       同一位置）；写错位置时宏里的 `static_assert` 会直接拦下，不会静默按全参与处理。
 * \note 同一成员可以分别为 db / json / query 各写一条声明（标志枚举类型不同）；同一作用域
 *       写两次是重复定义，编译错误。基类的声明对派生类型生效（键为声明该成员的类 + 成员指针）。
 * \note 必须先用 \ref HTTPLIB_DTO 登记该类型，否则编译期 `static_assert` 报错。
 */
#define HTTPLIB_DTO_COLUMN(TYPE, MEMBER, FLAGS)                                                       \
    static_assert(::httplib::dto::registered<TYPE>::value,                                            \
                  "httplib: call HTTPLIB_DTO(" #TYPE ") in the namespace of " #TYPE                  \
                  " before HTTPLIB_DTO_COLUMN");                                                      \
    constexpr ::std::remove_cv_t<decltype(FLAGS)>                                                     \
    httplib_dto_column(::httplib::dto::detail::column_key<&TYPE::MEMBER,                              \
                                                         ::std::remove_cv_t<decltype(FLAGS)>>) noexcept \
    {                                                                                                 \
        return FLAGS;                                                                                 \
    }                                                                                                 \
    static_assert(::httplib::dto::detail::column_visible<&TYPE::MEMBER, ::std::remove_cv_t<decltype(FLAGS)>>( \
                      FLAGS),                                                                         \
                  "httplib: HTTPLIB_DTO_COLUMN must be written in the namespace that declares "       \
                  #TYPE "::" #MEMBER " (right below the type definition), otherwise the flags are "   \
                  "invisible to ADL and the member participates in every operation silently");
