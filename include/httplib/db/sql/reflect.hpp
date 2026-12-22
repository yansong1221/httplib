#pragma once

/// \file
/// \brief DTO 反射 SQL 的唯一公共入口：名称解析（`col_name` / `table_name`）、成员指针
///        列引用（`col<&T::member>`）、列与值推导（`dto_columns` / `dto_key_columns` /
///        `make_values` / `values_clause` 的 DTO 形式）、反射赋值（`dto_assign`）以及
///        反射条件（`dto_eq` / `dto_key_eq` / `dto_null_mode`）。
/// \details 元数据声明在 `httplib/dto/*.hpp` 与 `httplib/db/{column,key,table}.hpp`，
///          读取统一经 `httplib/db/conversion.hpp`；本头只把元数据变成 SQL 层对象。
///          通用的表达式构造在 `sql/expr/`，通用的片段拼装在 `sql/dsl.hpp`，它们都不依赖
///          DTO 元数据；需要 DTO 反射时包含本头即可。

#include "httplib/db/conversion.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr/condition.hpp"
#include "httplib/db/sql/expr/core.hpp"
#include "httplib/db/sql/identifier.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <iterator>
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

        // ---- 名称解析 ----

        /// 单个 DTO 成员在数据库侧的列名：`&T::member` 的解析结果（`std::string_view`）。
        /// 解析顺序与整表映射一致：`httplib::dto::db` 作用域别名 > 通用别名 > 成员名。
        /// 成员所在类型须先用 `HTTPLIB_DTO` 登记；传非既有公有数据成员指针时编译期报错。
        /// 结果指向静态存储，可直接用于手写 SQL 片段或收 `identifier_parts` 的入口。
        template <auto Member>
        constexpr std::string_view
        col_name() noexcept
        {
            if constexpr (!std::is_member_object_pointer_v<decltype(Member)>)
            {
                static_assert(std::is_member_object_pointer_v<decltype(Member)>,
                              "httplib: col_name: requires a member object pointer like &T::member");
                return {};
            }
            else
            {
                using owner = typename ::httplib::dto::detail::member_owner<decltype(Member)>::type;
                ::httplib::db::detail::require_dto<owner>();
                constexpr std::string_view name = ::httplib::db::detail::col_name_of<Member>();
                static_assert(!name.empty(),
                              "httplib: col_name: member pointer does not name a described public member "
                              "of a registered DTO");
                return name;
            }
        }

        /// DTO 类型的数据库表名：默认是登记时的类名（去掉命名空间），写了可选的
        /// `HTTPLIB_DTO_TABLE` 时用其别名（可含点号表示 schema 限定名）。类型须先用
        /// `HTTPLIB_DTO` 登记，否则编译期报错；结果指向静态存储。
        template <typename T>
        constexpr std::string_view
        table_name() noexcept
        {
            ::httplib::db::detail::require_dto<T>();
            constexpr std::string_view name = ::httplib::db::detail::table_name_of<T>();
            static_assert(!name.empty(),
                          "httplib: table_name: cannot derive a table name from T "
                          "(type name metadata is empty); override it with "
                          "HTTPLIB_DTO_TABLE(T, \"table\") in the namespace that declares T");
            return name;
        }

        // ---- 空值策略 ----

        /// `dto_eq` / `dto_assign` 等遇到 `std::optional` 成员为 `nullopt` 时的处理方式；
        /// 调用点必须显式传入。
        enum class dto_null_mode
        {
            compare, ///< 生成 `{col} IS NULL`（精确等值）/ 赋值 NULL（整行写回）
            skip     ///< 跳过该列（过滤式等值 / PATCH 式更新）
        };

        // ---- 列 / 表达式 ----

        /// 按 DTO 成员指针生成列引用，等价于 `col(identifier_parts(col_name<Member>()))`；
        /// `qualifier` 非空时作为前导标识符段（可含点号，如 `"u"` / `"s.u"`）。
        template <auto Member>
        expr
        col(std::string_view qualifier = {})
        {
            return col(::httplib::db::detail::qualify_identifier(identifier_parts(col_name<Member>()), qualifier));
        }

        /// 由 DTO 成员推导列清单：顺序与 describe_members 一致，按 `op` 跳过声明了对应
        /// `HTTPLIB_DTO_COLUMN` 标志的成员；列名取 `httplib::dto::db` 作用域别名，没绑就回退
        /// 通用别名，再回退成员名（解析在 \ref db::detail::member_name）。该操作下没有可用成员时抛
        /// `std::invalid_argument`。
        template <dto_row T>
        std::vector<identifier_parts>
        dto_columns(column_operation op)
        {
            std::vector<identifier_parts> cols;
            ::httplib::db::detail::for_each_member<T>(op, [&cols](auto, std::string_view name)
                                                      { cols.emplace_back(name); });
            return cols;
        }

        /// 由 DTO 的键元数据（\ref HTTPLIB_DTO_KEY）推导键列清单：按成员声明顺序、db 作用域
        /// 别名解析，不受 `HTTPLIB_DTO_COLUMN` skip 标志影响；没有键声明时抛 `std::invalid_argument`。
        template <dto_row T>
        std::vector<identifier_parts>
        dto_key_columns()
        {
            std::vector<identifier_parts> cols;
            ::httplib::db::detail::for_each_key<T>(
                [&cols](auto, std::string_view name) { cols.emplace_back(name); });
            return cols;
        }

        // ---- 值 ----

        /// DTO（单条或行集合）→ 结构化 VALUES：绑定值按成员声明顺序，与
        /// \ref dto_columns \c (column_operation::insert) 的列顺序一致（跳过 `skip_insert` 成员）；
        /// optional 空值落 NULL。列清单由调用方（insert_builder::values）用 dto_columns 设置。
        template <typename Rows>
        insert_values
        make_values(Rows const& rows)
        {
            using rows_type = std::remove_cvref_t<Rows>;
            if constexpr (dto_row<rows_type>)
            {
                std::span<rows_type const> one(&rows, 1);
                return make_values(one);
            }
            else if constexpr (requires { std::begin(rows); })
            {
                using row_type = std::decay_t<decltype(*std::begin(rows))>;
                if constexpr (dto_row<row_type>)
                {
                    insert_values out;
                    for (auto const& row : rows)
                    {
                        std::vector<fragment> cells;
                        ::httplib::db::detail::for_each_member<row_type>(
                            column_operation::insert,
                            [&](auto Md, std::string_view)
                            {
                                cells.push_back(make_param(row.*(std::remove_cvref_t<decltype(Md)>::pointer)));
                            });
                        out.append_row(std::move(cells));
                    }
                    return out;
                }
                else
                {
                    static_assert(dto_row<row_type>,
                                  "db::sql::make_values: row type must be a registered DTO (see HTTPLIB_DTO)");
                    return {};
                }
            }
            else
            {
                static_assert(dto_row<rows_type>,
                              "db::sql::make_values: expected a registered DTO or a range of registered DTOs");
                return {};
            }
        }

        /// 由 DTO（单条或行集合）生成 `({col}, ...) VALUES (:v, ...), (...)` 片段：列清单与绑定值
        /// 同 `insert_builder::values(dto / rows)`（成员顺序、`httplib::dto::db` 别名、跳过
        /// `skip_insert` 成员、optional 空值落 NULL）；空集合返回空片段。
        template <typename Rows>
        fragment
        values_clause(Rows const& rows)
        {
            using rows_type = std::remove_cvref_t<Rows>;
            if constexpr (dto_row<rows_type>)
            {
                std::span<rows_type const> one(&rows, 1);
                return values_clause(one);
            }
            else if constexpr (requires { std::begin(rows); })
            {
                using row_type = std::decay_t<decltype(*std::begin(rows))>;
                if constexpr (dto_row<row_type>)
                {
                    auto const cols = dto_columns<row_type>(column_operation::insert);
                    return render_values(make_values(rows), cols);
                }
                else
                {
                    static_assert(dto_row<row_type>,
                                  "db::sql::values_clause: row type must be a registered DTO (see HTTPLIB_DTO)");
                    return {};
                }
            }
            else
            {
                static_assert(dto_row<rows_type>,
                              "db::sql::values_clause: expected a registered DTO or a range of registered DTOs");
                return {};
            }
        }

        // ---- 赋值 ----

        namespace detail
        {
            /// 依次对参与 UPDATE 的 DTO 成员调用 `fn(name, value)`（按成员声明顺序，跳过
            /// `skip_update` 成员；`mode == skip` 时再跳过空 optional 成员）。没有任何成员
            /// 被调用时抛 `std::invalid_argument`。
            template <dto_row T, typename Fn>
            void
            for_each_update_member(T const& dto, dto_null_mode mode, Fn&& fn)
            {
                std::size_t emitted = 0;
                ::httplib::db::detail::for_each_member<T>(
                    column_operation::update,
                    [&dto, &emitted, mode, &fn](auto Md, std::string_view name)
                    {
                        auto const& value = dto.*(std::remove_cvref_t<decltype(Md)>::pointer);
                        using value_type = std::remove_cvref_t<decltype(value)>;
                        if constexpr (::httplib::dto::detail::is_optional_v<value_type>)
                        {
                            if (!value.has_value() && mode == dto_null_mode::skip)
                            {
                                return;
                            }
                        }
                        fn(name, value);
                        ++emitted;
                    });
                if (emitted == 0)
                {
                    throw std::invalid_argument(
                        "db: reflected update has no columns left (all DTO members are nullopt or skipped)");
                }
            }
        } // namespace detail

        /// 由已登记 DTO 推导 SET 赋值表达式列表：每个参与 UPDATE 的成员（跳过
        /// `httplib::db::skip_update`）生成 `{col} = :param`，列名按 db 作用域别名解析。
        /// `mode` 语义同 `update_builder::set(dto, mode)`：`compare` 把空 optional 写 NULL，
        /// `skip` 跳过空 optional；没有任何可赋值成员时抛 `std::invalid_argument`。
        template <dto_row T>
        std::vector<expr>
        dto_assign(T const& dto, dto_null_mode mode)
        {
            std::vector<expr> out;
            detail::for_each_update_member<T>(
                dto,
                mode,
                [&out](std::string_view name, auto const& value)
                { out.push_back(assign(identifier_parts(name), value)); });
            return out;
        }

        // ---- 条件 ----

        namespace detail
        {
            /// 把一个 DTO 成员值转换成等值条件并追加；返回是否生成了条件。
            /// `mode` 决定空 optional 的行为：`compare` 生成 `IS NULL`，`skip` 跳过。
            /// `null_key_error` 为真时（键条件），空 optional 直接抛错而不是按 `mode` 处理。
            /// 类型不可绑定时抛 `std::invalid_argument`。
            template <typename Value, typename Append>
            bool
            append_member_eq(std::string_view fn,
                             std::string_view member_label,
                             std::string_view member_name,
                             Value const& value,
                             identifier_parts const& column,
                             dto_null_mode mode,
                             bool null_key_error,
                             Append&& append)
            {
                using value_type = std::remove_cvref_t<Value>;
                if constexpr (::httplib::dto::detail::is_optional_v<value_type>)
                {
                    using inner_type
                        = typename ::httplib::dto::detail::is_optional<value_type>::value_type;
                    if constexpr (requires(inner_type const& v) { to_param(v); })
                    {
                        if (value.has_value())
                        {
                            append(sql::eq(*value, column));
                            return true;
                        }
                        if (null_key_error)
                        {
                            throw std::invalid_argument(std::string(fn) + ": nullable key column '"
                                                        + std::string(member_name) + "' is nullopt");
                        }
                        if (mode == dto_null_mode::compare)
                        {
                            append(sql::is_null(column));
                            return true;
                        }
                        return false;
                    }
                    else
                    {
                        throw std::invalid_argument(std::string(fn) + ": " + std::string(member_label) + " '"
                                                    + std::string(member_name)
                                                    + "' type cannot be bound as a SQL value");
                    }
                }
                else if constexpr (requires(value_type const& v) { to_param(v); })
                {
                    append(sql::eq(value, column));
                    return true;
                }
                else
                {
                    throw std::invalid_argument(std::string(fn) + ": " + std::string(member_label) + " '"
                                                + std::string(member_name)
                                                + "' type cannot be bound as a SQL value");
                }
            }

            /// 由 DTO 推导 upsert 的更新列：取参与 INSERT 的列（顺序与列名同
            /// \ref dto_columns \c (column_operation::insert)，跳过 `skip_insert` 成员），
            /// 去掉与冲突键按最后一段匹配的列，再只保留参与 UPDATE 的列（跳过
            /// `skip_update` 成员）。冲突键为空或过滤后没有更新列时抛 `std::invalid_argument`。
            template <dto_row T>
            std::vector<identifier_parts>
            dto_conflict_update_columns(std::span<identifier_parts const> target)
            {
                if (target.empty())
                {
                    throw std::invalid_argument("db: reflected upsert requires at least one conflict target column");
                }
                auto const cols = dto_columns<T>(column_operation::insert);
                auto const updatable = dto_columns<T>(column_operation::update);
                std::vector<identifier_parts> updates;
                updates.reserve(cols.size());
                for (auto const& col : cols)
                {
                    auto const& name = col[col.size() - 1];
                    auto const conflict_key
                        = std::any_of(target.begin(),
                                      target.end(),
                                      [&name](identifier_parts const& t)
                                      { return !t.empty() && t[t.size() - 1] == name; });
                    if (conflict_key)
                    {
                        continue;
                    }
                    auto const can_update = std::any_of(updatable.begin(),
                                                        updatable.end(),
                                                        [&name](identifier_parts const& u)
                                                        { return !u.empty() && u[u.size() - 1] == name; });
                    if (can_update)
                    {
                        updates.push_back(col);
                    }
                }
                if (updates.empty())
                {
                    throw std::invalid_argument(
                        "db: reflected upsert has no update columns left after excluding the conflict target");
                }
                return updates;
            }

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
                            bool const emitted_one
                                = append_member_eq("db::sql::dto_eq",
                                                   "DTO member",
                                                   name,
                                                   value,
                                                   column,
                                                   mode,
                                                   false,
                                                   append);
                            matched = true;
                            if (emitted_one)
                            {
                                ++emitted;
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

            /// 按 DTO 的键成员生成等值条件（AND 合并）；无键、键成员类型不可绑定、
            /// 可空键为空（nullopt）时抛 `std::invalid_argument`。
            template <dto_row T>
            expr
            dto_key_eq_impl(T const& dto)
            {
                std::vector<expr> parts;
                ::httplib::db::detail::for_each_key<T>(
                    [&](auto Md, std::string_view name)
                    {
                        using md_type = std::remove_cvref_t<decltype(Md)>;
                        auto const& value = dto.*(md_type::pointer);
                        identifier_parts column(name);
                        append_member_eq("db::sql::dto_key_eq",
                                         "DTO key member",
                                         name,
                                         value,
                                         column,
                                         dto_null_mode::skip,
                                         true,
                                         [&parts](expr e) { parts.emplace_back(std::move(e)); });
                    });
                return and_(std::span<expr const>(parts.data(), parts.size()));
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

        /// 由已登记 DTO 的键成员（\ref HTTPLIB_DTO_KEY）生成等值条件，多个键按声明顺序以 AND
        /// 合并（复合键）。键列名取 `httplib::dto::db` 作用域的别名（无别名用成员名），不受
        /// `HTTPLIB_DTO_COLUMN` skip 标志影响。没有声明键、键成员类型不可绑定，或可空键为
        /// `std::nullopt` 时抛 `std::invalid_argument`（键不能匹配 NULL）。
        template <dto_row T>
        expr
        dto_key_eq(T const& dto)
        {
            return detail::dto_key_eq_impl(dto);
        }
    } // namespace sql

} // namespace httplib::db
