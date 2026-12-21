#pragma once

/// \file
/// \brief DTO 反射条件 `db::sql::dto_eq`：按调用点显式传入的 \ref db::sql::dto_null_mode
///        选择精确匹配（空 optional → `IS NULL`）或过滤式匹配（跳过空 optional）。
/// \details 与其它 DTO 映射一样通过 `db/conversion.hpp` 的
///          \ref httplib::db::detail::for_each_member 展开成员、取 `httplib::dto::db` 作用域的列名；
///          这里只负责把成员值变成 SQL 条件（\ref httplib::db::sql::expr），所以属于 `sql/` 层，
///          不进 `conversion.hpp`（后者不依赖表达式与标识符类型，`value/` 也要能用）。

#include "httplib/db/conversion.hpp"
#include "httplib/db/sql/expr/condition.hpp"
#include "httplib/db/sql/identifier.hpp"
#include <array>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db
{

    namespace sql
    {
        /// `dto_eq` 遇到 `std::optional` 成员为 `nullopt` 时的处理方式；调用点必须显式传入。
        enum class dto_null_mode
        {
            compare, ///< 生成 `{col} IS NULL`（精确等值）
            skip     ///< 跳过该列（过滤式等值）
        };

        namespace detail
        {
            /// DTO WHERE 等值条件里识别 std::optional 成员（nullopt 按策略生成 IS NULL 或跳过）。
            template <typename T>
            struct dto_is_optional : std::false_type
            {
            };

            template <typename T>
            struct dto_is_optional<std::optional<T>> : std::true_type
            {
                using value_type = T;
            };

            template <typename T>
            inline constexpr bool dto_is_optional_v = dto_is_optional<std::remove_cvref_t<T>>::value;

            /// 对每个请求列名，在 DTO 描述成员中查找并生成等值条件；保留请求列顺序。
            /// 返回实际生成的条件数量（skip 策略下空 optional 成员不计入）。
            /// 空列清单、空标识符、未知列名或成员类型不可绑定时抛 std::invalid_argument。
            template <typename T, typename Append>
            std::size_t
            dto_eq_each(T const& dto,
                        std::span<identifier_parts const> cols,
                        Append&& append,
                        dto_null_mode mode)
            {
                using dto_type = std::remove_cvref_t<T>;
                if (cols.empty())
                {
                    throw std::invalid_argument("db::sql::dto_eq: at least one column is required");
                }
                std::size_t emitted = 0;
                for (auto const& column : cols)
                {
                    if (column.empty())
                    {
                        throw std::invalid_argument("db::sql::dto_eq: empty column identifier");
                    }
                    auto const& wanted = column[column.size() - 1];
                    bool matched = false;
                    ::httplib::db::detail::for_each_member<dto_type>(
                        [&](auto Md, std::string_view name)
                        {
                            using member_type = std::remove_cvref_t<decltype(Md)>;
                            if (matched || name != wanted)
                            {
                                return;
                            }
                            auto const& value = dto.*(member_type::pointer);
                            using value_type = std::remove_cvref_t<decltype(value)>;
                            if constexpr (dto_is_optional_v<value_type>)
                            {
                                using inner_type = typename dto_is_optional<value_type>::value_type;
                                if constexpr (requires(inner_type const& v) { to_param(v); })
                                {
                                    matched = true;
                                    if (value.has_value())
                                    {
                                        append(sql::eq(*value, column));
                                        ++emitted;
                                    }
                                    else if (mode == dto_null_mode::compare)
                                    {
                                        append(sql::is_null(column));
                                        ++emitted;
                                    }
                                }
                                else
                                {
                                    throw std::invalid_argument("db::sql::dto_eq: DTO member '" + wanted
                                                                + "' type cannot be bound as a SQL value");
                                }
                            }
                            else if constexpr (requires(value_type const& v) { to_param(v); })
                            {
                                matched = true;
                                append(sql::eq(value, column));
                                ++emitted;
                            }
                            else
                            {
                                throw std::invalid_argument("db::sql::dto_eq: DTO member '" + wanted
                                                            + "' type cannot be bound as a SQL value");
                            }
                        });
                    if (!matched)
                    {
                        throw std::invalid_argument("db::sql::dto_eq: column '" + wanted
                                                    + "' does not match any member of the DTO");
                    }
                }
                return emitted;
            }
        } // namespace detail

        /// 由已登记 DTO 按指定列名生成等值条件（多个列按请求顺序以 AND 合并）。
        /// `mode` 必须显式传入：\ref dto_null_mode::compare 时 `std::optional` 空值生成
        /// `{col} IS NULL`，\ref dto_null_mode::skip 时跳过空 optional 列（有值仍生成
        /// `{col} = :v`，非 optional 成员始终参与）。
        /// 列名比较标识符最后一段（`"id"` 与 `"t.id"` 都匹配成员/别名 `id`），条件里使用
        /// 传入的限定列；空列清单、空标识符、列名未命中、成员类型不可绑定，或 skip 模式下
        /// 所有列都被跳过时抛 `std::invalid_argument`（避免无意把 WHERE 放宽成全表查询）。
        template <dto_row T>
        expr
        dto_eq(T const& dto, dto_null_mode mode, std::span<identifier_parts const> cols)
        {
            std::vector<expr> parts;
            parts.reserve(cols.size());
            auto const emitted
                = detail::dto_eq_each(dto,
                                      cols,
                                      [&parts](expr e) { parts.emplace_back(std::move(e)); },
                                      mode);
            if (emitted == 0)
            {
                throw std::invalid_argument(
                    "db::sql::dto_eq: every requested column was skipped (all optional values are nullopt)");
            }
            return and_(std::span<expr const>(parts.data(), parts.size()));
        }

        /// 同上，便于 `dto_eq(dto, mode, { "id", "tenant_id" })` 写法。
        template <dto_row T>
        expr
        dto_eq(T const& dto, dto_null_mode mode, std::initializer_list<identifier_parts> cols)
        {
            return dto_eq(dto, mode, std::span<identifier_parts const>(cols.begin(), cols.size()));
        }

        /// 同上，便于 `dto_eq(dto, mode, "id", "tenant_id")` 写法。
        template <dto_row T, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        expr
        dto_eq(T const& dto, dto_null_mode mode, Cols&&... cols)
        {
            std::array<identifier_parts, sizeof...(Cols)> parts { identifier_parts(std::forward<Cols>(cols))... };
            return dto_eq(dto, mode, std::span<identifier_parts const>(parts.data(), parts.size()));
        }
    } // namespace sql

} // namespace httplib::db
