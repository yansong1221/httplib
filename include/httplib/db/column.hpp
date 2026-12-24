#pragma once
/// \brief 数据库侧的 DTO 成员参与标志：`column`、`column_operation`、`skip_*` 与跳过判定。
///
/// 通用声明机制（\ref HTTPLIB_DTO_COLUMN 与 ADL 存储）在 `httplib/dto/column.hpp`；
/// 本头只定义数据库适配器自己的标志。标志常量与枚举都在 `httplib::db` 命名空间，
/// 可直接写进 `HTTPLIB_DTO_COLUMN` 的第三个参数并用 `|` 组合。
///
/// \code
///     HTTPLIB_DTO_COLUMN(user, secret, httplib::db::skip_select)
///     HTTPLIB_DTO_COLUMN(user, created_at,
///                        httplib::db::skip_insert | httplib::db::skip_update)
/// \endcode

#include "httplib/dto/column.hpp"

namespace httplib::db
{
    /**
     * \brief 数据库侧 DTO 成员的参与标志：声明该成员默认跳过哪类操作。
     * \details 按位组合（`|`），未声明 \ref HTTPLIB_DTO_COLUMN 的成员三项都不跳过。
     *          数据库侧各入口按操作只判断对应的那一位：`insert` 看 `skip_insert`，
     *          `update` 看 `skip_update`，`select`（含 SELECT / RETURNING 列清单与
     *          `row::to` / `db::into` 读入）看 `skip_select`。
     */
    enum class column : unsigned
    {
        none = 0,
        skip_insert = 1u << 0, ///< 不参与 INSERT 列清单与 VALUES（自增列 / 有 DB 默认值的列）
        skip_update = 1u << 1, ///< 不参与 UPDATE 的 SET（不可变列）
        skip_select = 1u << 2  ///< 不参与 SELECT / RETURNING 列清单与 DTO 读入（敏感列 / 大列）
    };

    /// 组合两个 \ref column 标志，便于 `HTTPLIB_DTO_COLUMN` 第三个参数写多个标志。
    constexpr column
    operator|(column lhs, column rhs) noexcept
    {
        return static_cast<column>(static_cast<unsigned>(lhs) | static_cast<unsigned>(rhs));
    }

    /// \ref column::skip_insert 常量，作为 \ref HTTPLIB_DTO_COLUMN 的参数。
    inline constexpr column skip_insert = column::skip_insert;
    /// \ref column::skip_update 常量，作为 \ref HTTPLIB_DTO_COLUMN 的参数。
    inline constexpr column skip_update = column::skip_update;
    /// \ref column::skip_select 常量，作为 \ref HTTPLIB_DTO_COLUMN 的参数。
    inline constexpr column skip_select = column::skip_select;

    /// 数据库侧 DTO 推导的操作类型：决定按哪个 skip 标志过滤成员。
    enum class column_operation
    {
        insert, ///< INSERT 列清单 / VALUES（跳过 `skip_insert`）
        update, ///< UPDATE SET（跳过 `skip_update`）
        select  ///< SELECT / RETURNING 列清单与 DTO 读入（跳过 `skip_select`）
    };

    namespace detail
    {
        /// 成员是否在给定数据库操作下被跳过。
        template <auto Member>
        constexpr bool
        dto_db_skips(::httplib::db::column_operation op) noexcept
        {
            constexpr ::httplib::db::column flags
                = ::httplib::dto::detail::column_flags_of<Member, ::httplib::db::column>();
            switch (op)
            {
                case ::httplib::db::column_operation::insert:
                    return ::httplib::dto::detail::column_has(flags, ::httplib::db::column::skip_insert);
                case ::httplib::db::column_operation::update:
                    return ::httplib::dto::detail::column_has(flags, ::httplib::db::column::skip_update);
                case ::httplib::db::column_operation::select:
                    return ::httplib::dto::detail::column_has(flags, ::httplib::db::column::skip_select);
            }
            return false;
        }
    } // namespace detail
} // namespace httplib::db
