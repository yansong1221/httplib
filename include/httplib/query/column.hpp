#pragma once
/// \brief query 侧的 DTO 成员参与标志：`column`、`httplib::query::skip_*` 与跳过判定。
///
/// 通用声明机制（\ref HTTPLIB_DTO_COLUMN 与 ADL 存储）在 `httplib/dto/column.hpp`；
/// 本头只定义 query 适配器自己的标志。方向语义统一为：**read = query 参数读入 DTO，
/// write = DTO 写出到 query 参数**。
///
/// \code
///     HTTPLIB_DTO_COLUMN(page_query, secret, httplib::query::skip_read | httplib::query::skip_write)
///     HTTPLIB_DTO_COLUMN(page_query, page, httplib::query::skip_write)
/// \endcode

#include "httplib/dto/column.hpp"

namespace httplib::query
{
    /**
     * \brief query 适配器下 DTO 成员的参与标志。
     * \details `skip_read` 跳过 `httplib::query::from` / `try_from` 对该成员的读取（忽略该
     *          key、保留默认值）；`skip_write` 跳过 `httplib::query::to` 对该成员的写出。
     */
    enum class column : unsigned
    {
        none = 0,
        skip_read = 1u << 0,  ///< 不参与读入（params → DTO）
        skip_write = 1u << 1  ///< 不参与写出（DTO → params）
    };

    /// 组合两个 \ref column 标志。
    constexpr column
    operator|(column lhs, column rhs) noexcept
    {
        return static_cast<column>(static_cast<unsigned>(lhs) | static_cast<unsigned>(rhs));
    }

    /// \ref column::skip_read 常量，作为 \ref HTTPLIB_DTO_COLUMN 的参数。
    inline constexpr column skip_read = column::skip_read;
    /// \ref column::skip_write 常量，作为 \ref HTTPLIB_DTO_COLUMN 的参数。
    inline constexpr column skip_write = column::skip_write;

    namespace detail
    {
        /// 成员是否跳过 query 读入（`from` / `try_from`）。
        template <auto Member>
        constexpr bool
        dto_query_skips_read() noexcept
        {
            return ::httplib::dto::detail::column_has(
                ::httplib::dto::detail::column_flags_of<Member, ::httplib::query::column>(),
                ::httplib::query::column::skip_read);
        }

        /// 成员是否跳过 query 写出（`to`）。
        template <auto Member>
        constexpr bool
        dto_query_skips_write() noexcept
        {
            return ::httplib::dto::detail::column_has(
                ::httplib::dto::detail::column_flags_of<Member, ::httplib::query::column>(),
                ::httplib::query::column::skip_write);
        }
    } // namespace detail
} // namespace httplib::query
